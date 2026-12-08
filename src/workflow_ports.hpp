#pragma once

#include "material_workflow.hpp"
#include <loom_ai/action_receipts.hpp>
#include <loom_ai/workflow_material.hpp>

struct WorkflowPorts {
    plugin_runtime::ServiceRef<loom_ai::ports::WorkflowMaterialPort> gateway;
    plugin_runtime::ServiceRef<loom_ai::ports::ActionReceiptPort> receipts;
    plugin_runtime::CancellationToken lifetime;
};

// These operations run on the service owner. Exceptions retain the SDK
// cause when the framework passes an asynchronous failure back to Loom.
struct PortFailure {
    plugin_runtime::ErrorInfo error;
};

loom_ai::workflow::Scope workflowScope(const WorkflowPorts&, const loom_ai::ports::RunInput&, const QString& directory);
loom_ai::workflow::Receipt workflowReceipt(const WorkflowPorts&, const loom_ai::workflow::Ticket&);
void proposeWorkflowRead(const WorkflowPorts&, const QString& runId, const QString& action);
