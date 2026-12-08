#include "workflow_ports.hpp"
#include <optional>

namespace pr = plugin_runtime;
namespace wf = loom_ai::workflow;
using namespace loom_ai::ports;

wf::Scope workflowScope(const WorkflowPorts& ports, const RunInput& input, const QString& directory)
{
    if (input.materialIds.size() != 1 || input.snapshots.size() != 1)
        throw PortFailure{pr::makeError(pr::ErrorCode::InvalidArgument, "Select one document to run the workflow")};
    std::optional<pr::Result<WorkflowScope>> scope;
    const auto access = ports.gateway.withService([&](WorkflowMaterialPort& port) { scope.emplace(port.scope(input.runId)); });
    if (!access.hasValue()) throw PortFailure{access.error()};
    if (!scope->hasValue()) throw PortFailure{scope->error()};
    const auto& snapshot = input.snapshots.front();
    const auto& selected = scope->value().material;
    if (selected.id != input.materialIds.front() || selected.id != snapshot.id || selected.name != snapshot.name ||
        selected.sha256 != snapshot.sha256 || !selected.bytes.isEmpty() || !snapshot.bytes.isEmpty())
        throw PortFailure{pr::makeError(pr::ErrorCode::InvalidArgument, "Workflow scope differs from accepted document")};
    return {directory.toStdWString(), scope->value().taskId.toStdString(), input.runId.toStdString(),
            selected.id.toStdString(), selected.sha256.toStdString()};
}

wf::Receipt workflowReceipt(const WorkflowPorts& ports, const wf::Ticket& ticket)
{
    const auto run = QString::fromStdString(ticket.runId);
    const auto action = QString::fromStdString(ticket.actionId);
    ActionReceipt receipt;
    const auto access = ports.receipts.withService([&](ActionReceiptPort& port) { receipt = port.lookup(run, action); });
    if (!access.hasValue()) throw PortFailure{access.error()};
    auto status = wf::Status::Uncertain;
    if (receipt.runId == run && receipt.actionId == action && receipt.status == ActionReceiptStatus::Absent)
        status = wf::Status::Absent;
    else if (receipt.runId == run && receipt.actionId == action && receipt.toolName == "read_material") {
        if (receipt.status == ActionReceiptStatus::Completed && receipt.harnessApproved && receipt.ownerCheckout &&
            !receipt.generation.isEmpty() && receipt.references == QStringList{receipt.materialId})
            status = wf::Status::Completed;
        else if (receipt.status == ActionReceiptStatus::Denied) status = wf::Status::Denied;
        else if (receipt.status == ActionReceiptStatus::Cancelled) status = wf::Status::Cancelled;
    }
    return {status, receipt.materialId.toStdString(), receipt.snapshotSha256.toStdString(), receipt.resultSha256.toStdString()};
}

void proposeWorkflowRead(const WorkflowPorts& ports, const QString& runId, const QString& action)
{
    std::optional<pr::Result<void>> proposed;
    const auto access = ports.gateway.withService([&](WorkflowMaterialPort& port) {
        proposed.emplace(port.proposeRead(runId, action));
    });
    if (!access.hasValue()) throw PortFailure{access.error()};
    if (!proposed->hasValue()) throw PortFailure{proposed->error()};
}
