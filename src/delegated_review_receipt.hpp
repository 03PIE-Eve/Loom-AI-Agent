#pragma once

#include <QString>
#include <memory>
#include <optional>
#include <stdexcept>

namespace loom_ai::delegation {

enum class ReceiptStatus { Accepted, Started, Completed, Failed, Cancelled, Interrupted };
enum class ReceiptErrorCode { Invalid, Busy, Duplicate, Storage };

class ReceiptError final : public std::runtime_error {
public:
    ReceiptError(ReceiptErrorCode code, const char* message) : std::runtime_error(message), code(code) {}
    const ReceiptErrorCode code;
};

class ReviewReceipt final {
public:
    ReviewReceipt(const QString& workflowDirectory, const QString& parentRunId, const QString& childId);
    ~ReviewReceipt();
    ReviewReceipt(const ReviewReceipt&) = delete;
    ReviewReceipt& operator=(const ReviewReceipt&) = delete;

    void markStarted();
    void settle(ReceiptStatus);

    // Acquires the Run lock before recovering a receipt left open by its owner.
    // A live owner is reported as Busy.
    static std::optional<ReceiptStatus> inspect(const QString& workflowDirectory, const QString& parentRunId,
                                                const QString& childId);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace loom_ai::delegation
