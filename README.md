# Loom AI Agent

Orchestrate conversation turns using the model and execution services.

## Run ownership

The root owns one child Runtime that requires the model and Harness services. The child publishes the Agent endpoint when both dependencies resolve. Each accepted Run gets its own continuation, cancellation source, public update stream and completion promise. The Agent asks the model for a next action, freezes the advertised tool generations for that call, and sends each requested action to Harness in order. Harness owns approval and actual effects. The Agent returns only citations received from successful actions within the task's admitted material scope.

Only one provider operation is in flight for each Run. A Qt owner-thread timer observes its completion and forwards caller cancellation while the Run is active. The service retains the asynchronous invocation lease until the provider settles. Retirement closes admission and signals every active Run. The timer stops once the last Run drains. A Run is limited to 16 model steps and 16 actions per step.

## Distribution

This service builds against the installed PluginRuntime SDK and the separately installed LoomAiContracts 1.x CMake package. Its Qt plugin ID is `loom.ai.agent`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_agent_package
```
