# Maintainers

This file lists the active maintainers and subsystem owners of `usd_vulkan_engine` in accordance with [`GOVERNANCE.md`](GOVERNANCE.md). Pull-request review routing is mirrored in [`.github/CODEOWNERS`](.github/CODEOWNERS).

---

## Active Maintainers

| Name / Handle | Role | Focus Areas |
| --- | --- | --- |
| [`@predator17`](https://github.com/predator17) | Founding Maintainer / Project Lead | Architecture, Vulkan 1.3–1.4 / Lumen GI, OpenUSD, MaterialX / OpenPBR, UI, Build & Release |

---

## Subsystem Ownership

| Subsystem | Paths | Primary Owner |
| --- | --- | --- |
| **Core, Math & Camera** | `src/core/`, `src/camera/`, `src/animation/` | `@predator17` |
| **OpenUSD & Scene Graph** | `src/usd/`, `src/scene/` | `@predator17` |
| **MaterialX & OpenPBR** | `src/material/`, `data/materials/` | `@predator17` |
| **Vulkan Renderer, Lumen GI & Shaders** | `src/render/`, `src/shaders/` | `@predator17` |
| **Command Bus, UI & App Lifecycle** | `src/command/`, `src/ui/`, `src/app/` | `@predator17` |
| **Test Suites & QA Oracles** | `tests/`, `.agents/scripts/` | `@predator17` |
| **Build, Hermetic Deps & CI/Security** | `CMakeLists.txt`, `cmake/`, `deps.manifest.json`, `scripts/`, `.github/` | `@predator17` |
| **Documentation & Tier-1 Scenes** | `docs/`, `data/scenes/`, `Doxyfile` | `@predator17` |

---

## Onboarding & Emeritus Maintainers

- **Onboarding:** See [`GOVERNANCE.md`](GOVERNANCE.md) Section 5 and [`CONTRIBUTING.md`](CONTRIBUTING.md). New maintainers are added via a PR updating this table and [`.github/CODEOWNERS`](.github/CODEOWNERS).
- **Emeritus Maintainers:** *(None yet.)*
