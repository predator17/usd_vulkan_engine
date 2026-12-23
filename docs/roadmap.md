# USD-Native 3D Authoring Agent — Architecture Blueprint & `[TO-DO]` Roadmap

> [!IMPORTANT]
> **Status Legend — Strict Separation of Implemented vs. Planned Work**
> - **Implemented Today (`v0.2.0` on `main`):** C++23 / Vulkan `1.3–1.4` real-time rendering engine with native OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, 8-lobe OpenPBR Surface `v1.1.2`, Hybrid Hardware-RT Lumen-style GI, floating Dear ImGui `v1.93.1` viewport, and 6 automated CTest suites (including 100%-widget `usd_vk_gui_tests`). See [`architecture.md`](architecture.md) and [`usd_and_materials.md`](usd_and_materials.md).
> - **`[TO-DO]` Planned Capabilities (Not Yet Implemented):** Every capability, module (`src/command/`, `src/agent/`, `src/creation/`), rendering pass, CLI flag, hotkey, UI panel, or optional dependency tagged **`[TO-DO]`** in this document is a **planned RFC specification tracked in GitHub Issues [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2)–[`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) and [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9)–[`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)** and does **not** exist in code yet.

---

## 1. Vision: From Real-Time USD Renderer to USD-Native 3D Authoring Agent

Today, `usd_vulkan_engine` is a high-fidelity, Hydra-clean real-time viewport capable of rendering complex production OpenUSD stages (such as ASWF DPEL ALab) with physically calibrated OpenPBR `v1.1.2` materials, MaterialX `v1.39.6` live shader generation, and multi-bounce hardware ray-traced global illumination. Currently, `USDStage` opens scenes read-only with live payload/variant toggles and single-prim Scene Outliner selection.

The **`[TO-DO]`** north-star mission of `usd_vulkan_engine` is to evolve this real-time physically based renderer into an **open, local-first, USD-Native 3D Authoring Agent**: an interactive creation and authoring suite where human artists and bring-your-own-key (BYOK) multimodal AI agents build, light, shade, animate, simulate, and refine 3D worlds together over **non-destructive OpenUSD composition layers**, validated in-process for `usdchecker --strict` compliance and visually verified in real time against hardware ray-traced Lumen GI.

---

## 2. Core Architectural Principles

