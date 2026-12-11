#pragma once

#include "delegated_review_receipt.hpp"
#include <loom_ai/team_text.hpp>
#include <QUuid>
#include <array>

namespace loom_ai::team_text {

struct Assignment {
    ports::TeamTextChild child;
    QString memberId;
    QString capability;
    QString generation;
};

using Assignments = std::array<Assignment, 2>;

struct BoardEntry {
    Assignment assignment;
    delegation::ReceiptStatus status = delegation::ReceiptStatus::Accepted;
    ports::TeamTextRoleError error = ports::TeamTextRoleError::None;
    QString outcomeSha256;
};

using BoardSnapshot = std::array<BoardEntry, 2>;

inline bool validGeneration(const QString& generation)
{
    const QUuid parsed(generation);
    return !parsed.isNull() && parsed.toString(QUuid::WithoutBraces) == generation;
}

inline bool sameAssignment(const Assignment& left, const Assignment& right)
{
    return ports::sameTeamTextChild(left.child, right.child) && left.memberId == right.memberId &&
        left.capability == right.capability && left.generation == right.generation;
}

} // namespace loom_ai::team_text
