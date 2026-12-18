# Loom AI Agent

Agent orchestrates conversation turns with Wuwe. [Session](https://github.com/03PIE-Eve/Loom-AI-Session) admits runs, publishes the scoped model ports and saves public history. LLM performs individual model requests. [Harness](https://github.com/03PIE-Eve/Loom-AI-Harness) handles approvals, tool dispatch and receipts. Agent requires Harness in the range `[0.18.0, 0.19.0)` declared in [package.json](package.json).

## Optional platform actions

When Harness offers a live platform tool, Agent exposes a platform preset without attachments. Wuwe carries the original model call ID and its own action ID through one approved action. The second request can summarize the shared result only. Removing the [bridge](https://github.com/03PIE-Eve/Loom-AI-Capability-Bridge) withdraws this preset. Ordinary analysis and direct chat remain available.

## Removing Agent data

Ordinary removal keeps Agent data. With **Remove all local data** selected, Loom calls the Agent factory after the instance has stopped. This build requires the Windows SDK providing `plugin_runtime/module/qt_local_data_files.hpp`. The SDK pins directories and opens private files by handle. The Agent validates its own checkpoint, receipt and question database formats before requesting deletion.

The default locations are `loom-ai-agent/workflows` and `loom-ai-agent/questions` under the application data directory. The same checks apply to absolute `workflowDir` and `questionJournalDir` paths supplied by Loom. Only recognized material checkpoints, requirements coverage checkpoints, delegated or team receipts and user question records are eligible. Skills, source documents, unrelated files, Session history and Harness journals remain under their original owners. Configured directories are never recursively removed. A locked file, hard link or redirected path can prevent cleanup. Close active instances and retry after resolving the conflict.

Agent 0.23 adds a Loom application identifier to each new Wuwe question run. Cleanup checks SQLite integrity, schema and ownership of every run. Older suspended runs remain identifiable through Loom's question metadata. Only default directories and locations in the supplied configurations are inspected.

Preflight verifies every configured location before any deletion. Unrelated documents and databases are left alone. If enumeration fails, a recognizable checkpoint or receipt is damaged, or a question database has mixed or ambiguous ownership, cleanup returns an error and keeps the data. Resolve the problem and retry. Removal is idempotent. A failure during Windows file disposal can leave some of the verified files already removed.

## Build decision

Wuwe 1.0.0 owns the model/tool loop. The independent Agent package links its C++20 implementation privately into the service DLL. Loom's model port supplies the approved provider and context, and the Harness port supplies tools and approvals. Qt service code and the installed business contracts continue to compile as C++17.

This plugin uses Wuwe's runner, Planning, team runtime and Skills APIs with host-supplied adapters. Its pinned archive supplies the headers, JSON dependency, LLM support files and Skills source files. The normal Release preset builds them offline with the same MSVC toolchain and dynamic CRT as the host. The archive and its regeneration instructions are in [third_party/wuwe](third_party/wuwe/UPSTREAM.md).

The optional `TeamTextPort` runs review and structured summary concurrently under one parent Run, with a separate model call and cancellation source for each role. It mounts when the session owner supplies the versioned `TeamTextModelPort`. Parent completion waits for both children and their model calls to drain. The shared parent receipt preserves each role's outcome across an interruption. [Team execution design](src/delegated-review-design.md#b-091b-双角色并行)

## Run ownership

The root owns a child runtime that requires the Session model port and Harness services. The child publishes the Agent endpoint when both dependencies resolve. Each accepted Run has a cancellation source, public update stream and completion promise. Wuwe drives the conversation on a worker. A model adapter publishes the available tool descriptions for each model call. A tool adapter sends requested actions to Harness using the advertised generations. Harness owns approval and actual effects. The Agent returns only citations received from successful actions within the task's admitted material scope.

The adapters queue model and tool operations onto the Qt service owner's thread and return their results to Wuwe. The owner event loop receives approvals and cancellation while a worker waits. Retirement closes admission, requests cancellation and drains accepted port calls, callbacks and workers before releasing their resources. A Run is limited to 16 model calls and 16 tool requests per model response.

When Session publishes `AgentContextPort`, ordinary analysis, materials and workspace search can measure each Wuwe model step before generation. Agent reserves output space and can omit older complete question–answer pairs. Session keeps the latest pair, current prompt and verified tool continuation, and asks the model gateway to measure the candidate. Agent generates from the latest accepted measurement. This affects a single request and leaves stored history intact.

## Conversation goals

The goal service is a separate child bound to `GoalModelPort`. A text goal can run without the Harness because the model receives an empty tool catalog. Reusing the material preset would tie text goals to the availability of execution and approval services. The goal adapter shares the owner-thread task bridge and `llm_agent_runner` with ordinary Agent runs.

Session admits one round and supplies the goal and approved reports through its model port. The Agent forwards the exact round identity, validates the returned disposition, and releases the report when Wuwe finishes. Cancelling an admitted round or retiring either endpoint requests cancellation and waits for the issued model call to settle. Session owns goal storage, the round budget and admission of any later round.

The optional goal control service uses `GoalControlModelPort` to run the current goal tools through Wuwe. An owner that provides the compatible gateway can read the current goal and accept a pause proposal for settlement with the final report. The basic text goal service has its own port.

With the Session goal workspace search port, Wuwe can request one literal search in an authorized goal round. Session requests Harness approval and Files performs the search. Agent returns the original report, search receipt, and any accepted pause proposal for the session owner to settle.

With the Session workspace search skill port and the literal Harness tool, Agent exposes the **工作区检索审阅** preset for manual selection. Wuwe checks the dependency and activates the selected revision before the first model request. The active Run uses only literal search and keeps each action behind the existing Harness approval.

## Conversation reminder proposals

The optional reminder proposal service runs one Wuwe decision with an empty tool catalog. It forwards only an admitted request ID to Session's `ReminderProposalModelPort`, checks the typed decision and returns it to Session. UI presents the proposed operation for confirmation. Harness owns reminder edits and delivery. Cancelling the request or retiring the model gateway drains the admitted model call before releasing the proposal service.

## Session presets

The optional plan service generates a bounded list of proposed steps from admitted messages. The Agent advertises `plan` while this service is available, checks the typed response and publishes each returned step with a stable event ID. The final response contains the same checklist. These items describe proposed work and do not execute actions or report completion. An in-flight plan is cancelled when its provider retires. Other presets retain their original dependencies. The optional policies port reports whether each available preset accepts materials.

## Plan review

The optional `PlanReviewPort` is a separate child with a dependency on `PlanningPort`. A compatible session owner prepares a draft for one admitted Run. The Agent validates the ordered steps and uses Wuwe Planning to stop at an approval gate. The preparation settles with the frozen draft, so waiting for a user holds neither the model call nor the Wuwe worker.

The session owner persists the draft and the explicit decision in scoped history. After a restart, the Agent can reconstruct its single gated checklist publication step from the digest of the exact saved draft. Approval advances that Wuwe step and rejection returns without executing it. The decision stage uses no model or tool calls. The session owner applies the accepted result to history once. Retirement cancels and drains work already issued. The ordinary `plan` preset retains its existing entry point and checklist. [Shared contract](https://github.com/03PIE-Eve/Loom-AI-Contracts/blob/506ef099b8fb95d9befa060b39f2391b5f93857a/include/loom_ai/plan_review.hpp)

## User questions

The optional `UserQuestionPort` is available when a compatible session owner supplies `UserQuestionModelPort`. Wuwe can return final text or suspend a Run at the local `ask_user_question` tool. A batch supports single and multiple choices, custom text, and an explicit skip. The Agent resumes from the same checkpoint with the exact admitted answers and restores the original provider tool call IDs. The model gateway remains responsible for admitting each model request.

Wuwe keeps its checkpoint in the Agent's private SQLite journal. Waiting uses no running model request or worker. A provider restart preserves completed waits at the same storage location. An explicit cancellation retires the matching pending batch. The instance's optional `questionJournalDir` is an absolute journal directory. Its default is `loom-ai-agent/questions` under the application's local data directory. [Shared contract](https://github.com/03PIE-Eve/Loom-AI-Contracts/blob/506ef099b8fb95d9befa060b39f2391b5f93857a/include/loom_ai/user_question.hpp) · [SQLite sources](third_party/sqlite/README.md)

## Workflow templates

The optional `WorkflowTemplatePort` binds to a compatible `WorkflowStageModelPort`. The first template, “需求与方案对照审阅”, extracts acceptance criteria from the user's requirements, checks the proposal against each criterion and publishes a Markdown comparison. The Agent verifies the source quotations and publishes typed phase and member states. This text workflow uses the model gateway and Wuwe Planning.

The session owner admits each stage on the original model route. The Agent records verified phase results beneath `workflowDir/templates` and reuses them on explicit resume of the same Run. Inspecting a checkpoint or a completed report makes no model request. An interrupted model stage receives a new attempt identity on resume. Cancelling the workflow stops further stages. [Workflow design](src/workflow-design.md#需求与方案对照审阅)

## Preset policies and tools

The Agent owns the preset catalog and selects the policy once when it accepts a Run. UI presents the selection. Session stores the conversation preference and records the accepted preset with the Run. The `materials` policy offers `read_material` when the Harness advertises it. Each model step captures the current generation, and the Harness checks generation and permission again before execution. The `analysis` policy accepts messages alone and supplies an empty tool catalog. Both policies reject calls outside their advertised catalog. Unknown preset IDs fail before a model request.

The optional `loom.ai.agent.presets` service lets clients discover IDs and labels and start a Run with a chosen policy. It shares the Agent loop with `loom.ai.agent`, which uses the default materials policy and accepts approval replies. A saved non-default choice requires the preset-aware service.

The “委派文字审阅” preset appears when Session provides the delegated-review port. Wuwe assigns one child to review the user's current message. Session checks permission and supplies the fixed role and message. The timeline records the child's dispatch and successful completion. Cancelling a review or removing either service drains the child before the Agent releases the Run.

The Agent records one private lifecycle receipt per parent Run in `workflowDir/delegations`. A duplicate parent cannot dispatch another child. A previously unfinished receipt is marked interrupted when that identity is submitted after a restart. Session keeps the original status and report in its task history. An explicit retry uses a new Run. [Delegated review design](src/delegated-review-design.md#b-081-单子任务控制)

For the parallel review and summary preset, Wuwe tracks both role assignments in one team session. The Agent's shared receipt records each claim, member generation and terminal result digest. Reopening preserves settled roles, marks unfinished roles interrupted and prevents another dispatch for the original Run. Session stores the reports in the conversation. [Team board design](src/delegated-review-design.md#b-092-共享任务板)

`TeamTextBoardPort` exposes the original Run's board. The Agent returns both role assignments from the same live Wuwe session or their terminal states from the saved receipt. The conversation owner can use this read-only status alongside its reports. [Team status design](src/delegated-review-design.md#b-094b-团队状态提供方)

The “读取资料并生成摘要” preset uses Wuwe Planning to read one selected document after approval and summarize it through the LLM gateway. It appears when the optional workflow and receipt services are available. An explicit retry for the same task reconciles any earlier read against Harness's journal. A confirmed read can be reused with the current model permission. An uncertain or refused read stops the workflow. Each task's checkpoint stores step state, receipt identity and digests. The Agent configuration can set an absolute `workflowDir`; the default is `loom-ai-agent/workflows` under the application's local data directory.

The “查找工作区内容” preset uses the optional Harness workspace search ports. Wuwe's first model request offers the available literal search, path glob and regular expression tools. Harness versions with only the literal port continue to offer literal search. The Agent accepts one proposed call across the entire first tool catalog and routes approval through the port that admitted the action. The provider's original call ID travels with Wuwe's local action ID and the published tool generation. Session binds the authorized directory and model route to the Run. Harness verifies approval and dispatches the search to Files. The Agent rejects workspace tool replies with material references. If the search returned files and a compatible Harness exposes `read_workspace_file`, the second model request offers one optional read of an exact discovered path. Harness requests separate approval before reading. The Agent sends at most one final model request after a successful read, with every tool withdrawn. A denied, failed or retired read ends the turn. The model can answer from the search results on the second request, including when an older Harness lacks the read port.

## Text Skills

“结构化摘要 (1.0.0)” summarizes the current message. When Session provides the skill model port, it appears alongside any explicitly configured local Skills. Set the Agent instance's `skillsDir` to an absolute local drive folder containing trusted Skill packages. Each direct subfolder holds a Wuwe `skill.json` and the instruction files it declares. Each resource needs its exact raw UTF-8 byte count and SHA-256. The package may declare versioned dependencies on other admitted text Skills. Tool, capability and knowledge requirements, scripts and binary resources are rejected. Package errors are reported to the application log.

Selecting the built-in structured summary runs one Wuwe summarizer with the existing text-only Skill permission. Its private receipt records the child and its original parent Run. The original turn contains the summary, and an explicit retry creates a new Run. [Structured summary role](src/delegated-review-design.md#b-082-内置结构化摘要角色)

Restart the Agent instance to load a changed catalog. The selection identifies the precise version, resolved packages and projected instructions. Re-select a changed Skill before sending another message. Each package may have eight text resources and a 16 KiB manifest. The catalog accepts 32 local packages, and a resolved instruction set occupies at most 24 KiB. [Wuwe manifest example](https://github.com/lkimuk/Wuwe/blob/v1.0.0/examples/skills/review/skill.json)

The “自动选择技能” preset asks the model to answer the current message directly or choose a single published Skill. The model receives the versioned names and labels before choosing. A selection activates its frozen Wuwe instruction set and makes one further model call. Separate versions have separate names such as `loom.summary@1.0.0`. The preset requires the Skill model and routing gateways. The timeline records the activated revision.

## Distribution

Agent 0.26.0 and Harness 0.18.0 target Loom 2.2.0. Keep Agent 0.25.0 with Harness 0.17.0 on Loom 2.1.0. Back up the workspace and plugin data before switching workbench versions.

Build against Workbench SDK 2.2.0 (contract 9), PluginRuntime 1.0.0 and LoomAiContracts 3.2.0 exactly. Restart the workbench to activate an update. Its Qt plugin ID is `loom.ai.agent`. Select the matching x64 MSVC toolchain and set `PLUGIN_RUNTIME_WORKBENCH_SDK`, `PLUGIN_RUNTIME_QT5152_ROOT` and `LOOM_AI_CONTRACTS` to the installation prefixes.

```powershell
cmake --preset msvc-release
cmake --build --preset msvc-release
ctest --preset msvc-release --no-tests=error -R '^loom_ai\.agent_lifecycle$'
cmake --build --preset msvc-release --target loom_ai_agent_package
```

The focused check exercises startup with dependencies absent, shutdown, and remount without a model. Run the full Agent suite separately with `ctest --preset msvc-release` when validating model interactions.
