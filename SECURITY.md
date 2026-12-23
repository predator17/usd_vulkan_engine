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

## Response Timeline

- **Acknowledgment:** Within 5 business days of submission.
- **Triage & Assessment:** Within 10 business days.
- **Disclosure:** Coordinated after a fix or mitigation is verified on `main`.