1. **Non-Destructive OpenUSD First (`[TO-DO]` [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** All interactive and AI-driven scene edits author onto an isolated session or sibling override `SdfLayer` — never silently mutating source `.usd`/`.usda`/`.usdc` files in place — and pass an in-process OpenUSD `libusd_usdValidation.so` gate (`usdchecker --strict` parity) before composition or export.
2. **Human ↔ AI Agent Parity via One Command Bus (`[TO-DO]` [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Every query, viewport operation, and scene mutation registers once in a typed transactional `CommandRegistry` (`src/command/`). Human gizmos/menus, native AI tool calls, optional MCP clients, and headless CTest replay execute identical code paths with atomic Undo/Redo (`CompoundCommand`).
3. **Strict Hydra-Clean Module Isolation (Enforced Today, Preserved Across All `[TO-DO]` Phases):** Zero `<pxr/...>` includes outside `src/usd/` and `src/scene/scene.cpp`; zero `<MaterialX*>` includes outside `src/material/`; zero `render` → `ui` dependency; 100% `namespace usd_vk`; strict main-thread ownership of OpenUSD stages and Vulkan submission.
4. **Closed-Loop Multimodal Visual Self-Verification (`[TO-DO]` [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Asynchronous, non-stalling GPU readback of converged pre-UI Lumen GI frames, diagnostic AOVs, and 4-frame animation contact sheets enables the AI agent to verify framing, contacts, scale, lighting exposure, and motion arcs visually before finalizing edits.
5. **Local-First, BYOK & Security-by-Default (`[TO-DO]` [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Pluggable cloud and local open-weights providers with zero vendor lock-in; API secrets stored exclusively in OS native keychains (never in configs, transcripts, or USD layers), logger redaction, untrusted USD metadata delimiters, workspace path allowlists, `RiskTier` guardrails, and bounded turn/vision cost caps.

---

## 3. `[TO-DO]` The Three Shared Architectural Rails

> [!NOTE]
> All three rails below are **`[TO-DO]`** foundational infrastructure (not yet implemented in code). Building them cleanly in Phase 0–1 prevents throwaway wiring across Phases 1–5.

### Rail 1 `[TO-DO]` — Non-Destructive USD Edit-Layer Manager, `UsdNotice` Incremental Sync & Validation Gate
- **Tracked in:** Phase 0B (shared by [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)).
- **Edit Targets (`src/usd/`):** Extend `USDStage` (keeping `<pxr/...>` encapsulated behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp)) with a non-destructive authoring context defaulting to the Stage Session Layer or a named `.usda` override sublayer, supporting `Save Override Layer`, `Save Stage`, `Export Flattened USD`, dirty state tracking, and `SdfLayer::ExportToString()` diffs.
- **Incremental Scene/GPU Sync:** Replace full-stage re-extraction on edits with `UsdNotice::ObjectsChanged` single-prim patching in `Scene`, adding granular `m_materialRevision`, `m_lightRevision`, and `m_volumeRevision` counters alongside existing `m_geometryRevision`, `m_dynamicVertexRevision`, and `m_transformRevision`.
- **In-Process Validation Gate:** Link OpenUSD `v26.11.1`'s `libusd_usdValidation.so` (and domain validators) into [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt). Note that `./scripts/setup_usd.sh` already compiles both `libusd_ts.so` and `libusd_usdValidation.so` into `third_party/openusd/install/26.11.1/lib/`, though `src/usd/CMakeLists.txt` does not link them yet.

### Rail 2 `[TO-DO]` — Unified Transactional Command & Tool Registry (`src/command/`)
- **Tracked in:** Phase 0C (shared by [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)).
- **Core Interfaces (`usd_vk_command`):** Pure-C++23 module (`<pxr>`-free, `<MaterialX>`-free, `ui`-free) providing `ICommand`, `CommandDescriptor` (typed JSON Schema + `RiskTier`: `ReadOnly`, `ViewportOnly`, `SessionMutate`, `DiskWrite`, `ExternalNetwork`), `CommandRegistry`, and `CommandHistory` (`Undo`/`Redo`, `canMergeWith` drag coalescing, and `CompoundCommand` for single-click AI turn rollback).
- **UI Consolidation:** Incrementally migrates authoring mutations out of `ImGuiUI`'s 27 ad-hoc callbacks ([`src/ui/imgui_ui.hpp`](../src/ui/imgui_ui.hpp)) onto `CommandDispatcher::invoke(name, params)` so human UI, gizmos, AI agent tools, optional MCP clients, and Catch2 tests share one audited path.

### Rail 3 `[TO-DO]` — Shared 6th G-Buffer ID MRT & Async Vision Readback
- **Tracked in:** Phase 1A–1B ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)).
- **Shared ID MRT (`m_gObjectId`):** Adds a 6th G-Buffer attachment (`eR32G32Uint`: `.r = gpuInstId + 1` where `0 = sky`, `.g = gl_PrimitiveID | subMeshFlag`) in lockstep across `LumenGIPipeline`, `gbuffer.{vert,frag}`, `UsdVkGBufferShaderGenerator`, and `MaterialPipelineCache`, paired with a dense `m_gpuToSceneInstanceIdx` table in [`src/render/gi/scene_gpu_bridge.{hpp,cpp}`](../src/render/gi/scene_gpu_bridge.hpp) so hidden prims and `PointInstancer` sub-instances resolve accurately. Simultaneously powers 3D picking (`#9`), ObjectID/Cryptomatte AOVs (`#10`), and O(1) polygon face picking (`#12`).
- **Async Downscaled Vision Capture:** Adds `Renderer::requestAsyncVisionSnapshot()` on top of [`Renderer`](../src/render/renderer.hpp) / `LumenGIPipeline`'s clean pre-UI HDR path, waiting configurable convergence frames (default 12) and executing a non-blocking GPU downscale (`768×432` default, `1024×576` high-detail) into a host-visible staging ring buffer (zero `context.waitIdle()` stalls) for multimodal AI verification (`#15`).

---

## 4. `[TO-DO]` Phased Execution DAG (`Phase 0` – `Phase 5`)

Every node below represents **`[TO-DO]`** planned work (not yet implemented):

```mermaid
flowchart TD
    P0A["[TO-DO] Phase 0A: Stabilization & Polish\nFix #2 (TLAS/BDA lockup) & #3 (prevTransform boil)\n+ Look-dev polish #4, #5, #6"]
    P0B["[TO-DO] Phase 0B: Rail 1\nUSD Edit-Layer Manager + UsdNotice Sync\n+ libusd_usdValidation.so Gate"]
    P0C["[TO-DO] Phase 0C: Rail 2\nUnified Command & Tool Registry\n(src/command/: ICommand, Undo/Redo, JSON Schema)"]

    P1A["[TO-DO] Phase 1A (#9): 3D Picking & Focus\n6th G-Buffer ID MRT (m_gObjectId), Multi-Select,\nPost-Tonemap Outline, Outliner Sync & F Focus"]
    P1B["[TO-DO] Phase 1B (#10): AOVs, EXR & Vision\nRich AOVs, Split-Compare, Multi-Pass EXR\n& Async Vision Snapshot Readback"]

    P2A["[TO-DO] Phase 2A (#11): TRS Gizmos & USD Layers\nInteractive Q/W/E/R Gizmos, Zero-Stall GPU Sync\n& Non-Destructive USD xformOp Authoring"]
    P2B["[TO-DO] Phase 2B (#13): Keyframe Animation\nHybrid timeSamples + Scalar TsSpline (libusd_ts.so),\nTimeline Markers & Dope-Sheet/Curve Editor"]

    P3A["[TO-DO] Phase 3A (#15): Native 3D AI Agent\nsrc/agent/: BYOK Providers, OS Keychain, SSE,\nMultimodal Vision Loop, Guardrails & Optional MCP"]
    P3B["[TO-DO] Phase 3B (#16 Part A): Procedural Creation\nsrc/creation/: USD Primitives/Kits, MaterialX Library,\nProcedural Anim & UsdGeomPoints Particle VFX"]

    P4A["[TO-DO] Phase 4A (#14): Native OpenVDB/NanoVDB\nSparse GPU HDDA VolumetricRenderer, Blackbody,\nScene::m_volumeRevision & Async VdbSequenceCache"]
    P4B["[TO-DO] Phase 4B (#16 Part B): Sim & Gen Creation\nOpenVDB Fluid VFX, BYOK/Local Text/Img-to-3D\nAssetNormalizer & UsdSkel Motion Retargeting"]

    P5A["[TO-DO] Phase 5A (#12 — Item 4A): Sub-Object TRS\nVertex/Edge/Face Picking + Topology-Preserving\nTRS & Soft Selection (BLAS Refit)"]
    P5B["[TO-DO] Phase 5B (#12 — Item 4B, Optional)\nHalf-Edge EditablePolyMesh Topology Ops:\nExtrude / Bevel / Delete / Weld"]

    P0A --> P2A
    P0A --> P2B
    P0A --> P4A
    P0B --> P0C
    P0B --> P2A
    P0B --> P2B
    P0B --> P3B
    P0C --> P1A
    P0C --> P2A
    P0C --> P2B
    P0C --> P3A
    P0C --> P3B

    P1A --> P2A
    P1A --> P5A
    P1A --> P3A
    P1B --> P3A

    P2A --> P2B
    P2A --> P3A
    P2B --> P3A
    P2B --> P3B

    P3A --> P4B
    P3B --> P4B
    P4A --> P4B
    P5A --> P5B
```

**Why this sequencing maximizes leverage:**
- **Phase 0** resolves real-time GPU stability bugs ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3)) before interactive editing multiplies TLAS/scrub load, and lays Rails 1 & 2 so no downstream milestone builds throwaway wiring.
- **Phase 1 (`#9`, `#10`)** immediately upgrades viewport inspection while delivering Rail 3 (`m_gObjectId` + async vision snapshots) needed by manipulation, modeling, and AI verification.
- **Phase 2 (`#11`, `#13`)** completes core transform and keyframe authoring on the unified command bus, giving **Phase 3 (`#15`, `#16` Part A)** a rich, undoable authoring surface on day one.
- **Phase 4 (`#14`, `#16` Part B)** layers sparse NanoVDB volumetrics, fluid simulation bakes, and normalized generative 3D/motion pipelines cleanly onto the authoring engine.
- **Phase 5 (`#12` split into 5A → 5B)** isolates high-complexity half-edge mesh topology so it never blocks AI authoring, animation, AOVs, or OpenVDB delivery.

---

## 5. `[TO-DO]` Milestone & RFC Issue Tracker

All 13 open issues below are **`[TO-DO]`** (none implemented on `main` yet):

| Phase | Status | Issue | Scope, Deliverables & Verified Engineering Constraints | Depends On |
| :--- | :---: | :--- | :--- | :--- |
| **Phase 0A** | `[TO-DO]` | [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3) | **Core Stability Gates:** Fix ~23–30 min animated ALab GPU lockup (per-frame TLAS/BDA/staging churn, `#2`) and pause/scrub temporal boiling from stale `inst.prevTransform` frozen in GPU `prevModel` (`#3`). | — |
| **Phase 0A** | `[TO-DO]` | [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4), [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5), [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) | **Look-Dev & Viewport Polish:** Fix Stoat mouth `BasisCurves` fur clipping (`#4`), sunlit sweater specular sequins & self-shadow blotches (`#5`), and compact-viewport (`798×448`) TAAU fur fringe / HUD overlap polish (`#6`). | — |
| **Phase 0B–0C** | `[TO-DO]` | Shared Rails ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)) | **Foundational Authoring Rails:** Non-destructive USD Edit-Layer Manager (`USDStage` PIMPL), `UsdNotice::ObjectsChanged` incremental sync, linking already-built `libusd_usdValidation.so`, and pure-C++23 `src/command/` (`CommandRegistry`, `CommandHistory`, `CompoundCommand`). | Phase 0A |
| **Phase 1A** | `[TO-DO]` | [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) | **3D Picking, Highlighting, Outliner Sync & `F` Focus:** 6th G-Buffer ID MRT (`m_gObjectId` `eR32G32Uint`), `m_gpuToSceneInstanceIdx` in `src/render/gi/scene_gpu_bridge.{hpp,cpp}`, TAAU-scaled click/marquee picking, `SelectionSet` multi-select, post-tonemap Sobel/Jump-Flood outline (never contaminating `--exr-out`), and bidirectional Outliner scroll/sync. | Phase 0C |
| **Phase 1B** | `[TO-DO]` | [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10) | **Rich AOVs, Split-Compare, Multi-Pass EXR & Async Vision Readback:** On-demand `DirectDiffuse`/`DirectSpecular` split, Cryptomatte/ObjectID/AO/Shadow AOVs, `tonemap.frag` split-wipe, `ExrWriter` (**verified `tinyexr v1.0.13` gap:** supports `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`; `DWAA`/`DWAB` requires `ASWF/OpenEXR v3.x`), and `Renderer::requestAsyncVisionSnapshot()`. | Phase 1A *(for ID/Crypto)* |
| **Phase 2A** | `[TO-DO]` | [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11) | **Interactive TRS Gizmos & USD Layer Authoring:** `Q`/`W`/`E`/`R` gizmos (Local/World, snapping, Vulkan Y-flip projection adapter if using ImGuizmo), non-destructive USD `xformOp` / `PointInstancer` authoring preserving `metersPerUnit` & Z-up, zero-stall double-buffered SSBO + in-frame `recordTLASUpdate()` in `src/render/gi/scene_gpu_bridge.{hpp,cpp}`, Undo/Redo. | Phase 0A–0C, 1A |
| **Phase 2B** | `[TO-DO]` | [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13) | **Keyframe Animation & Timeline/Curve Editor:** Static-scene timeline unlock, `S`/`K` keying & Auto-Key, timeline markers, Dope Sheet & Curve Editor. **Verified OpenUSD `v26.11.1` `TsSpline` constraint:** scalar floating-point only (`double`/`float`/`half`) — vector TRS (`GfVec3d`/`GfVec3f`) and `TfToken visibility` author via `timeSamples`; already-built `libusd_ts.so` authors scalar channels (`rotateX/Y/Z`, `focalLength`, `intensity`). | Phase 0A–0C, 2A |
| **Phase 3A** | `[TO-DO]` | [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15) | **Native 3D AI Authoring Agent (`src/agent/`):** Pluggable BYOK `ILLMProvider` (OpenAI, Anthropic, Gemini, OpenAI-compatible local/Ollama/vLLM), OS native keychain (`SecretString` + logger redaction), async `std::jthread` HTTP/SSE worker, multimodal vision self-verification loop, 3 guardrail modes + USD Layer Diff preview, `.jsonl` replay tests, and optional `--mcp-server`. | Phase 0C, 1A–1B, 2A–2B |
| **Phase 3B** | `[TO-DO]` | [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16) *(Part A)* | **From-Scratch Procedural Creation (`src/creation/`):** Deterministic USD primitives & parametric architectural/prop kits, `UsdGeomPointInstancer` scatter, procedural MaterialX `v1.39.6` / OpenPBR shader library, procedural animation (`timeSamples`/`TsSpline`/`UsdSkelAnimation`), and CPU-simulated `UsdGeomPoints` / `PointInstancer` particle VFX. | Phase 0B–0C, 2B |
| **Phase 4A** | `[TO-DO]` | [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14) | **Native OpenVDB/NanoVDB Sparse GPU Rendering:** Replace per-volume `VolumetricPass` with shared `VolumetricRenderer` (`PNanoVDB.h` sparse HDDA raymarching, Planckian blackbody fire, multi-light + Lumen GI volumetric shadows), decouple `Scene::m_volumeRevision` from `m_geometryRevision` (zero BLAS rebuilds), and add async LRU `VdbSequenceCache`. | Phase 0A |
| **Phase 4B** | `[TO-DO]` | [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16) *(Part B)* | **Simulated & Generative Creation:** Procedural & Eulerian fluid OpenVDB `.vdb` VFX feeding `#14`; pluggable BYOK/local Text/Image-to-3D connectors (`IAssetGeneratorProvider`); strict `AssetNormalizer` (Y-up meters, OpenPBR conversion, Pixar `kind="component"` packaging, `libusd_usdValidation.so` gate); `UsdSkel` motion retargeting. | Phase 3A–3B, 4A |
| **Phase 5A** | `[TO-DO]` | [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12) *(Item 4A)* | **Sub-Object Editing — Topology-Preserving:** Vertex/Edge/Face picking + TRS + Soft Selection (`B`) reusing `Mesh::getOriginalPointIndices()` and `m_dynamicVertexRevision` in-place BLAS refit (cleanly preserving UVs, `UsdGeomSubset`s, and `UsdSkel` skinning). | Phase 1A, 2A |
| **Phase 5B** | `[TO-DO]` | [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12) *(Item 4B, Opt.)* | **Sub-Object Editing — Topology-Mutating (Optional):** On-demand half-edge `EditablePolyMesh` supporting Extrude, Bevel, Delete, and Vertex Weld with single-prototype GPU VB/IB/BLAS rebuild and full USD topology/primvar/subset authoring. | Phase 5A |

### 5.1 `[TO-DO]` Verified Engineering Constraints & Risk Mitigations

Each constraint below was audited directly against the current codebase and OpenUSD `v26.11.1` / CPM dependencies so implementation PRs avoid rework:

| Area | Verified Ground Truth on `main` | `[TO-DO]` Design Mitigation |
| :--- | :--- | :--- |
| **OpenUSD `v26.11.1` `TsSpline`** ([`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | `ts/spline.h` & `libusd_ts.so` support **scalar floating-point types only** (`double`, `float`, `half`) — not `GfVec3d`, `GfVec3f`, `GfQuatf`, or `TfToken`. | Author vector TRS (`xformOp:translate`/`rotateXYZ`/`scale`) and `TfToken visibility` via standard USD `timeSamples`; link already-built `libusd_ts.so` for native `TsSpline` on scalar attributes (`rotateX/Y/Z`, `focalLength`, `intensity`). |
| **Already-Built OpenUSD Libraries** ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | `./scripts/setup_usd.sh` already installs `libusd_ts.so` and `libusd_usdValidation.so` (+ domain validators) into `third_party/openusd/install/26.11.1/lib/`, though [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) does not link them yet. | Link both targets strictly `PRIVATE`/`PUBLIC` inside `src/usd/` behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp) — zero `<pxr/...>` leakage and zero rebuild of OpenUSD required. |
| **`tinyexr v1.0.13` `DWAA`/`DWAB` Gap** ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)) | `tinyexr v1.0.13` supports multi-channel, multi-part, custom attributes, and `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`, but marks `DWAA`/`DWAB` unimplemented. | Isolate EXR output behind `ExrWriter` (`FP16` color passes, `FP32` depth/motion/Cryptomatte); ship `ZIP`/`PIZ`/`ZIPS`/`PXR24` immediately or adopt `ASWF/OpenEXR v3.x` via CPM when `DWAA`/`DWAB` is required. |
| **Sub-Object Topology Complexity** ([`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)) | `MeshExtractor` triangulates n-gons and keeps `Mesh::getOriginalPointIndices()`, while `SceneGpuBridge` already supports in-place `m_dynamicVertexRevision` BLAS refits. | Split `#12` into **Phase 5A (Item 4A)** topology-preserving Vertex/Edge/Face TRS + soft selection (low risk, preserves UVs/`UsdGeomSubset`/`UsdSkel`) and **Phase 5B (Item 4B, optional)** half-edge `EditablePolyMesh` Extrude/Bevel/Delete/Weld. |
| **Live Performance & GPU/Security Guardrails** ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | `SceneGpuBridge::syncScene()` currently stalls (`waitIdle`) on transform edits; volume changes trigger `m_geometryRevision++`; `ImGuiUI` is non-docking (`v1.93.1`). | Gate authoring on Phase 0 fixes (`#2`, `#3`); add zero-stall double-buffered transform sync and `Scene::m_volumeRevision`; enforce LRU VRAM budgets (`TextureManager`/`VdbSequenceCache`), OS keychain + logger redaction, workspace allowlists, and `AssetNormalizer` triangle caps. |

---

## 6. `[TO-DO]` Target Module Graph (Implemented Today vs. Planned)

The planned authoring architecture adds three strictly Hydra-clean C++23 modules (`src/command/`, `src/agent/`, `src/creation/`) inside `namespace usd_vk` without weakening any boundary in [`architecture.md`](architecture.md#2-module-dependency-graph):

```mermaid
flowchart TD
    app["usd_vk_app (Implemented)\nApplication + cli_options"]
    ui["usd_vk_ui (Implemented)\nDear ImGui v1.93.1 + Planned Panels [TO-DO]"]
    render["usd_vk_render (Implemented)\nVulkan 1.3-1.4 + Lumen GI + Planned AOV/NanoVDB [TO-DO]"]
    scene["usd_vk_scene (Implemented)\nScene / Lights / Cameras (pxr-free header)"]
    anim["usd_vk_animation (Implemented)\nAnimationPlayer"]
    material["usd_vk_material (Implemented)\nMaterialX v1.39.6 + OpenPBR + stb/tinyexr"]
    usd["usd_vk_usd (Implemented)\nOpenUSD v26.11.1 (pxr isolated)\n+ Planned libusd_ts / libusd_usdValidation [TO-DO]"]
    camera["usd_vk_camera (Implemented)\nMaya Orbit Camera"]
    core["usd_vk_core (Implemented)\nspdlog / GLM / Bounds / Transform"]

    command["[TO-DO] usd_vk_command (src/command/)\nICommand, CommandRegistry, CommandHistory\n(JSON Schema, RiskTier, CompoundCommand)"]
    agent["[TO-DO] usd_vk_agent (src/agent/)\nBYOK ILLMProvider, Keychain, Async SSE,\nVision Loop, Guardrails, Optional MCP"]
    creation["[TO-DO] usd_vk_creation (src/creation/)\nProcedural Kits/Anim/VFX, AssetNormalizer,\nIAssetGeneratorProvider"]

    app --> ui
    app --> render
    app --> command
    app --> agent
    app --> creation
    app --> scene
    app --> anim
    app --> material
    app --> camera
    app --> core

    ui --> command
    ui --> render
    ui --> scene
    ui --> core

    agent --> command
    agent --> core

    creation --> command
    creation --> scene
    creation --> material
    creation --> core

    command --> scene
    command --> anim
    command --> material
    command --> camera
    command --> core

    render --> material
    render --> scene
    render --> core
    scene --> usd
    scene --> anim
    scene --> core
    usd --> core
    material --> core
    camera --> core
    anim --> core

    style command stroke-dasharray: 6 4
    style agent stroke-dasharray: 6 4
    style creation stroke-dasharray: 6 4
```

- **Zero header boundary regressions:** `src/command/`, `src/agent/`, and `src/creation/` never include `<pxr/...>` or `<MaterialX*>`; all USD layer authoring, `TsSpline` curve writing, and `libusd_usdValidation.so` checks remain strictly inside `src/usd/` behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp).
- **Zero render/UI coupling:** `usd_vk_render` remains decoupled from `usd_vk_ui`, `usd_vk_command`, and `usd_vk_agent` (communicating with `Application` via callbacks and `Renderer::requestAsyncVisionSnapshot()`).

---

## 7. Open Architectural Design Questions

Before scheduling implementation PRs across Phases 0–5, seven cross-cutting design decisions remain open for maintainer and community consensus on the linked RFC issues:

1. **USD Persistence & Layer Ownership Policy ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Should interactive and AI edits default strictly to a non-destructive sibling override sublayer (e.g., `<scene>.edits.usda` layered over read-only source files, Pixar/Solaris style) with explicit `Save Layer` / `Export Flattened`, or should the engine also support optional in-place mutation of an opened `.usda` root layer?
2. **Dear ImGui Workspace Architecture — `v1.93.1` Floating vs. `v1.93.1-docking` ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** With Agent Chat, Dope-Sheet/Curve Editor, AOV Viewer, Material/Light Inspector, and Asset Creator adding 4–6 panels on top of the 6 existing floating windows, should CPM's Dear ImGui pin migrate to the official `v1.93.1-docking` branch (updating `usd_vk_gui_tests`), or stay floating with a tabbed inspector drawer?
3. **Viewport Input, `Esc` Contract & Overlay Widgets ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13)):** Keep backward-compatible plain-LMB drag = Tumble (`<= 4 px` click = Pick) and `Esc` = dismiss → clear selection → quit, **or** switch to strict Maya/Houdini mode (`Alt+LMB/MMB/RMB` camera only, plain `LMB` drag = Marquee, `Esc` never quits) and update `usd_vk_gui_tests`? Additionally, confirm ImGuizmo vs. native Vulkan 3D gizmos (`#11`) and custom `ImDrawList` vs. `ImPlot` for the Curve Editor (`#13`).
4. **Sub-Object Mesh Editing Scope — Phase 5A vs. 5B ([`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):** Is Phase 5A (Item 4A: topology-preserving Vertex/Edge/Face picking + TRS + soft selection, cleanly preserving UVs, `UsdGeomSubset`s, and `UsdSkel` skinning) sufficient for v1, or is Phase 5B (Item 4B: full half-edge Extrude/Bevel/Delete/Weld) required in the initial authoring roadmap?
5. **OpenVDB/NanoVDB & OpenEXR Dependency Strategy ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** For `.vdb` volumes across Linux/Windows/macOS CI, should `./scripts/setup_usd.sh` bundle full `OpenVDB + NanoVDB` (reusing local `oneTBB 2023.2.0`) or ship header-only NanoVDB (`.nvdb`) in C++ with an optional `.vdb` → `.nvdb` conversion bridge? For `#10` EXR export, should v1 ship on `tinyexr v1.0.13` (`ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`) or add `ASWF/OpenEXR v3.x` via CPM immediately for native `DWAA`/`DWAB`?
6. **AI Agent Network/TLS Stack & MCP Server Priority ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** For cross-platform HTTPS + SSE streaming in C++23, prefer linking `libcurl` (HTTP/2, proxies, OS TLS) vs. embedded `cpp-httplib` + OpenSSL/native TLS, and should `--mcp-server` mode (allowing external agents such as Claude Code / Gemini CLI to drive live stages) ship in the Phase 3A MVP or as a follow-up?
7. **Generative 3D Backends & Phase 0 Stabilization Gate ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Which Text/Image-to-3D connectors should be prioritized first in Phase 4B (`#16`) — local open-weights (ComfyUI / Hunyuan3D / TRELLIS, sharing GPU VRAM with Lumen GI), BYOK cloud APIs (Meshy / Tripo3D / Hyper3D Rodin), or both behind `IAssetGeneratorProvider`? And should Phase 0 bugs `#2` and `#3` formally block Phases 2–4, or run in parallel with Phase 1 (`#9`/`#10`) and `src/command/` scaffolding?

---

## 8. `[TO-DO]` Verification & Definition of Done

Every PR implementing a **`[TO-DO]`** milestone above must satisfy the engine's existing production quality bar (see [`testing.md`](testing.md) and [`building.md`](building.md)):

- **Zero Regressions Across Existing Suites:** All 6 existing Catch2 CTest suites (including the 4-file 100%-widget `usd_vk_gui_tests`), Linux `llvmpipe`, Windows MSVC, and macOS MoltenVK CI jobs remain green with **`0` Vulkan validation errors** and **`0` leaked VMA allocations**.
- **Hydra-Clean & Secret-Safe Audits:** Zero `<pxr/...>` or `<MaterialX*>` header leaks outside `src/usd/` / `src/scene/scene.cpp` and `src/material/`; zero plaintext secrets written to config files, logs, transcripts, or USD layers.
- **Deterministic Offline Authoring Tests (`[TO-DO]`):** New suites (`usd_vk_command_tests`, mocked `ILLMProvider` + `.jsonl` replay tests, `AssetNormalizer` + `libusd_usdValidation.so` gates, multi-pass EXR/AOV checks, and NanoVDB sequence tests) must run hermetically in CI without live API keys.
- **Documentation Hygiene:** When a **`[TO-DO]`** capability lands on `main`, move it out of `[TO-DO]` sections into the corresponding "Implemented Today" documentation and update this roadmap table in the same PR.

---

## 9. Related Guides

- [`architecture.md`](architecture.md) — Current implemented architecture (`v0.2.0`) and Section 6 `[TO-DO]` evolution summary.
- [`usd_and_materials.md`](usd_and_materials.md) — OpenUSD ingestion, MaterialX/OpenPBR pipeline, and `[TO-DO]` authoring/volume notes.
- [`cli.md`](cli.md) — Implemented CLI flags, Maya controls, floating panels, and `[TO-DO]` CLI/hotkey extensions.
- [`building.md`](building.md) — Current build presets and `[TO-DO]` optional build flags & dependencies.
- [`testing.md`](testing.md) — Current CTest suites and `[TO-DO]` Phase 0 stability & authoring verification gates.
