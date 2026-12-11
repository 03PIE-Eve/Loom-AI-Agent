#pragma once

#include <functional>
#include <string>

namespace loom_ai::review {
enum class PlanGate { Waiting, Accepted, Cancelled };

// Runs on the coordinator worker and drains any native Wuwe executor before returning.
PlanGate runPlanGate(const std::string& draftKey, bool approve, const std::function<bool()>& cancelled);
}
