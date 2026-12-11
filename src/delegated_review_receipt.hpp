#pragma once

#include "delegated_review.hpp"
#include <QString>
#include <memory>
#include <optional>
#include <stdexcept>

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

} // namespace loom_ai::delegation
