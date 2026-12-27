# Governance

`usd_vulkan_engine` follows a pragmatic, studio-grade open-source governance model inspired by Pixar OpenUSD and Academy Software Foundation (ASWF) projects. The project currently operates under a Benevolent Dictator for Life (BDFL) / Founding Maintainer model with a clear, meritocratic path toward a multi-maintainer Technical Steering Committee (TSC) as contributor volume grows.

---

## 1. Roles & Responsibilities

- **Contributors:** Anyone who submits issues, pull requests, RFCs, visual regression reproductions, or documentation improvements. All contributions must follow [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md), [`CONTRIBUTING.md`](CONTRIBUTING.md), and include a Developer Certificate of Origin (`git commit -s` `Signed-off-by:`) trailer.
- **Subsystem Reviewers:** Regular contributors with demonstrated depth in a specific module (`src/render/`, `src/usd/`, `src/material/`, `src/ui/`, `src/command/`, `tests/`, or build/CI) who triage issues and review pull requests.
- **Maintainers (listed in [`MAINTAINERS.md`](MAINTAINERS.md)):** Hold merge authority, steward architectural invariants (Hydra-clean `<pxr/...>` / `<MaterialX*>` isolation, `namespace usd_vk`, VMA-only GPU memory ownership, cross-platform CI parity), cut releases, and enforce security policy ([`SECURITY.md`](SECURITY.md)).
- **Founding Maintainer / Project Lead:** Holds tie-breaking authority on roadmap priorities, license/dependency additions, and architectural trade-offs until a formal multi-member TSC is chartered.

---

## 2. Decision-Making & RFC Process

Changes are grouped by architectural impact:

1. **Routine Changes (Bug Fixes, Tests, Docs, Local Optimizations):** Handled directly via standard pull requests targeting `main`. Must pass all required CI checks, DCO sign-off, compiler warnings-as-errors (`USD_VK_WARNINGS_AS_ERRORS=ON`), and static/runtime verification oracles.
2. **Significant Architectural / API Changes (RFC Required):** Any change introducing new engine modules, public C++/USD/MaterialX API breaks, new render passes or G-Buffer MRT changes, new third-party/native dependencies in [`deps.manifest.json`](deps.manifest.json), new CLI contracts, or security/credential surfaces MUST start with an **RFC Issue** using the [Architecture / API RFC template](.github/ISSUE_TEMPLATE/rfc.yml) and align with [`docs/roadmap.md`](docs/roadmap.md).
3. **Consensus & Tie-Breaking:** Maintainers seek lazy consensus on RFCs and PRs through transparent public discussion on GitHub. When consensus cannot be reached, the Founding Maintainer documents the rationale and renders a final decision on the issue/PR.

---

## 3. Code Quality, Security & Branch Policy

- **`main` is always releasable:** Direct pushes to `main` are blocked by GitHub Repository Rulesets. Every change lands via Squash-and-Merge pull request with required multi-platform CI (`Linux`, `Windows`, `macOS`, `Docs & Assets Lint`), 40-char SHA-pinned GitHub Actions, CodeQL, OpenSSF Scorecard, and DCO verification.
- **Security Disclosures:** Vulnerabilities are handled privately per [`SECURITY.md`](SECURITY.md) rather than public issues.
- **VFX Reference Platform Alignment:** Core dependency pins (`C++23`, OpenUSD `v26.11.1`, MaterialX `v1.39.6`, oneTBB `v2023.2.0`, Vulkan SDK `1.4.370.0`) track VFX Reference Platform CY2026 and are enforced automatically via `.agents/scripts/usd_vulkan_ground_truth.py`.

---

## 4. Versioning & Release Policy

- Releases follow **Semantic Versioning (`vMAJOR.MINOR.PATCH`)** tagged on `main` and documented in [`CHANGELOG.md`](CHANGELOG.md).
- Tagged releases (`v*.*.*`) are built via [`.github/workflows/release.yml`](.github/workflows/release.yml) with reproducible checksums, SPDX JSON SBOM generation, and SLSA Build Provenance attestations.

---

## 5. Becoming a Maintainer & Emeritus Status

Contributors who sustain high-quality engineering, reviews, and architectural stewardship across multiple merged PRs may be nominated by an existing Maintainer and added to [`MAINTAINERS.md`](MAINTAINERS.md) and [`.github/CODEOWNERS`](.github/CODEOWNERS) via a public PR. Maintainers stepping back from active review may transition to Emeritus status at any time with full recognition of their contributions.
