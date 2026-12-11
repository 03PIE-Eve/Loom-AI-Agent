#include "delegated_review_receipt.hpp"

#include <loom_ai/delegated_review.hpp>
#include <loom_ai/skills.hpp>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <algorithm>
#include <initializer_list>
#include <utility>

namespace loom_ai::delegation {
namespace {

constexpr qint64 maxReceiptBytes = 4096;
constexpr auto receiptFileName = "receipt.json";

QByteArray encodeSingle(const QString& parent, const QString& child, const QString& member, ReceiptStatus status)
{
    QJsonObject record{{QStringLiteral("format"), 1}, {QStringLiteral("parent"), parent},
        {QStringLiteral("child"), child}, {QStringLiteral("role"), member}, {QStringLiteral("status"), QString(receipt_detail::statusName(status))}};
    const auto digest = receipt_detail::sha256(QJsonDocument(record).toJson(QJsonDocument::Compact));
    record.insert(QStringLiteral("sha256"), digest);
    return QJsonDocument(record).toJson(QJsonDocument::Compact);
}

} // namespace

namespace receipt_detail {

QString sha256(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

bool validDigest(const QString& value)
{
    return value.size() == 64 && std::all_of(value.cbegin(), value.cend(), [](QChar ch) {
        const auto c = ch.unicode();
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

QString parentDigest(const QString& parentRunId)
{
    const auto encodedParent = parentRunId.toUtf8();
    if (parentRunId.isEmpty() || QString::fromUtf8(encodedParent.constData(), encodedParent.size()) != parentRunId)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated review receipt scope");
    return sha256(QByteArrayLiteral("loom.ai.delegated-review-receipt/v1/") + encodedParent);
}

QString ParentPaths::marker() const { return QDir(store).filePath(parent); }
QString ParentPaths::receipt() const { return QDir(marker()).filePath(QLatin1String(receiptFileName)); }
QString ParentPaths::lock() const { return QDir(store).filePath(parent + QStringLiteral(".lock")); }

ParentPaths parentPaths(const QString& directory, const QString& parentRunId)
{
    auto parent = parentDigest(parentRunId);
    if (!QDir::isAbsolutePath(directory) || directory.contains(QChar::Null))
        throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated review receipt scope");
    return {QDir(directory).filePath(QStringLiteral("delegations")), std::move(parent)};
}

bool hasStore(const ParentPaths& paths)
{
    const QFileInfo store(paths.store);
    if (!store.exists() && !store.isSymLink()) return false;
    if (!store.isDir()) throw ReceiptError(ReceiptErrorCode::Storage, "Cannot open delegated review receipt directory");
    return true;
}

void createStore(const ParentPaths& paths)
{
    if (!QDir().mkpath(paths.store))
        throw ReceiptError(ReceiptErrorCode::Storage, "Cannot open delegated review receipt directory");
}

void createMarker(const ParentPaths& paths)
{
    if (!QDir(paths.store).mkdir(paths.parent))
        throw ReceiptError(ReceiptErrorCode::Storage, "Cannot create delegated review receipt marker");
}

QLatin1String statusName(ReceiptStatus status)
{
    switch (status) {
    case ReceiptStatus::Accepted: return QLatin1String("accepted");
    case ReceiptStatus::Started: return QLatin1String("started");
    case ReceiptStatus::Completed: return QLatin1String("completed");
    case ReceiptStatus::Failed: return QLatin1String("failed");
    case ReceiptStatus::Cancelled: return QLatin1String("cancelled");
    case ReceiptStatus::Interrupted: return QLatin1String("interrupted");
    }
    throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated review receipt state");
}

std::optional<ReceiptStatus> readStatus(const QString& name)
{
    for (const auto status : {ReceiptStatus::Accepted, ReceiptStatus::Started, ReceiptStatus::Completed,
                              ReceiptStatus::Failed, ReceiptStatus::Cancelled, ReceiptStatus::Interrupted}) {
        if (name == statusName(status)) return status;
    }
    return {};
}

bool unsettled(ReceiptStatus status)
{
    return status == ReceiptStatus::Accepted || status == ReceiptStatus::Started;
}

void write(const ParentPaths& paths, const QByteArray& bytes)
{
    QSaveFile file(paths.receipt());
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        throw ReceiptError(ReceiptErrorCode::Storage, "Cannot commit delegated review receipt");
}

void acquire(QLockFile& lock)
{
    // A model call can run for longer than Qt's default stale-lock age.
    // Keep local process-death detection and disable takeover based on age.
    lock.setStaleLockTime(0);
    if (lock.tryLock(0)) return;
    if (lock.error() == QLockFile::LockFailedError)
        throw ReceiptError(ReceiptErrorCode::Busy, "Delegated review receipt is already in use");
    throw ReceiptError(ReceiptErrorCode::Storage, "Cannot lock delegated review receipt");
}

std::optional<QByteArray> read(const ParentPaths& paths)
{
    const QFileInfo marker(paths.marker());
    if (!marker.exists() && !marker.isSymLink()) return {};

    // The directory is the durable admission marker. Its missing or damaged
    // receipt cannot authorize dispatch again for this parent.
    const QFileInfo receipt(paths.receipt());
    QFile file(receipt.absoluteFilePath());
    if (!marker.isDir() || marker.isSymLink() || !receipt.isFile() || receipt.isSymLink() ||
        !file.open(QIODevice::ReadOnly))
        throw ReceiptError(ReceiptErrorCode::Storage, "Cannot read delegated review receipt");
    const auto bytes = file.read(maxReceiptBytes + 1);
    if (bytes.isEmpty() || bytes.size() > maxReceiptBytes || file.error() != QFileDevice::NoError)
        throw ReceiptError(ReceiptErrorCode::Storage, "Invalid delegated review receipt size");
    return bytes;
}

SingleRecord decodeSingle(const ParentPaths& paths, const QString& reviewerChild, const QByteArray& bytes)
{
    const auto record = QJsonDocument::fromJson(bytes).object();
    const auto status = readStatus(record.value(QStringLiteral("status")).toString());
    const auto member = record.value(QStringLiteral("role")).toString();
    const auto child = record.value(QStringLiteral("child")).toString();
    const bool matchesRole = member == QLatin1String(roleId(Role::Reviewer)) ? child == reviewerChild :
        member == QLatin1String(roleId(Role::Summarizer)) && validDigest(child) && child != reviewerChild;
    if (!status || !matchesRole || bytes != encodeSingle(paths.parent, child, member, *status))
        throw ReceiptError(ReceiptErrorCode::Storage, "Invalid delegated review receipt");
    return {child, member, *status};
}

} // namespace receipt_detail

namespace {

struct ReceiptPaths {
    receipt_detail::ParentPaths parent;
    QString child;
    QString member;
    QString reviewerChild;
};

QString expectedChild(const QString& reviewerChild, const QString& parent, Role role, const QString& skillToken)
{
    if (role == Role::Reviewer && skillToken.isEmpty()) return reviewerChild;
    if (role == Role::Summarizer && supportsSummaryRole(skillToken))
        return receipt_detail::sha256(QByteArrayLiteral("loom.ai.delegated-summary/v1/") + parent.toLatin1() + '/' + skillToken.toUtf8());
    throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated role or skill revision");
}

ReceiptPaths receiptPaths(const QString& workflowDirectory, const QString& parentRunId, const QString& childId,
                          Role role, const QString& skillToken)
{
    auto parent = receipt_detail::parentPaths(workflowDirectory, parentRunId);
    const auto reviewerChild = ports::delegatedReviewChildId(parentRunId);
    if (childId != expectedChild(reviewerChild, parent.parent, role, skillToken))
        throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated review receipt scope");
    return {std::move(parent), childId, QString::fromLatin1(roleId(role)), reviewerChild};
}

void writeReceipt(const ReceiptPaths& paths, ReceiptStatus status)
{
    receipt_detail::write(paths.parent, encodeSingle(paths.parent.parent, paths.child, paths.member, status));
}

std::optional<ReceiptStatus> recover(const ReceiptPaths& paths)
{
    const auto bytes = receipt_detail::read(paths.parent);
    if (!bytes) return {};
    const auto saved = receipt_detail::decodeSingle(paths.parent, paths.reviewerChild, *bytes);
    if (saved.member != paths.member || saved.child != paths.child)
        throw ReceiptError(ReceiptErrorCode::Duplicate, "Parent Run is already bound to another delegated child");
    if (!receipt_detail::unsettled(saved.status)) return saved.status;

    writeReceipt(paths, ReceiptStatus::Interrupted);
    return ReceiptStatus::Interrupted;
}

} // namespace

bool supportsSummaryRole(const QString& skillToken)
{
    return skillToken.startsWith(QStringLiteral("skill:loom.summary@1.0.0#")) && ports::isSkillPreset(skillToken);
}

QString childIdForRole(const QString& parentRunId, Role role, const QString& skillToken)
{
    return expectedChild(ports::delegatedReviewChildId(parentRunId), receipt_detail::parentDigest(parentRunId), role, skillToken);
}

struct ReviewReceipt::State {
    explicit State(ReceiptPaths location) : paths(std::move(location)), lock(paths.parent.lock())
    {
        receipt_detail::createStore(paths.parent);
        receipt_detail::acquire(lock);
        if (recover(paths))
            throw ReceiptError(ReceiptErrorCode::Duplicate, "Delegated review already has an original receipt");
        receipt_detail::createMarker(paths.parent);
        writeReceipt(paths, status);
    }

    void save(ReceiptStatus next)
    {
        writeReceipt(paths, next);
        status = next;
    }

    ReceiptPaths paths;
    QLockFile lock;
    ReceiptStatus status = ReceiptStatus::Accepted;
};

ReviewReceipt::ReviewReceipt(const QString& workflowDirectory, const QString& parentRunId, const QString& childId,
                             Role role, const QString& skillToken)
    : state_(std::make_unique<State>(receiptPaths(workflowDirectory, parentRunId, childId, role, skillToken))) {}

ReviewReceipt::~ReviewReceipt() = default;

void ReviewReceipt::markStarted()
{
    if (state_->status != ReceiptStatus::Accepted)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Delegated review cannot start from its saved state");
    state_->save(ReceiptStatus::Started);
}

void ReviewReceipt::settle(ReceiptStatus status)
{
    const bool completed = status == ReceiptStatus::Completed && state_->status == ReceiptStatus::Started;
    const bool stopped = (status == ReceiptStatus::Failed || status == ReceiptStatus::Cancelled) && receipt_detail::unsettled(state_->status);
    if (!completed && !stopped)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Delegated review cannot settle from its saved state");
    state_->save(status);
}

std::optional<ReceiptStatus> ReviewReceipt::inspect(const QString& workflowDirectory, const QString& parentRunId,
                                                   const QString& childId, Role role, const QString& skillToken)
{
    const auto paths = receiptPaths(workflowDirectory, parentRunId, childId, role, skillToken);
    if (!receipt_detail::hasStore(paths.parent)) return {};
    QLockFile lock(paths.parent.lock());
    receipt_detail::acquire(lock);
    return recover(paths);
}

} // namespace loom_ai::delegation
