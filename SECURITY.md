# Security Policy

## Supported Versions

Security fixes are applied directly to the canonical `main` branch and latest minor release.

| Version | Supported |
| ------- | --------- |
| `main` (`0.2.x`) | Yes |
| `< 0.2.0` | No |

## Reporting a Vulnerability

Please **do not** report security vulnerabilities through public GitHub issues.

Instead, report vulnerabilities privately via GitHub Security Advisories:

- **Private Advisory Form:** <https://github.com/predator17/usd_vulkan_engine/security/advisories/new>

When reporting an issue, please include:

1. A clear description of the vulnerability and affected files or subsystems.
2. Minimal reproduction steps or a crafted test asset (e.g., `.usda`/`.usdc`/`.usdz`, `.mtlx`, `.exr`/`.dds`/`.ktx2`/`.png`, or CLI invocation).
3. Your platform details (OS, compiler version, GPU/driver, and Vulkan SDK version).

## Scope

Security-relevant areas of `usd_vulkan_engine` include:

- Parsing untrusted OpenUSD stages (`.usda`, `.usdc`, `.usdz`), MaterialX XML documents (`.mtlx`), and asset paths (`ArResolver`).
- Image and texture decoding (`stb_image`, `tinyexr`, DDS/BCn, KTX2, UDIM resolution).
- Runtime GLSL-to-SPIR-V shader compilation (`shaderc`) and shader cache persistence.
- Memory safety in GPU buffer/image staging, indirect draw/culling paths, and `UsdSkel` skinning.

Vulnerabilities strictly within upstream dependencies (OpenUSD, MaterialX, oneTBB, Vulkan Loader, GLFW, Dear ImGui, stb, tinyexr, shaderc) should also be coordinated with their respective upstream maintainers; we track security advisories and update pinned versions promptly.

### `[TO-DO]` Planned Security Surface (Not Yet Implemented)

As the 3D Authoring Agent roadmap ([`docs/roadmap.md`](docs/roadmap.md)) lands in future phases, the following security boundaries are tracked as P0 design requirements:

- **`[TO-DO]` BYOK Credential Isolation & Log Redaction ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** LLM and generative-asset API keys will be stored exclusively in OS native keychains (`libsecret`, macOS `Security.framework`, Windows Credential Manager) or ephemeral environment variables, held in zero-on-destroy buffers, redacted from `usd_vk::Logger` sinks, and never written to `imgui.ini`, config JSON, USD layers/`customData`, or session transcripts.
- **`[TO-DO]` Prompt-Injection & Filesystem Sandboxing ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Untrusted USD metadata (prim names, string attributes, layer comments, `.mtlx` notes) will be explicitly delimited as untrusted data before LLM ingestion, and all file-access tools will enforce canonicalized workspace-root allowlists preventing path traversal (`../`) or unconfirmed overwrites of source `.usd` assets.
- **`[TO-DO]` Loopback-Only MCP Server & Transport Controls ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Planned local `--mcp-server` HTTP/JSON-RPC endpoints will bind strictly to loopback (`127.0.0.1` / `::1`) with bearer-token authentication, and non-TLS HTTP will be restricted exclusively to loopback hosts.
- **`[TO-DO]` Untrusted External Asset & Sparse Volume Parsing ([`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Planned ingestion of untrusted `.glb`/`.gltf`, `.obj`, and sparse `.vdb`/`.nvdb` payloads (`AssetNormalizer`, `VdbSequenceCache`) will enforce strict geometry/memory/LRU caps, NaN/Inf sanitization, and in-process `libusd_usdValidation.so` schema checks.

## Response Timeline

- **Acknowledgment:** Within 5 business days of submission.
- **Triage & Assessment:** Within 10 business days.
- **Disclosure:** Coordinated after a fix or mitigation is verified on `main`.
