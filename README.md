# Loom AI Agent

Orchestrate conversation turns with Wuwe, using Loom's model and execution services.

## Build decision

Wuwe 1.0.0 owns the model/tool loop. The independent Agent package links its C++20 implementation privately into the service DLL. Loom's model port supplies the approved provider and context, and the Harness port supplies tools and approvals. Qt service code and the installed business contracts continue to compile as C++17.

The upstream SDK builds a single library that also integrates HTTP transports, optional SQLite storage, and document parsing. This plugin uses the runner, Planning and multi-agent team APIs with host-supplied adapters. Its pinned source archive supplies the upstream headers, JSON dependency and two compiled LLM support files that these APIs use. The normal Release preset builds them from source, using the same MSVC toolchain and dynamic CRT as the host. This keeps the plugin independently reproducible on an offline build machine. The archive and its regeneration instructions are in [third_party/wuwe](third_party/wuwe/UPSTREAM.md).

## Run ownership

The root owns a child Runtime that requires the model and Harness services. The child publishes the Agent endpoint when both dependencies resolve. Each accepted Run has a cancellation source, public update stream and completion promise. Wuwe drives the conversation on a worker. A model adapter publishes the available tool descriptions for each model call. A tool adapter sends requested actions to Harness using the advertised generations. Harness owns approval and actual effects. The Agent returns only citations received from successful actions within the task's admitted material scope.

The adapters queue model and tool operations onto the Qt service owner's thread and return their results to Wuwe. The owner event loop receives approvals and cancellation while a worker waits. Retirement closes admission, requests cancellation and drains accepted port calls, callbacks and workers before releasing their resources. A Run is limited to 16 model calls and 16 tool requests per model response.

## Session presets

The optional plan service generates a bounded list of proposed steps from admitted messages. The Agent advertises `plan` while this service is available, checks the typed response and publishes each returned step with a stable event ID. The final response contains the same checklist. These items describe proposed work and do not execute actions or report completion. An in-flight plan is cancelled when its provider retires. Other presets retain their original dependencies. The optional policies port reports whether each available preset accepts materials.

The Agent owns the preset catalog and selects the policy once when it accepts a Run. The LLM page stores the conversation preference and records the accepted preset with the Run. The `materials` policy offers `read_material` when the Harness advertises it. Each model step captures the current generation, and the Harness checks generation and permission again before execution. The `analysis` policy accepts messages alone and supplies an empty tool catalog. Both policies reject calls outside their advertised catalog. Unknown preset IDs fail before a model request.

Contracts 1.1 adds the optional `loom.ai.agent.presets/v1` endpoint alongside `loom.ai.agent/v1`. Adding a virtual method to the existing interface or extending its by-value `RunInput` would change the binary contract. Both published ports call the same Agent run loop. Clients using the original port get the default materials policy. Clients with 1.1 can discover IDs and display labels, start a Run with an explicit ID, and answer approvals via the original port. With an older Agent, the LLM can still invoke the original port. A saved non-default choice requires the preset-aware endpoint.

## Distribution

The “委派文字审阅” preset appears when the LLM provides the delegated-review gateway. Wuwe assigns one child to review the user's current message. The LLM checks permission and supplies the fixed role and message. The timeline records the child's dispatch and successful completion. Cancelling a review or removing either service drains the child before the Agent releases the Run.

The “读取资料并生成摘要” preset uses Wuwe Planning to read one selected document after approval and summarize it through the LLM gateway. It appears when the optional workflow and receipt services are available. An explicit retry for the same task reconciles any earlier read against Harness's journal. A confirmed read can be reused with the current model permission. An uncertain or refused read stops the workflow. Each task's checkpoint stores step state, receipt identity and digests. The Agent configuration can set an absolute `workflowDir`; the default is `loom-ai-agent/workflows` under the application's local data directory.

This service builds against the installed PluginRuntime SDK and the separately installed LoomAiContracts 1.6 CMake package. Its Qt plugin ID is `loom.ai.agent`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release
cmake --build --preset msvc-release --target loom_ai_agent_package
```
