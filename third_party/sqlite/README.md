# SQLite 3.55.0

The Agent's Wuwe run store statically links the SQLite amalgamation. The local archive contains the two unmodified source members of the upstream release. Their hashes match the snapshot already used by Loom's LLM plugin. The Agent builds from its own archive. SQLite is in the public domain. [Upstream release archive](https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip) · [SQLite copyright](https://www.sqlite.org/copyright.html) · [Loom's verified source snapshot](https://github.com/03PIE-Eve/Loom-AI-LLM/tree/3e2d1f1942e8e3fc3e6e850a96a83fe086393fa1/third_party/sqlite)

| Artifact | Digest |
| --- | --- |
| Upstream release archive, SHA3-256 | `d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214` |
| `sqlite3.c`, SHA-256 | `d16663a4682aed21b2e595c68d94758b94c1efba655636093cf18f12b4c1df5a` |
| `sqlite3.h`, SHA-256 | `40f64c4288bb9ec835d5f8926bfcbb610e715af625d4041a4d82beaaa3945ed6` |
| Agent archive, SHA-256 | `5f0458a9ca0ef82016dd6240e978bc6b4ece1ad04d28e6f7e538e9e9e3746132` |

To update the dependency, verify the upstream release and archive `sqlite3.c` and `sqlite3.h` at the root of a ZIP. Update the pinned SHA-256 in `CMakeLists.txt` and the packaged third-party notices, then run the Agent and installed-package tests.
