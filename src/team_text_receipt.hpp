#pragma once

#include "delegated_review_receipt.hpp"
#include <loom_ai/team_text.hpp>
#include <array>
#include <memory>
#include <optional>

namespace loom_ai::delegation {

class TeamTextReceipt final {
public:
    TeamTextReceipt(const QString& workflowDirectory, const ports::TeamTextIdentity&);
    ~TeamTextReceipt();
    TeamTextReceipt(const TeamTextReceipt&) = delete;
    TeamTextReceipt& operator=(const TeamTextReceipt&) = delete;

    void markStarted(ports::TeamTextRole);
    void settle(ports::TeamTextRole, ReceiptStatus);

    // In role order, after repairing unsettled slots for the exact owner.
    // A live lease is Busy. A different admitted identity is Duplicate.
    static std::optional<std::array<ReceiptStatus, 2>> inspect(const QString& workflowDirectory,
                                                               const ports::TeamTextIdentity&);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace loom_ai::delegation
