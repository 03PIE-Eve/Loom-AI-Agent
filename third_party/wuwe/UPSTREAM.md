# Wuwe orchestration sources

The Agent uses Wuwe 1.0.0 at commit `109c00f00e144bcff9ad38ab64b19502bec7fcd4`. The archive contains the upstream public headers, bundled GMP (Generative Metaprogramming) 0.1.0 and nlohmann JSON 3.12.0 headers, two LLM support files, eight Skills implementations, the version and Apache-2.0 license. All source bytes come from that commit. [Upstream release](https://github.com/lkimuk/Wuwe/releases/tag/v1.0.0)

The runner, Planning and team runtime implementations live in the headers. The compiled files supply the LLM error category, tool-output projection and Skills package loading, parsing, resolution and activation. The Agent provides the model client and tool provider. The private framework target exposes a C++17 adapter to the Qt service.

The SHA-256 of `wuwe-1.0.0.tar.gz` is `6eb8c131ee40c1ca8ab22f6430f98b8f3a8b95a1f9a1ba3876d687b771664d17`. To regenerate it from an upstream Git checkout, run the following in that checkout. The recorded archive was created using Git for Windows 2.50.1.

```powershell
git -c core.autocrlf=false -c core.eol=lf archive --format=tar.gz --output=wuwe-1.0.0.tar.gz 109c00f00e144bcff9ad38ab64b19502bec7fcd4 LICENSE VERSION include/wuwe src/agent/llm/llm_error.cpp src/agent/llm/tool_output_projection.cpp src/agent/skills third_party/gmp third_party/nlohmann
Get-FileHash -Algorithm SHA256 .\wuwe-1.0.0.tar.gz
```

For a dependency update, review the upstream tag and the headers and link units used by both runners, regenerate the archive and notices, update the digest in CMake, and rerun the Agent and installed-package tests. The installer includes the [third-party notices](THIRD_PARTY_LICENSES.txt) as `LICENSE.txt` in the plugin package.
