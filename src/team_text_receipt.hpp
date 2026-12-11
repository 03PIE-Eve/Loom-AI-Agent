#pragma once

#include "team_text_board.hpp"
#include <memory>
#include <optional>

namespace loom_ai::delegation {

class TeamTextReceipt final {
public:
    TeamTextReceipt(const QString& workflowDirectory, const ports::TeamTextIdentity&, const team_text::Assignments&);
    ~TeamTextReceipt();
    TeamTextReceipt(const TeamTextReceipt&) = delete;
    TeamTextReceipt& operator=(const TeamTextReceipt&) = delete;

    void markStarted(const team_text::Assignment&);
    void settle(const team_text::Assignment&, const ports::TeamTextRoleResult&);

    // In role order, after repairing unsettled slots for the exact owner.
    // A live lease is Busy. A different admitted identity is Duplicate.
    static std::optional<team_text::BoardSnapshot> inspect(const QString& workflowDirectory, const ports::TeamTextIdentity&);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace loom_ai::delegation
