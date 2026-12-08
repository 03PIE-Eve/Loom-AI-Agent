# Wuwe orchestration sources

The Agent uses Wuwe 1.0.0 at commit `109c00f00e144bcff9ad38ab64b19502bec7fcd4`. The archive contains the upstream public headers, the bundled GMP (Generative Metaprogramming) 0.1.0 and nlohmann JSON 3.12.0 headers, two upstream C++ support files, the version and Apache-2.0 license. All source bytes come from that commit. [Upstream release](https://github.com/lkimuk/Wuwe/releases/tag/v1.0.0)

The runner and Planning implementations live in the headers. The compiled files supply the error category and tool-output projection. The Agent provides both the model client and the tool provider. The upstream HTTP clients, document parser, JRE, SQLite and OpenSSL are outside the dependency graph for this build. The private runner target receives its C++ standard and include paths here. The Qt port target consumes the Agent adapter through its C++17 interface.

The SHA-256 of `wuwe-1.0.0.tar.gz` is `95c164db633976756ce38c37a6cf9b3cbe46c249e7742379baa02b90f4c3d764`. To regenerate it from an upstream Git checkout, run the following in that checkout. The recorded archive was created using Git for Windows 2.50.1.

```powershell
git -c core.autocrlf=false -c core.eol=lf archive --format=tar.gz --output=wuwe-1.0.0.tar.gz 109c00f00e144bcff9ad38ab64b19502bec7fcd4 LICENSE VERSION include/wuwe src/agent/llm/llm_error.cpp src/agent/llm/tool_output_projection.cpp third_party/gmp third_party/nlohmann
Get-FileHash -Algorithm SHA256 .\wuwe-1.0.0.tar.gz
```

For a dependency update, review the upstream tag and the headers and link units used by both runners, regenerate the archive and notices, update the digest in CMake, and rerun the Agent and installed-package tests. The installer includes the [third-party notices](THIRD_PARTY_LICENSES.txt) as `LICENSE.txt` in the plugin package.
