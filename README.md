# Loom AI Agent

Orchestrate conversation turns using the model and execution services.

## Run ownership

The root owns one child Runtime that requires the model and Harness services. The child publishes the Agent endpoint when both dependencies resolve. Each accepted Run gets its own continuation, cancellation source, public update stream and completion promise. The Agent asks the model for a next action, freezes the advertised tool generations for that call, and sends each requested action to Harness in order. Harness owns approval and actual effects. The Agent returns only citations received from successful actions within the task's admitted material scope.

Only one provider operation is in flight for each Run. A Qt owner-thread timer observes its completion and forwards caller cancellation while the Run is active. The service retains the asynchronous invocation lease until the provider settles. Retirement closes admission and signals every active Run. The timer stops once the last Run drains. A Run is limited to 16 model steps and 16 actions per step.

## Session presets

The optional plan service generates a bounded list of proposed steps from admitted messages. The Agent advertises `plan` while this service is available, checks the typed response and publishes each returned step with a stable event ID. The final response contains the same checklist. These items describe proposed work and do not execute actions or report completion. An in-flight plan is cancelled when its provider retires. Other presets retain their original dependencies. The optional policies port reports whether each available preset accepts materials.

The Agent owns the preset catalog and selects the policy once when it accepts a Run. The LLM page stores the conversation preference and records the accepted preset with the Run. The `materials` policy offers `read_material` when the Harness advertises it. Each model step captures the current generation, and the Harness checks generation and permission again before execution. The `analysis` policy accepts messages alone and supplies an empty tool catalog. Both policies reject calls outside their advertised catalog. Unknown preset IDs fail before a model request.

Contracts 1.1 adds the optional `loom.ai.agent.presets/v1` endpoint alongside `loom.ai.agent/v1`. Adding a virtual method to the existing interface or extending its by-value `RunInput` would change the binary contract. Both published ports call the same Agent run loop. Clients using the original port get the default materials policy. Clients with 1.1 can discover IDs and display labels, start a Run with an explicit ID, and answer approvals via the original port. With an older Agent, the LLM can still invoke the original port. A saved non-default choice requires the preset-aware endpoint.

## Distribution

This service builds against the installed PluginRuntime SDK and the separately installed LoomAiContracts 1.x CMake package. Its Qt plugin ID is `loom.ai.agent`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_agent_package
```
