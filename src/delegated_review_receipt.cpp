#include "delegated_review_receipt.hpp"

#include <loom_ai/delegated_review.hpp>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QSaveFile>
#include <initializer_list>
#include <utility>

namespace loom_ai::delegation {
namespace {

constexpr qint64 maxReceiptBytes = 4096;
constexpr auto receiptFileName = "receipt.json";

QString sha256(const QByteArray& bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

struct ReceiptPaths {
    QString store;
    QString parent;
    QString child;

    QString marker() const { return QDir(store).filePath(parent); }
    QString receipt() const { return QDir(marker()).filePath(QLatin1String(receiptFileName)); }
    QString lock() const { return QDir(store).filePath(parent + QStringLiteral(".lock")); }
};

ReceiptPaths receiptPaths(const QString& workflowDirectory, const QString& parentRunId, const QString& childId)
{
    const auto encodedParent = parentRunId.toUtf8();
    if (!QDir::isAbsolutePath(workflowDirectory) || workflowDirectory.contains(QChar::Null) || parentRunId.isEmpty() ||
        QString::fromUtf8(encodedParent.constData(), encodedParent.size()) != parentRunId ||
        childId != ports::delegatedReviewChildId(parentRunId))
        throw ReceiptError(ReceiptErrorCode::Invalid, "Invalid delegated review receipt scope");
    return {QDir(workflowDirectory).filePath(QStringLiteral("delegations")),
            sha256(QByteArrayLiteral("loom.ai.delegated-review-receipt/v1/") + encodedParent), childId};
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

QByteArray encode(const ReceiptPaths& paths, ReceiptStatus status)
{
    QJsonObject record{{QStringLiteral("format"), 1}, {QStringLiteral("parent"), paths.parent},
        {QStringLiteral("child"), paths.child}, {QStringLiteral("role"), QStringLiteral("reviewer")},
        {QStringLiteral("status"), QString(statusName(status))}};
    const auto digest = sha256(QJsonDocument(record).toJson(QJsonDocument::Compact));
    record.insert(QStringLiteral("sha256"), digest);
    return QJsonDocument(record).toJson(QJsonDocument::Compact);
}

void writeReceipt(const ReceiptPaths& paths, ReceiptStatus status)
{
    const auto bytes = encode(paths, status);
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

std::optional<ReceiptStatus> recover(const ReceiptPaths& paths)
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
    file.close();

    const auto record = QJsonDocument::fromJson(bytes);
    const auto status = readStatus(record.object().value(QStringLiteral("status")).toString());
    if (!status || bytes != encode(paths, *status))
        throw ReceiptError(ReceiptErrorCode::Storage, "Invalid delegated review receipt");
    if (!unsettled(*status)) return status;

    writeReceipt(paths, ReceiptStatus::Interrupted);
    return ReceiptStatus::Interrupted;
}

} // namespace

struct ReviewReceipt::State {
    explicit State(ReceiptPaths location) : paths(std::move(location)), lock(paths.lock())
    {
        if (!QDir().mkpath(paths.store))
            throw ReceiptError(ReceiptErrorCode::Storage, "Cannot open delegated review receipt directory");
        acquire(lock);
        if (recover(paths))
            throw ReceiptError(ReceiptErrorCode::Duplicate, "Delegated review already has an original receipt");
        if (!QDir(paths.store).mkdir(paths.parent))
            throw ReceiptError(ReceiptErrorCode::Storage, "Cannot create delegated review receipt marker");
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

ReviewReceipt::ReviewReceipt(const QString& workflowDirectory, const QString& parentRunId, const QString& childId)
    : state_(std::make_unique<State>(receiptPaths(workflowDirectory, parentRunId, childId))) {}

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
    const bool stopped = (status == ReceiptStatus::Failed || status == ReceiptStatus::Cancelled) && unsettled(state_->status);
    if (!completed && !stopped)
        throw ReceiptError(ReceiptErrorCode::Invalid, "Delegated review cannot settle from its saved state");
    state_->save(status);
}

std::optional<ReceiptStatus> ReviewReceipt::inspect(const QString& workflowDirectory, const QString& parentRunId,
                                                   const QString& childId)
{
    const auto paths = receiptPaths(workflowDirectory, parentRunId, childId);
    const QFileInfo store(paths.store);
    if (!store.exists() && !store.isSymLink()) return {};
    if (!store.isDir())
        throw ReceiptError(ReceiptErrorCode::Storage, "Cannot open delegated review receipt directory");
    QLockFile lock(paths.lock());
    acquire(lock);
    return recover(paths);
}

} // namespace loom_ai::delegation
