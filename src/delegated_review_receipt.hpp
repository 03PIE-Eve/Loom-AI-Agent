#pragma once

#include "delegated_review.hpp"
#include <QByteArray>
#include <QString>
#include <memory>
#include <optional>
#include <stdexcept>

class QLockFile;

namespace loom_ai::delegation {

enum class ReceiptStatus { Accepted, Started, Completed, Failed, Cancelled, Interrupted };
enum class ReceiptErrorCode { Invalid, Busy, Duplicate, Storage };

bool supportsSummaryRole(const QString& skillToken);
QString childIdForRole(const QString& parentRunId, Role role = Role::Reviewer, const QString& skillToken = {});

class ReceiptError final : public std::runtime_error {
public:
    ReceiptError(ReceiptErrorCode code, const char* message) : std::runtime_error(message), code(code) {}
    const ReceiptErrorCode code;
};

class ReviewReceipt final {
public:
    ReviewReceipt(const QString& workflowDirectory, const QString& parentRunId, const QString& childId,
                  Role role = Role::Reviewer, const QString& skillToken = {});
    ~ReviewReceipt();
    ReviewReceipt(const ReviewReceipt&) = delete;
    ReviewReceipt& operator=(const ReviewReceipt&) = delete;

    void markStarted();
    void settle(ReceiptStatus);

    // Acquires the Run lock before recovering a receipt left open by its owner.
    // Busy indicates a live owner; Duplicate indicates a different saved child.
    static std::optional<ReceiptStatus> inspect(const QString& workflowDirectory, const QString& parentRunId,
                                                const QString& childId, Role role = Role::Reviewer,
                                                const QString& skillToken = {});

private:
    struct State;
    std::unique_ptr<State> state_;
};

namespace receipt_detail {

// Shared storage namespace across every delegated Run format.
struct ParentPaths {
    QString store;
    QString parent;

    QString marker() const;
    QString receipt() const;
    QString lock() const;
};

struct SingleRecord {
    QString child;
    QString member;
    ReceiptStatus status;
};

QString sha256(const QByteArray&);
bool validDigest(const QString&);
bool ownsReceipt(const QString& parent, const QByteArray& bytes);
QString parentDigest(const QString& parentRunId);
ParentPaths parentPaths(const QString& directory, const QString& parentRunId);
bool hasStore(const ParentPaths&);
void createStore(const ParentPaths&);
void createMarker(const ParentPaths&);
void acquire(QLockFile&);
std::optional<QByteArray> read(const ParentPaths&);
void write(const ParentPaths&, const QByteArray&);
QLatin1String statusName(ReceiptStatus);
std::optional<ReceiptStatus> readStatus(const QString&);
bool unsettled(ReceiptStatus);
SingleRecord decodeSingle(const ParentPaths&, const QString& reviewerChild, const QByteArray&);

} // namespace receipt_detail

} // namespace loom_ai::delegation
