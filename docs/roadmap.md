# USD-Native 3D Authoring Agent — Architecture Blueprint & `[TO-DO]` Roadmap

> [!IMPORTANT]
> **Status Legend — Strict Separation of Implemented vs. Planned Work**
> - **Implemented Today** (on `main @ 6e657ce`): C++23 / Vulkan `1.3–1.4` real-time rendering engine with native OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, 8-lobe OpenPBR Surface `v1.1.2`, Hybrid Hardware-RT Lumen-style GI, **Phase 0 Selection** ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), implemented in commit `f611b59`) — 3D picking, multi-select, marquee, post-tonemap outline, Strict Maya/Houdini controls, bidirectional Outliner sync, **Rail 2 Core** (`src/command/` transactional `CommandRegistry` & `CommandHistory`), and **Rail 3 ID MRT** (`m_gObjectId` + `m_gpuToSceneInstanceIdx`) — **Phase 0 Rendering, Determinism, TAAU & Outline Stabilization** ([`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4), [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5), [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34), [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35), implemented on `main` in commit `7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED), and **Phase 0 Animated ALab GPU Stability** ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), implemented on `main` in commit `6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED) — single-submission zero-`waitIdle` animated `SceneSync`, zero-BAR1 `AUTO_PREFER_HOST` persistent staging rings, in-place TLAS `MODE_BUILD_KHR`, starvation-free staggered clean dynamic BLAS rebuilds, `Scene::m_lightRevision`, `--present-mode fifo|mailbox`, and graceful `VK_ERROR_DEVICE_LOST` shutdown (exit code `2`) — plus floating Dear ImGui `v1.93.1` viewport and **7 automated CTest suites** (`220 default + 2 hidden = 222` tests). See [`architecture.md`](architecture.md) and [`usd_and_materials.md`](usd_and_materials.md).
> - **`[TO-DO]` Planned Capabilities** (Not Yet Implemented on `main`): Every capability, module (`src/agent/`, `src/creation/`, `src/render/stylized/`), integrator (`RenderBackbone`, `RayTracer`, `PathTracer`), rendering pass, CLI flag, hotkey, UI panel, or opt-in plugin tagged `[TO-DO]` in this document is a **planned RFC specification** tracked across the 12 remaining open GitHub Issues ([`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), and [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) and does **not** exist on `main` yet.

---

## 1. Vision: From Real-Time USD Renderer to 3-Gear Stylized & USD-Native 3D Authoring Agent

Today, `usd_vulkan_engine` is a high-fidelity, Hydra-clean real-time viewport capable of rendering complex production OpenUSD stages (such as ASWF DPEL ALab) with physically calibrated OpenPBR `v1.1.2` materials, MaterialX `v1.39.6` live shader generation, multi-bounce hardware ray-traced global illumination, and full interactive 3D picking, multi-selection, marquee box-select, bidirectional Scene Outliner sync, and transactional Undo/Redo ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9)). Currently, `USDStage` still opens scenes read-only with live payload/variant toggles while non-destructive USD edit layers remain `[TO-DO]`.

The **`[TO-DO]`** north-star mission of `usd_vulkan_engine` evolves this engine along **two orthogonal creative axes** unified over one OpenUSD / OpenPBR `v1.1.2` / `CommandRegistry` core:

1. **2028-Ready 3-Gear Physical Lighting Engine × Orthogonal Dial 2 Stylized / NPR** (`[TO-DO]` [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)): Pair existing `Lumen GI` with an authentic hardware-RT **`Ray Tracer`** and an unbiased progressive + Ada Hardware SER **`Path Tracer`** (`#36`, Phase 1), upgraded via non-blocking Phase 2B dynamic real-time path tracing (`#37`, Phase 4: LightBVH, ReSTIR PT Enhanced, Opacity Micromaps, opt-in AI denoisers), while letting artists combine **any physical lighting gear** (Dial 1) with **any cinematic art style** (Dial 2) — Photorealistic, *Arcane*, *Spider-Verse*, *Codehunters*, or *Fallen Art* — directly from original OpenPBR/MaterialX shaders and UDIM textures.
2. **Open, Local-First USD-Native 3D Authoring Agent** (`[TO-DO]` [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)): Enable human artists and bring-your-own-key (BYOK) multimodal AI agents to build, light, shade, animate, simulate, and refine 3D worlds together over **non-destructive OpenUSD composition layers**, validated in-process for `usdchecker --strict` compliance and visually verified in real time against hardware ray-traced lighting and diagnostic AOVs.

---

## 2. Core Architectural Principles

1. **Non-Destructive OpenUSD First** (`[TO-DO]` [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)): All interactive, stylized, and AI-driven scene edits author onto an isolated session or sibling override `SdfLayer` — never silently mutating source `.usd`/`.usda`/`.usdc` files in place — and pass an in-process OpenUSD `libusd_usdValidation.so` gate (`usdchecker --strict` parity) before composition or export.
2. **Human ↔ AI Agent Parity via One Command Bus** (Core Implemented in [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9); Authoring `[TO-DO]` [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)): Every query, render/style toggle, viewport operation, and scene mutation registers once in a typed transactional `CommandRegistry` (`src/command/`). Human gizmos/menus, native AI tool calls, optional MCP clients, and headless CTest replay execute identical code paths with atomic Undo/Redo (`CompoundCommand`).
3. **Strict Hydra-Clean Module Isolation & MIT Packaging Boundary** (Enforced Today, Preserved Across All `[TO-DO]` Phases): Zero `<pxr/...>` includes outside `src/usd/` and `src/scene/scene.cpp`; zero `<MaterialX*>` includes outside `src/material/materialx_compiler.cpp`; zero `render` → `ui` dependency; 100% `namespace usd_vk`; strict main-thread ownership of OpenUSD stages and Vulkan submission; and a **100% MIT default build** (`0` EULA/proprietary AI denoiser SDKs or runtime `libslang.so` in [`deps.manifest.json`](../deps.manifest.json) / [`.github/workflows/release.yml`](../.github/workflows/release.yml)).
4. **Immutable 4-Stage Physical → Stylized Pass Separation** (`[TO-DO]` [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)): Physical RT/PT lighting (Stage 1) and denoising/upscaling (Stage 2) always converge cleanly in linear HDR before display-resolution Stylized/NPR transfer (Stage 3) and tonemap/outline/gizmo/ImGui compositing (Stage 4) — never feeding stylized colors into RT bounces, ReSTIR reservoirs, or AI denoiser history.
5. **Closed-Loop Multimodal Visual Self-Verification & Security-by-Default** (`[TO-DO]` [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)): Asynchronous, non-stalling GPU readback (`ConvergenceCriteria`) of pre-UI frames, diagnostic AOVs, and 4-frame animation contact sheets powers BYOK cloud and local open-weights AI agents with OS native keychain secret storage, logger redaction, untrusted USD metadata delimiters, workspace path allowlists, `RiskTier` guardrails, and bounded turn/vision cost caps.

---

## 3. The Three Shared Architectural Rails (Status & `[TO-DO]` Work)

> [!NOTE]
> **Rail 2 Core** (`src/command/`) and **Rail 3's 6th G-Buffer ID MRT** (`m_gObjectId` + `m_gpuToSceneInstanceIdx`) are **implemented** on `main` as part of [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) (`f611b59`). **Rail 1** (USD Edit-Layer Manager & validation gate), **Rail 2 authoring/render/stylized/AI commands**, and **Rail 3 extensions** (`RenderBackbone`, `activeDepthView` / `m_gClipDepth`, separated AOVs, and async vision snapshot) remain `[TO-DO]`.

### Rail 1 `[TO-DO]` — Non-Destructive USD Edit-Layer Manager, `UsdNotice` Incremental Sync & Validation Gate
- **Tracked in:** Phase 2 ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11)), shared by [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), and [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18).
- **Edit Targets (`src/usd/`):** Extend `USDStage` (keeping `<pxr/...>` encapsulated behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp)) with a non-destructive authoring context defaulting to the Stage Session Layer or a named `.usda` override sublayer, supporting `Save Override Layer`, `Save Stage`, `Export Flattened USD`, dirty-state tracking, and `SdfLayer::ExportToString()` diffs.
- **Incremental Scene/GPU Sync:** Replace full-stage re-extraction on edits with `UsdNotice::ObjectsChanged` single-prim patching in `Scene`, adding granular `m_materialRevision` (`#11`) and `m_volumeRevision` (`#14`) counters alongside existing `m_geometryRevision`, `m_dynamicVertexRevision`, `m_transformRevision`, and `#2`'s `m_lightRevision` (`6e657ce`).
- **Already-Built OpenUSD Libraries:** Link OpenUSD `v26.11.1`'s already-installed `libusd_usdValidation.so` (+ domain validators, `#11`/`#16`), `libusd_ts.so` (`#13`), and `libusd_usdRender.so` (`UsdRenderSettings`/`UsdRenderVar`, `#36`/`#18`) inside [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) — zero OpenUSD rebuild required.

### Rail 2 — Unified Transactional Command & Tool Registry (`src/command/`) *(Core Implemented; Expansion `[TO-DO]`)*
- **Status:** Core bus **implemented** in [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) (`f611b59`); render, authoring, stylized, AI, and MCP command expansion **`[TO-DO]`** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)).
- **Core Interfaces (`usd_vk_command`, Implemented):** Pure-C++23 module (`<pxr>`-free, `<MaterialX>`-free, `ui`-free, `render`-free) providing `ICommand`, `CompoundCommand` (atomic execute with rollback on failure), `CallbackCommand`, `CommandDescriptor` + `CommandParamSchema` + `RiskTier` (`ReadOnly`, `ViewportOnly`, `SessionMutate`, `DiskWrite`, `ExternalNetwork`), `CommandRegistry`, and `CommandHistory` (`Undo`/`Redo`, `canMergeWith`/`mergeWith` coalescing, bounded depth), wired live in `Application` for `selection.set`, `selection.clear`, and `selection.frame`.
- **Remaining `[TO-DO]` Expansion:** Register `render.*` (`#36`), JSON Schema export & USD transform/keyframe/material/light commands (`#11`, `#13`), `style.*` commands (`#17`/`#18`), and progressive-disclosure AI/MCP & creation tools (`#15`, `#16`).

### Rail 3 — `RenderBackbone`, Shared 6-MRT G-Buffer (`m_gObjectId` + `activeDepthView`) & Async Vision Readback
- **Status:** `m_gObjectId` + `m_gpuToSceneInstanceIdx` ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), `f611b59`), FP32 `rgba32f` `m_accumDirect`/`m_accumDiff`/`m_accumSpec` ([`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), `7be6e85`), and display-res `rgba16f` `selection_mask_taau.comp` ([`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35), `7be6e85`) are **implemented on `main`**; **`RenderBackbone` + `activeDepthView`/`m_gClipDepth` + separated AOVs & async vision snapshot `[TO-DO]`** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)).
- **Shared ID MRT (`m_gObjectId`, Implemented):** 6th G-Buffer attachment (`eR32G32Uint`: `.r = gpuInstId + 1u` where `0u = sky`, `.g = subMeshTriBase + uint(gl_PrimitiveID)`) wired in lockstep across `LumenGIPipeline`, `gbuffer.{vert,frag}`, `UsdVkGBufferShaderGenerator`, and `MaterialPipelineCache`, paired with dense `m_gpuToSceneInstanceIdx` / `m_sceneToGpuInstanceIdx` tables in [`src/render/gi/scene_gpu_bridge.hpp`](../src/render/gi/scene_gpu_bridge.hpp). Drives `#9` picking/highlighting today and feeds `#36` RT primary rays, `#10` ObjectID/Cryptomatte AOVs, `#17` 5-cue contours, and `#12` O(1) polygon face picking.
- **Unified `RenderBackbone`, `activeDepthView` & Separated AOVs (`[TO-DO]` `#36`, `#10`):**
  - Extract shared **`RenderBackbone`** (6-MRT G-Buffer, picking, `TemporalUpscaler`, `GpuProfiler`, Tonemap, Selection Outline, and mode-scoped VRAM aliasing) plus modular **`IRenderIntegrator`** (`LumenGIIntegrator`, `RayTracerIntegrator`, `PathTracerIntegrator`) out of monolithic `LumenGIPipeline` (`#36`).
  - Add `vk::ImageUsageFlagBits::eStorage` to all 6 G-Buffer color MRTs (`m_gWorldPosDepth`..`m_gObjectId`) and introduce **one** storage-writable `R32_SFLOAT` **`m_gClipDepth`** (`1.0` on miss), routing `TemporalUpscaler`, `selection_mask_taau.comp` (`#35`), `VolumetricPass`/`VolumetricRenderer` (`#14`), stylized passes (`#17`/`#18`), and gizmo depth tests (`#11`) through **`activeDepthView`** (`m_gDepth` in `LumenGI`, `m_gClipDepth` in `RayTracer`/`PathTracer` — avoiding Vulkan's ban on `eStorage` for `D32_SFLOAT` and eliminating duplicate depth buffers).
  - Reuse `#33`'s FP32 `R32G32B32A32_SFLOAT` `m_accumDirect`, `m_accumDiff`, and `m_accumSpec` as zero-extra-VRAM progressive PT accumulators (`#36`), extend with `#10`'s on-demand `DirectDiffuse`/`DirectSpecular` split + Split-Compare Snapshot Reference + multi-pass EXR, and add non-blocking `Renderer::requestAsyncVisionSnapshot(ConvergenceCriteria)` on [`Renderer`](../src/render/renderer.hpp) (`768×432` default / `1024×576` high-detail staging ring, zero `context.waitIdle()` stalls) for multimodal AI verification (`#15`).

---

## 4. Phased Execution DAG (`Phase 0` – `Phase 5`, Track B)

The roadmap follows **Track B** (evaluated, cycle-free topological order across **all 20 issues**, **6 GitHub Milestones**, and **21 native GitHub `blocked_by` edges**, with zero parent/child sub-issue lifecycle deadlocks):

- **Solid nodes (`I9`, `I2`, `I3`, `I33`, `I35`, `I4534`):** **Implemented** (`#9` in `f611b59`; `#3`, `#4`, `#5`, `#33`, `#34`, `#35` in `7be6e85`, PR `#32`, CLOSED; `#2` in `6e657ce`, PR `#41`, CLOSED — verified via both 31m02s headless & 39m04s live interactive ALab RT soaks).
- **Dashed nodes:** **`[TO-DO]`** planned work (12 open issues).

```mermaid
flowchart TD
    subgraph P0["Phase 0: Core GPU Stability, Polish & Selection"]
        I9["[Implemented f611b59] #9: 3D Picking & Rail 2 Core\nsrc/command/ + 6th MRT m_gObjectId + Maya/Outliner"]
        I2["[Implemented 6e657ce] #2: Animated ALab GPU Stability\nIn-place TLAS/BDA/staging + m_lightRevision"]
        I3["[Implemented 7be6e85] #3: Pause/Scrub Motion Vectors\nZero-TLAS flush + Pause reset + MV TAAU bypass"]
        I33["[Implemented 7be6e85] #33: Glossy Boiling & FP32 Accum\nrgba32f 3D-RGB shift + QMC/VNDF-MIS + det. Cache/Cull"]
        I35["[Implemented 7be6e85] #35: TAAU Outline Stability\nrgba16f selection_mask_taau.comp (16-phase lock)"]
        I4534["[Implemented 7be6e85] #4, #5, #34: Fur, Fabric & TAAU\nMicro-vellus cull, OpaqueFabric floor, curve TAAU lock"]
        I6["[TO-DO] #6: Compact-Viewport Polish\n798x448 TAAU fur fringe & HUD overlap"]
    end

    subgraph P1["Phase 1: Unified RT/PT Core, AOVs & Vision"]
        I36["[TO-DO] #36 (Ph 1+2A): Unified RT/PT Core\nRenderBackbone + IRenderIntegrator, BLAS Compact,\nOpenPBR BSDF/MediumStack, RayTracer, Progressive PT + Ada SER"]
        I10["[TO-DO] #10: AOVs, Split-Compare, EXR & Vision\nDirectDiff/Spec split, Cryptomatte, Multi-Pass EXR,\nAsync Vision Snapshot (ConvergenceCriteria)"]
    end

    subgraph P2["Phase 2: Interactive USD Authoring & Animation"]
        I11["[TO-DO] #11 (incl. Rail 1): TRS Gizmos & USD Layers\nEdit-Layer Manager, UsdNotice, libusd_usdValidation.so,\nW/E/R Gizmos & Zero-Stall GPU Sync"]
        I13["[TO-DO] #13: Keyframe Animation & Curve Editor\nHybrid timeSamples + Scalar TsSpline (libusd_ts.so),\nTimeline Markers & Dope Sheet"]
    end

    subgraph P3["Phase 3: Native 3D AI Authoring Agent"]
        I15["[TO-DO] #15: Native 3D AI Authoring Agent\nsrc/agent/: BYOK ILLMProvider, OS Keychain, SSE,\nMultimodal Vision Loop, Guardrails & Optional MCP"]
    end

    subgraph P4["Phase 4: Stylized NPR & 2028 Real-Time Path Tracing"]
        I17["[TO-DO] #17: Dial 2 Stylized / NPR Architecture\nsrc/render/stylized/: 3-Layer Transfer, 5-Cue Contours,\nKuwahara, TAM/Halftones, usd_vk:style:* Overrides"]
        I18["[TO-DO] #18: 4 Cinematic Stylized Presets\nArcane, Spider-Verse (12 FPS), Codehunters, Fallen Art"]
        I37["[TO-DO] #37 (Ph 2B): 2028 Real-Time Dynamic PT\nLightBVH, ReSTIR PT Enhanced, OMM, Wavefront,\nOpt-in DLSS-RR/OIDN3/NRD & Optional Build-Time slangc"]
    end

    subgraph P5["Phase 5: OpenVDB Volumetrics, Creation Suite & Mesh Modeling"]
        I14["[TO-DO] #14: Native OpenVDB / NanoVDB Volumetrics\nSparse GPU HDDA VolumetricRenderer, Blackbody,\nm_volumeRevision & Async VdbSequenceCache"]
        I16["[TO-DO] #16 (Part A+B): From-Scratch Creation Suite\nsrc/creation/: Procedural Kits/MtlX/Particles (A),\nFluid VDB VFX, BYOK/Local Gen3D & AssetNormalizer (B)"]
        I12["[TO-DO] #12 (5A to 5B): Sub-Object Mesh Modeling\nVertex/Edge/Face TRS + Soft Select (5A),\nOptional Half-Edge Extrude/Bevel/Delete/Weld (5B)"]
    end

    %% Exact 21 native GitHub blocked_by edges (blocker --> blocked)
    I3 --> I6
    I2 --> I36
    I3 --> I36
    I33 --> I36
    I35 --> I36
    I36 --> I10
    I36 --> I11
    I2 --> I11
    I11 --> I13
    I10 --> I15
    I13 --> I15
    I11 --> I15
    I10 --> I17
    I36 --> I17
    I17 --> I18
    I36 --> I37
    I36 --> I14
    I2 --> I14
    I14 --> I16
    I15 --> I16
    I11 --> I12

    style I6 stroke-dasharray: 6 4
    style I36 stroke-dasharray: 6 4
    style I10 stroke-dasharray: 6 4
    style I11 stroke-dasharray: 6 4
    style I13 stroke-dasharray: 6 4
    style I15 stroke-dasharray: 6 4
    style I17 stroke-dasharray: 6 4
    style I18 stroke-dasharray: 6 4
    style I37 stroke-dasharray: 6 4
    style I14 stroke-dasharray: 6 4
    style I16 stroke-dasharray: 6 4
    style I12 stroke-dasharray: 6 4
```

**Why Track B + the `#36` / `#37` split eliminates rework and cycles:**
- **Phase 0 (`#9`, `#2`, `#3`/`#4`/`#5`/`#33`/`#34`/`#35`, `#6`):** `#9` (`f611b59`), `#3`/`#4`/`#5`/`#33`/`#34`/`#35` (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED), and `#2` (`6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED — single-submit in-place TLAS/staging + `m_lightRevision` + 31m02s headless & 39m04s live interactive ALab RT soaks) are now **implemented**, immediately unblocking `#6` (`#3` satisfied) and satisfying **all 4 of 4 Phase 1 `#36` gates** (`#2`, `#3`, `#33`, `#35`). (`#4`, `#5`, `#34`, and `#6` are non-blocking leaves.)
- **Phase 1 (`#36` → `#10`):** Building `#36` (Phase 1+2A: `RenderBackbone` + `IRenderIntegrator` + `RayTracer` + unbiased progressive `PathTracer` with Ada HW SER) **before** `#10`, `#11`, `#17`, and `#14` means AOVs, Split-Compare, gizmo depth tests, stylized Stage 3, and NanoVDB build **once** on `RenderBackbone` + `activeDepthView` instead of targeting monolithic 3,906-line `LumenGIPipeline` and rewriting later.
- **Why Phase 2B Dynamic PT is split into leaf `#37` (Phase 4):** Because `#36 → #10 → #15` and `#36 → #17 → #18`, keeping Phase 2B (LightBVH, ReSTIR PT Enhanced, OMM, opt-in DLSS-RR/OIDN3/NRD, optional `slangc`) inside `#36` would falsely block `#10`, `#11`, `#15`, `#17`, and `#18`. Splitting Phase 2B into **`#37`** (`blocked_by: #36`, `out-degree = 0`) lets `#36` close cleanly at the end of Phase 1 while `#37` advances independently in Phase 4.
- **Deliberately omitted non-edges & zero sub-issue deadlocks:** `#36`/`#37` are **never** `blocked_by #18` (`#37` defines and honors `kGpuInstFlagSteppedSnap`, `#18` sets it — avoiding a `#36 → #10 → #17 → #18 → #36` cycle); `#15` uses progressive tool disclosure (`discover_tools`) so `#12`/`#14`/`#17`/`#18`/`#37` never block the AI Agent; `#9` is implemented on `main` and omitted from `blocked_by`; and GitHub tracking uses **6 Milestones + 21 native `blocked_by` edges with zero parent/child sub-issues** to avoid parent-close vs. child-unblock lifecycle deadlocks. Pure leaves (`out-degree = 0`): `#4`, `#5`, `#34`, `#6`, `#18`, `#37`, `#16`, `#12`.

---

## 5. Milestone & RFC Issue Tracker (All 20 Issues)

8 issues are **Implemented** ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) in `f611b59`; [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4), [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5), [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34), [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) in `7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED; [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) in `6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED — verified via both 31m02s headless & 39m04s live interactive ALab RT soaks); 12 issues remain **`[TO-DO]`**. Every Milestone and `Blocked By` cell below matches GitHub 1:1 (21 native `blocked_by` edges, with `#2`/`#3`/`#33`/`#35` satisfied):

| Milestone | Status | Issue | Scope, Deliverables & Verified Engineering Constraints | Blocked By (GitHub Native) |
| :--- | :---: | :--- | :--- | :--- |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`f611b59`) | [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) | **3D Picking, Highlighting, Outliner Sync, `F` Focus & Rail 2 Core:** Shared 6th G-Buffer ID MRT (`m_gObjectId` `eR32G32Uint`), `m_gpuToSceneInstanceIdx`, async 1×1 click pick, lock-free bitset marquee (`selection_marquee.comp`), RT/CPU ray pick (`selection_ray_pick.comp`) with `<= 2 px` glass depth-layer cycling, `SelectionSet` multi-select + `PointInstancer` `[#idx]`, post-tonemap `selection_highlight.frag` (zero `--exr-out` leak) + Wireframe highlight, Strict Maya/Houdini controls, non-quitting `Esc`, bidirectional Outliner sync, pure-C++23 `src/command/` (`CommandRegistry`/`CommandHistory`). *(Follow-up `#35` implemented in `7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED) | [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) | **Animated ALab GPU Stability Gate:** Eliminated ~23–30 min animated ALab GPU channel lockup via in-place TLAS `MODE_BUILD_KHR`, zero-BAR1 `AUTO_PREFER_HOST` 2-slot persistent mapped staging rings, single batched per-frame animated `SceneSync` submit (`0` steady-state `vkDeviceWaitIdle()` / `0` single-time submits), dedicated `Scene::m_lightRevision`, starvation-free staggered periodic clean dynamic BLAS rebuilds, lazy per-slot `GpuFrustumCuller`, `--present-mode fifo\|mailbox`, deduplicated Core scene bounds logging, and graceful `VK_ERROR_DEVICE_LOST` shutdown (exit code `2`). Verified via both a **31m02s** headless ALab RT soak (`3,372` frames, `graphicsSubmits=8055`, `dVmaMB=+0.00`, `max_BAR1=26 MiB/256 MiB`, `deviceLost=0`) and a **39m04s** live interactive ALab RT soak (`6,724` frames / ~`1,041` loops, `graphicsSubmits=11407`, `dVmaMB=+0.00`, `BAR1=26/256 MiB`, `deviceLost=0`, `0` alerts). *(Satisfies `#36`'s `#2` gate.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3) | **Pause/Scrub Motion-Vector Stabilization:** `Scene::clearTransformMotionHistory(bool)` flushing regular + `PointInstancer` `prevTransform`s, zero-TLAS resting motion-vector flush fast path (`SceneGpuBridge::stageRestingMotionFlush`, refactored from `flushRestingMotionVectors` in `6e657ce`), immediate ImGui Pause click-frame flush + same-frame temporal history reset (`Application`), and `DebugView::MotionVectors` TAAU bypass (`TemporalUpscaler::recordUpscale(..., bypassTemporal)`). *(Unblocks `#6` and satisfies `#36`'s `#3` gate.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4) | **Stoat Mouth `BasisCurves` Micro-Vellus Culling Fix:** Unit-scaled world-space micro-vellus curve culling (`< 2.8 mm` arc length & `< 0.16 mm` max raw width) plus prim-level pure micro-vellus groom suppression (`>= 85%` micro-stubble with all outliers `< 0.16 mm`) and topology-locked animated `lockedStrandMask` in `src/usd/mesh_extractor.{hpp,cpp}` & `src/scene/scene.cpp`. *(Leaf.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5) | **Sunlit Sweater `OpaqueFabric` Classifier & Curve Self-Shadow Fix:** Paired opacity/roughness classifier (`src/material/opacity_classifier.{hpp,cpp}`: `SolidGlass` / `BacklitTranslucent` / `OpaqueFabric` with derived matte yarn `solidRoughnessFloor` repairing `0.00`-roughness knit pores across `src/usd/material_extractor.cpp`, `src/render/gi/scene_gpu_bridge.cpp`, and `src/shaders/gbuffer.frag` via `kGiMatFlagOpaqueFabric`; reused by `#37` OMM) plus `< 1.5 cm` `BasisCurves` zero-texture self-shadow skip in `gi_rt_helpers.glsl`. *(Leaf.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33) | **Glossy Temporal Boiling, FP32 Accumulators & Viewport-Wide Determinism:** Stationary/dynamic signaling (`kFrameFlagSceneDynamic`, `kFrameFlagLightsChanged`, byte-exact light diffing, unjittered camera-motion tracking), FP32 `rgba32f` (`VK_FORMAT_R32G32B32A32_SFLOAT`) `m_accumDirect`/`m_accumDiff`/`m_accumSpec` denoiser with 3D-RGB 5×5 vector shift detector & firefly guard (`lumen_denoise.comp`, reused at `0` extra VRAM by `#36`), 4-det + 2-stratum QMC CDF direct lighting + Veach VNDF-MIS + refractive glass exit shading (`gi_rt_helpers.glsl`, `lumen_gather{,_fallback}.comp`), deterministic 4-phase `stride=2` voxel-keyed `SurfaceCache` (`surface_cache_update.comp`), deterministic 3-pass prefix-sum `GpuFrustumCuller` (`frustum_cull.comp`, `gpu_culling.{hpp,cpp}`), static volumetric IGN suppression (`volumetric_raymarch.comp`), and `geomDirty`-gated bounds. *(Satisfies `#36`'s `#33` gate.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34) | **Sub-Pixel Fur & Knitwear TAAU `0.67×`/`0.50×` Sparkle Fix:** Render-scale-aware `BasisCurves` ribbon floor (`0.34 / 1.60` at `0.67×`; `0.28 / 1.35` at Native `1.0×` in `gbuffer.vert`), neutral curve mip bias (`gbuffer.frag`), and aligned `temporal_upscale.comp` `1/(N+1)` settle → stationary quadratic lock + RGBA16F `(conf,streak)` packing + 3-axis `(Y,Co,Cg)` dynamic streak + 4-tap `±2` static-curve bracket. *(Leaf.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | **Implemented** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED) | [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) | **Post-TAAU Selection Outline Stability (`#9` Follow-Up):** Display-res `rgba16f` `selection_mask_taau.comp` (exact 16-phase Halton convergence → bit-exact static lock + `3×3` `gObjectId` unanimity & `FLAG_SCENE_DYNAMIC` deforming-mesh unlock) + smooth AA band in `selection_highlight.frag` (`0.00 ms` idle/Native; routed to `activeDepthView` in `#36`, pattern reused by `#17` stylized contours). *(Satisfies `#36`'s `#35` gate.)* | — |
| **Phase 0: Core GPU Stability, Polish & Selection** | `[TO-DO]` *(unblocked)* | [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) | **Compact-Viewport (`798×448`) Polish:** Tune low-resolution TAAU fur fringe stippling, strap aliasing, eye catchlights, and compact HUD layout now that `#3` (`7be6e85`) restored 16-phase TAAU convergence. *(Leaf.)* | [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3) *(done `7be6e85`)* |
| **Phase 1: Unified RT/PT Core, AOVs & Vision** | `[TO-DO]` | [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) *(Ph 1+2A)* | **Unified Hardware-RT OpenPBR Core — `RayTracer` & Progressive `PathTracer` (Ada HW SER):** Extract `RenderBackbone` + `IRenderIntegrator` (`LumenGIIntegrator`, `RayTracerIntegrator`, `PathTracerIntegrator`) with mode-scoped VRAM aliasing; Static BLAS Compaction (40–60% VRAM savings); Vulkan 1.4 / `m_hasHardwareSER` / OMM / CoopVec capability plumbing; unbiased OpenPBR `v1.1.2` BSDF PDF/IOR + `MediumStack[4]` + Chiang hair BCSDF; `eStorage` 6-MRT + `R32_SFLOAT` `m_gClipDepth` (`activeDepthView`) + Ray Cones + `#9`/`#17` ID parity; 2D HDRI CDF + Emissive Alias Table; GPU UV-bake MaterialX fallback; unbiased FP32 `1/N` progressive accumulation (reusing `#33`'s `m_accum*` at `0` VRAM, sample-0 center-ray lock, mandatory laptop thermal idle-sleep); single-source dual-entrypoint `path_tracer.comp` + 1-record `path_tracer.rgen` Ada HW SER; `IPathDenoiser` + upgraded MIT SVGF (lazy `0`-byte AI guide buffers); `render.*` commands; 2028 zero-cost sockets. | [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) *(all 4 satisfied)* |
| **Phase 1: Unified RT/PT Core, AOVs & Vision** | `[TO-DO]` | [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10) | **Rich AOVs, Split-Compare, Multi-Pass EXR & Async Vision Readback:** Built directly on `#36`'s `RenderBackbone`: on-demand `DirectDiffuse`/`DirectSpecular` split, ObjectID/Cryptomatte (reusing `m_gObjectId`), AO/Shadow AOVs, `tonemap.frag` split-wipe (incl. lazy `PathTracer` Snapshot Reference & Physical-vs-Stylized), `ExrWriter` (`tinyexr v1.0.13` `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`; `DWAA`/`DWAB` via optional `ASWF/OpenEXR v3.x`), FP32 PT EXR export, and non-blocking `Renderer::requestAsyncVisionSnapshot(ConvergenceCriteria)`. | [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) |
| **Phase 2: Interactive USD Authoring & Animation** | `[TO-DO]` | [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11) *(incl. Rail 1)* | **Interactive TRS Gizmos & Non-Destructive USD Edit-Layer Manager (Rail 1):** Deliver Rail 1 (`USDStage` session/override `SdfLayer` manager, `UsdNotice::ObjectsChanged` incremental sync, linking already-built `libusd_usdValidation.so`), `W`/`E`/`R` 3D gizmos on `RenderBackbone` + `activeDepthView` (with PT drag-pause/auto-resume hook), USD `xformOp`/`PointInstancer` authoring preserving `metersPerUnit` & Z-up, zero-stall double-buffered SSBO + in-frame `recordTLASUpdate()`, and `CommandRegistry` JSON Schema export. | [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) |
| **Phase 2: Interactive USD Authoring & Animation** | `[TO-DO]` | [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13) | **Keyframe Animation & Timeline/Curve Editor:** Static-scene timeline unlock, `S`/`K` keying & Auto-Key hooked into `#11` gizmos, timeline markers, Dope Sheet & Curve Editor. Authors vector TRS (`GfVec3d`/`GfVec3f`) and `TfToken visibility` via `timeSamples`, and links already-built `libusd_ts.so` for scalar-only `TsSpline` channels (`rotateX/Y/Z`, `focalLength`, `intensity`). | [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11) |
| **Phase 3: Native 3D AI Authoring Agent** | `[TO-DO]` | [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15) | **Native 3D AI Authoring Agent (`src/agent/`):** Pluggable BYOK `ILLMProvider` (OpenAI, Anthropic, Gemini, OpenAI-compatible local/Ollama/vLLM), OS native keychain (`SecretString` + logger redaction), async `std::jthread` HTTP/SSE worker, multimodal vision self-verification loop (`#10`), progressive tool disclosure (`discover_tools`), 3 guardrail modes + USD Layer Diff preview, `.jsonl` replay tests, and optional `--mcp-server`. | [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11) |
| **Phase 4: Stylized NPR & 2028 Real-Time Path Tracing** | `[TO-DO]` | [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17) | **Dial 2 Stylized / NPR Architecture & Automatic PBR-to-Stylized Transfer (`src/render/stylized/`):** Runs uniformly in Stage 3 over all 3 Dial 1 gears (`LumenGI`, `RayTracer`, `PathTracer`) via `activeDepthView` & `#35`-style `RG8` display-res contours; 3-layer automatic transfer preserving glass/metals/emissives/fur; 5-cue contours, instance-aware structure-tensor anisotropic Kuwahara, 3D-coherent TAM/halftones; non-destructive `usd_vk:style:*` overrides (`GpuStyleOverride`), `style.*` commands, `Stylized Look-Dev` UI (`0.00 ms` / `0 B` when disabled; `<= 2.5 ms` @ 1080p active). | [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) |
| **Phase 4: Stylized NPR & 2028 Real-Time Path Tracing** | `[TO-DO]` | [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18) | **4 Production Cinematic Style Presets (`data/styles/*.json`):** Calibrated presets over `#17` + all 3 Dial 1 gears: ***Arcane*** (depth-tiered gouache brush LOD), ***Spider-Verse*** (highlight/shadow halftones, CMYK DoF misregistration, optional 12 FPS "on twos" cadence setting `kGpuInstFlagSteppedSnap`), ***Codehunters*** (heavy silhouette/crease ink + crushed hatch shadows), and ***Fallen Art*** (impasto/charcoal chiaroscuro + optional 6–12 Hz Stage-3 micro-boil); `UsdRenderSettings` persistence via `libusd_usdRender.so`. *(Leaf.)* | [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17) |
| **Phase 4: Stylized NPR & 2028 Real-Time Path Tracing** | `[TO-DO]` | [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37) *(Ph 2B)* | **2028 Real-Time Dynamic Path Tracing (Split from `#36`):** Unified LightBVH (`UsdLux` + emissive tris), ReSTIR DI → ReSTIR PT Enhanced (I3D 2026, packed `<= 64 B` reservoirs, `<= 10 GB` VRAM auto-guard, `kGpuInstFlagSteppedSnap` reactive reset), Opacity Micromaps (`VK_KHR/EXT_opacity_micromap`, reusing `#5`'s `opacity_classifier.hpp`, `--omm auto\|on\|off`), Compute Wavefront Ray Compaction on non-HW-SER GPUs (Ampere/RDNA), opt-in dynamic AI denoisers (CMake `OFF` by default, `0` EULA in `release.yml`: DLSS 4/4.5 RR + Tier-B EMA ratio split, experimental Intel OIDN 3.0 Pruned Vulkan, optional NVIDIA NRD, auto-disabled on pause), and optional build-time-only `slangc`. *(Leaf — blocks nothing.)* | [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) |
| **Phase 5: OpenVDB Volumetrics, Creation Suite & Mesh Modeling** | `[TO-DO]` | [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14) | **Native OpenVDB / NanoVDB Sparse GPU Rendering:** Replace per-volume `VolumetricPass` with shared `VolumetricRenderer` (`PNanoVDB.h` sparse HDDA raymarching, Planckian blackbody fire, multi-light + Lumen/RT/PT volumetric shadows via `RenderBackbone` + `activeDepthView` + Set-0 `VolumeGridBDA`), decouple `Scene::m_volumeRevision` from `m_geometryRevision` (zero BLAS rebuilds), and add async LRU `VdbSequenceCache`. | [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) |
| **Phase 5: OpenVDB Volumetrics, Creation Suite & Mesh Modeling** | `[TO-DO]` | [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16) *(Part A+B)* | **From-Scratch 3D Asset, Animation & VFX Creation Suite** (`src/creation/`): **Part A** (can begin after `#13`/`#15`): procedural USD primitives/kits, `PointInstancer` scatter, MaterialX `v1.39.6` library, procedural animation (`timeSamples`/`TsSpline`/`UsdSkelAnimation`), `UsdGeomPoints` particle VFX. **Part B** (closes full `#16` after `#14`): Eulerian OpenVDB `.vdb` fluid VFX feeding `#14`, pluggable BYOK/local Text/Image-to-3D connectors (`IAssetGeneratorProvider`), strict `AssetNormalizer` (`kind="component"`, `libusd_usdValidation.so` gate), and `UsdSkel` motion retargeting. *(Leaf.)* | [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15) |
| **Phase 5: OpenVDB Volumetrics, Creation Suite & Mesh Modeling** | `[TO-DO]` | [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12) *(5A → 5B)* | **Sub-Object Mesh Modeling:** **5A (Item 4A):** Vertex/Edge/Face picking (reusing `#9`'s `m_gObjectId.g` triIdx) + topology-preserving TRS + Soft Selection (`B`) via `Mesh::getOriginalPointIndices()` and `m_dynamicVertexRevision` BLAS refit (preserving UVs/`UsdGeomSubset`/`UsdSkel`). **5B (Item 4B, Optional):** On-demand half-edge `EditablePolyMesh` Extrude/Bevel/Delete/Weld with single-prototype GPU rebuild. *(Leaf.)* | [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11) |

### 5.1 `[TO-DO]` Verified Engineering Constraints & Risk Mitigations

Each constraint below was audited directly against the current codebase, Vulkan SDK `1.4.370.0`, and OpenUSD `v26.11.1` / CPM dependencies so implementation PRs avoid rework:

| Area | Verified Ground Truth | `[TO-DO]` Design Mitigation |
| :--- | :--- | :--- |
| **Unbiased OpenPBR `v1.1.2` BSDF, PDF & Nested Dielectrics** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36)) | Current [`src/shaders/openpbr_bsdf.glsl`](../src/shaders/openpbr_bsdf.glsl) separates reflection/transmission weights, applies unit-slab surface Beer-Lambert tinting, and omits nested-dielectric IOR tracking and dispersion/coat-rotation fields in [`src/material/openpbr_material.hpp`](../src/material/openpbr_material.hpp). | Unify reflection/transmission lobe weights (`wTrans` in `wSum`, TIR branch probability in reflection PDF), add entering/exiting adjoint `n_V^2 / n_L^2` radiance compression + 4-slot `MediumStack[4]` (Schmidt & Budge 2002), restrict `exp(-sigma_a * dist)` strictly to interior ray segments, fix `coatIor` in `openpbrFresnelAiry`, add Ray Cones + normal mapping to RT hits, and verify `GpuOpenPBRMaterial` alignment with `static_assert` + `check_spirv_contracts.py`. |
| **Static BLAS Compaction & Ada Hardware SER `reorderingHint`** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | Uncompacted static BLASes consume ~500–700 MB extra VRAM on ALab; Ampere GPUs (RTX 3080) expose the SER extension header/struct while reporting `reorderingHint == NONE_EXT`; `llvmpipe`/MoltenVK reject unguarded `eRaygenKHR` descriptor flags. | Enable `VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR` (40–60% BLAS VRAM savings + better L2 BVH hit rate); activate 1-record `path_tracer.rgen` (`reorderThreadEXT` with `<= 64 B` packed FP16 live state across reorder) **strictly** when `m_hasHardwareSER == (reorderingHint == VK_RAY_TRACING_INVOCATION_REORDER_MODE_REORDER_EXT)` (keeping Ampere/RDNA on `path_tracer.comp` + `#37` Wavefront Ray Compaction); gate `eRaygenKHR` strictly on `context.supportsRayTracingPipeline()`. |
| **16 GB Laptop Thermal & 10 GB Desktop VRAM Guard** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | Keeping Lumen Surface Cache, Path Tracer, and ReSTIR pools resident together overflows 10 GB RTX 3080 VRAM; unbounded progressive PT accumulation permanently maxes out 80–150 W laptop GPUs (e.g. RTX 4090 Laptop 16 GB). | Alias/release mode-exclusive pools inside `RenderBackbone`, reuse `#33`'s FP32 `m_accum*` targets at `0` extra VRAM, enforce **mandatory converged idle sleep** at `maxAccumulatedSamples` (default `128–256`, presenting cached image at ~0% GPU), and auto-bound ReSTIR reservoirs/render-scale on `<= 10 GB` GPUs (`#37`). |
| **MIT OSS Default vs. Opt-In AI Denoiser Plugin Boundary** ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | [`deps.manifest.json`](../deps.manifest.json) and [`.github/workflows/release.yml`](../.github/workflows/release.yml) must remain 100% MIT open-source with zero proprietary/EULA redistributables; Vulkan SDK `1.4.370.0` bundles build-time `slangc`. | Ship upgraded **100% MIT SVGF/À-Trous** behind `IPathDenoiser` (`#36`) with lazy on-demand allocation of extra AI guide buffers (`0` extra VRAM when unused). Keep NVIDIA DLSS 4/4.5 Ray Reconstruction (`dlopen`/`LoadLibrary`), experimental Intel OIDN 3.0 Pruned Vulkan (Apache-2.0), and optional NVIDIA NRD **CMake `OFF` by default** in `#37` (`0` EULA in `release.yml`, auto-disabled on pause). Optional `slangc` is strictly build-time (never runtime `libslang.so`). |
| **Strict 4-Stage Stylized Contract & Tier-A/B Separation** ([`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | Injecting NPR shading into RT/PT bounces corrupts GI/ReSTIR/AI denoiser history; dual-res `1.0×` G-Buffers bloat VRAM; single-beauty AI denoisers merge diffuse and specular channels. | Enforce **Stage 1** Physical RT/PT → **Stage 2** Physical Denoise/Upscale → **Stage 3** Display-Res Stylized (`#35`-style `RG8` temporally resolved contour mask at `< 1.0×` scale, sample-0 center-ray G-Buffer lock on paused PT) → **Stage 4** `tonemap.frag` → `#9`/`#35` Outline → `#11` Gizmos → ImGui. Use **Tier-A** exact separated channels (`m_accumDirect/Diff/Spec`) for Lumen/SVGF/paused PT and **Tier-B** EMA-stabilized `R16G16_SFLOAT` ratio-guided split (`#37`) during interactive AI-denoised motion. `#37` defines/honors `kGpuInstFlagSteppedSnap`; `#18` sets it on 12 FPS snap frames. |
| **OpenUSD `v26.11.1` `TsSpline` & Already-Built Libraries** ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36)) | `ts/spline.h` & `libusd_ts.so` support **scalar floating-point types only** (`double`/`float`/`half`); `third_party/openusd/install/26.11.1/lib/` already builds `libusd_ts.so`, `libusd_usdValidation.so` (+ domain validators), and `libusd_usdRender.so`, though [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) does not link them yet. | Author vector TRS (`GfVec3d`/`GfVec3f`) and `TfToken visibility` via `timeSamples`; use `libusd_ts.so` for scalar channels (`rotateX/Y/Z`, `focalLength`, `intensity`). Link all three libraries strictly inside `src/usd/` behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp) with zero `<pxr/...>` leakage and zero OpenUSD rebuild. |
| **`tinyexr v1.0.13` `DWAA`/`DWAB` Gap & Sub-Object Split** ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)) | `tinyexr v1.0.13` supports multi-channel/multi-part `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE` but not `DWAA`/`DWAB`; `MeshExtractor` preserves `Mesh::getOriginalPointIndices()` and `SceneGpuBridge` supports in-place `m_dynamicVertexRevision` BLAS refits. | Isolate EXR output behind `ExrWriter` (`FP16` color, `FP32` data; optional `ASWF/OpenEXR v3.x` for `DWAA`/`DWAB`). Stage `#12` as **5A** topology-preserving Vertex/Edge/Face TRS + soft selection first, followed by optional **5B** half-edge `EditablePolyMesh` Extrude/Bevel/Delete/Weld. |

> **2028 Zero-Cost Architecture Sockets (Reserved in [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) / Respected in [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37); Full Implementations Deferred to Dedicated Follow-Up RFCs):** `IRadianceCache` tail-bounce hook (keeping persistent `VK_EXT/NV_cooperative_vector` RTX NRC and single-frame ORCA distinct; disabled on pause), `PathSpectrum` typedef for spectral HWSS, `evalHitMaterialClosure(hit, rayCone)` for Neural Materials/NTC, `AccelStructureManager` hooks for Blackwell LSS/CLAS/PTLAS and `kGpuInstFlagGaussianSplat` (`3DGRT`/`3DGUT`), `SceneResourceBindings` isolation for future `VK_EXT_descriptor_heap`, `SceneCamera` optics (`focusDistance`/`fStop`/`shutter`), `libusd_usdRender.so` (`UsdRenderSettings`/`UsdRenderVar`), and Set-0 `VolumeGridBDA` (`#14`).

---

## 6. Target Module Graph (Implemented Today vs. `[TO-DO]` Planned)

The architecture extends [`architecture.md`](architecture.md#2-module-dependency-graph) inside `namespace usd_vk` with **`src/command/` (Implemented Core)**, **`src/render/gi/` (`RenderBackbone` + `IRenderIntegrator`, `[TO-DO]`)**, **`src/render/stylized/` (`[TO-DO]`)**, **`src/agent/` (`[TO-DO]`)**, and **`src/creation/` (`[TO-DO]`)** while preserving every Hydra-clean boundary:

```mermaid
flowchart TD
    app["usd_vk_app (Implemented)\nApplication + cli_options"]
    ui["usd_vk_ui (Implemented)\nDear ImGui v1.93.1 + Planned Panels [TO-DO]"]
    render["usd_vk_render (Implemented + Planned [TO-DO])\nVulkan 1.3-1.4 + 6-MRT RenderBackbone + IRenderIntegrator\n(LumenGI / RayTracer / PathTracer + IPathDenoiser + AOV/NanoVDB)"]
    stylized["[TO-DO] src/render/stylized/ (#17/#18)\nStage 3 NPR Transfer, 5-Cue Contours,\nAnisotropic Kuwahara, TAM/Halftones, 4 Presets"]
    scene["usd_vk_scene (Implemented)\nScene / SelectionSet / Lights / Cameras (pxr-free header)"]
    anim["usd_vk_animation (Implemented)\nAnimationPlayer (+ Stepped Cadence [TO-DO])"]
    material["usd_vk_material (Implemented)\nMaterialX v1.39.6 + OpenPBR + GPU UV-Bake [TO-DO]"]
    usd["usd_vk_usd (Implemented)\nOpenUSD v26.11.1 (pxr isolated)\n+ Planned libusd_ts / libusd_usdValidation / libusd_usdRender [TO-DO]"]
    camera["usd_vk_camera (Implemented)\nMaya Orbit Camera"]
    core["usd_vk_core (Implemented)\nspdlog / GLM / Bounds / Transform"]

    command["usd_vk_command (Implemented Core: src/command/)\nICommand, CommandRegistry, CommandHistory\n(RiskTier, CompoundCommand + Planned Authoring/Render/Style [TO-DO])"]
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

    ui -.-> command
    ui --> render
    ui --> scene
    ui --> core

    render --> stylized
    stylized --> core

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
    render --> camera
    render --> core
    scene --> usd
    scene --> anim
    scene --> core
    usd --> material
    usd --> core
    material --> core
    camera --> core
    anim --> core

    style stylized stroke-dasharray: 6 4
    style agent stroke-dasharray: 6 4
    style creation stroke-dasharray: 6 4
```

- **Zero header boundary regressions:** `src/command/` (verified today) as well as planned `src/render/stylized/`, `src/agent/`, and `src/creation/` never include `<pxr/...>` or `<MaterialX*>`; all USD layer authoring, `TsSpline` curve writing, `UsdRenderSettings`/`usd_vk:style:*` I/O, and `libusd_usdValidation.so` checks remain strictly inside `src/usd/` behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp).
- **Zero render/UI coupling:** `usd_vk_render` (including `RenderBackbone`, `IRenderIntegrator`, `IPathDenoiser`, and `src/render/stylized/`) remains decoupled from `usd_vk_ui`, `usd_vk_command`, and `usd_vk_agent`, communicating with `Application` via callbacks and planned `Renderer::requestAsyncVisionSnapshot()`.

---

## 7. Open Architectural Design Questions

Before scheduling remaining implementation PRs across Phases 1–5, cross-cutting design decisions remain tracked below (with the viewport input / `Esc` contract resolved in `#9`, the Phase 0 stabilization gate resolved by Track B's `#2`/`#3`/`#33`/`#35` → `#36` gate — with `#3`/`#33`/`#35` landed in `7be6e85` and `#2` landed in `6e657ce` [PR `#41`], completing all 4/4 Phase 1 `#36` gates — and `#17` Open Q1 resolved by ordering `#10` before `#17`):

1. **USD Persistence & Layer Ownership Policy ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Should interactive and AI edits default strictly to a non-destructive sibling override sublayer (e.g., `<scene>.edits.usda` layered over read-only source files, Pixar/Solaris style) with explicit `Save Layer` / `Export Flattened`, or also support optional explicitly confirmed in-place mutation of an opened `.usda` root layer?
2. **Dear ImGui Workspace Architecture — `v1.93.1` Floating vs. `v1.93.1-docking` ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)):** With Agent Chat, Dope-Sheet/Curve Editor, AOV Viewer, Stylized Look-Dev, Render/PT Controls, Material/Light Inspector, and Asset Creator expanding panel count beyond the 6 existing floating windows, should CPM's Dear ImGui pin migrate to `v1.93.1-docking` (updating `usd_vk_gui_tests`) or stay floating with a tabbed inspector drawer?
3. **Overlay Gizmos, Curve Widgets & Sub-Object Scope ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13)):** Prefer ImGuizmo vs. native Vulkan 3D gizmos (`#11`) and custom `ImDrawList` vs. `ImPlot` for the Curve Editor (`#13`)? And is `#12` **5A** (topology-preserving Vertex/Edge/Face TRS + soft selection) sufficient for v1, or is **5B** (full half-edge Extrude/Bevel/Delete/Weld) required in the initial authoring milestone?
4. **Stylized Texture Transfer, Anchoring & Cadence Defaults ([`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)):** Should `#17` V1 ship purely with zero-disk-footprint real-time GPU texture abstraction or also include an opt-in offline UDIM texture-transfer baker (`tools/style_transfer_textures/`)? Should halftones/hatching default to `TriplanarWorld` or UV-space with triplanar fallback? And should `spiderverse` auto-enable stepped 12 FPS cadence or leave it opt-in via toggle / `usd_vk:style:cadenceFps`, with custom presets persisted as JSON (`data/styles/*.json`) and/or `UsdRenderSettings` (`libusd_usdRender.so`)?
5. **Opt-In AI Denoiser Priority & Build-Time `slangc` Activation ([`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)):** In Phase 4 (`#37`), which opt-in `IPathDenoiser` backend should be brought up first alongside the default MIT SVGF/À-Trous — dynamic `dlopen`/`LoadLibrary` **NVIDIA DLSS 4/4.5 Ray Reconstruction** or Apache-2.0 **Intel OIDN 3.0 Pruned Vulkan** — and should build-time-only `slangc` be activated in `#37` for ReSTIR PT Enhanced or deferred until neural radiance caching?
6. **AI Agent Network/TLS Stack & MCP Server Priority ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** For cross-platform HTTPS + SSE streaming in C++23, prefer linking `libcurl` (HTTP/2, proxies, OS TLS) vs. embedded `cpp-httplib` + OpenSSL/native TLS, and should `--mcp-server` mode ship in Phase 3 MVP or as an immediate follow-up?
7. **OpenVDB/NanoVDB, OpenEXR & Generative 3D Backends ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** In Phase 5 (`#14`), should `./scripts/setup_usd.sh` / `bootstrap.py` bundle full `OpenVDB + NanoVDB` (reusing local `oneTBB 2023.2.0`) or ship header-only NanoVDB (`.nvdb`) with an optional converter? For `#10` EXR export, ship v1 on `tinyexr v1.0.13` (`ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`) or add `ASWF/OpenEXR v3.x` for `DWAA`/`DWAB`? And for Phase 5 `#16` Part B, prioritize local open-weights (ComfyUI / Hunyuan3D / TRELLIS), BYOK cloud APIs (Meshy / Tripo3D / Hyper3D Rodin), or both behind `IAssetGeneratorProvider`?

---

## 8. `[TO-DO]` Verification & Definition of Done

Every PR implementing a **`[TO-DO]`** milestone above must satisfy the engine's existing production quality bar (see [`testing.md`](testing.md) and [`building.md`](building.md)):

- **Zero Regressions Across Existing Suites & CI Gates:** All 7 existing Catch2 CTest suites (including `usd_vk_command_tests` and the 5-file 100%-widget `usd_vk_gui_tests`), Linux `llvmpipe`, Windows MSVC `-Werror`, macOS MoltenVK `-Werror`, and Docs/Lint CI jobs remain green with **`0` Vulkan validation errors** (`--require-validation` + `run_sync_val.sh`), **`0` leaked VMA allocations** across mode switches / resizes / `0×0` minimize, `spirv-val`, `check_spirv_contracts.py`, `usd_vulkan_ground_truth.py`, and `audit-headers`.
- **Hydra-Clean, Secret-Safe & MIT-Clean Audits:** Zero `<pxr/...>` or `<MaterialX*>` header leaks outside `src/usd/` / `src/scene/scene.cpp` and `src/material/materialx_compiler.cpp`; zero plaintext secrets written to config files, logs, transcripts, or USD layers; and **`0` EULA/proprietary binaries** (DLSS-RR, Streamline, NRD, runtime `libslang.so`) in default [`deps.manifest.json`](../deps.manifest.json) / [`.github/workflows/release.yml`](../.github/workflows/release.yml).
- **CI Compute-Only BSDF/CDF & Path-Tracing Physics Oracles (`[TO-DO]` `#36`, `#37` in `usd_vk_render_tests` on Mesa `llvmpipe` — zero RT required, zero `SKIP`s):**
  - Execute production `openpbr_bsdf.glsl` + HDRI/emissive CDF compute shaders directly to assert: Monte Carlo PDF integral `1.000 ± 0.005` across all 8 OpenPBR lobes and entering/exiting dielectrics; white-furnace directional albedo `<= 1%` error with zero energy gain; Helmholtz reciprocity & zero NaN/Inf at grazing angles; 2D HDRI CDF & emissive alias-table L1 distribution error `< 1%`; LightBVH PDF normalization, packed `<= 64 B` reservoir ABI contracts, and Tier-B ratio sum preservation (`diffuse + specular == beauty`).
- **Hardware-RT Convergence, Stylized & Offline Authoring Oracles (`[TO-DO]`):**
  - Local HW-RT (`usd_vk_lumen_gi_tests` on RTX 4090 Laptop & RTX 3080): empirical `O(N^-0.5)` RMSE convergence slope (`16/64/256/1024` vs. 4096-SPP reference), NEE+MIS variance reduction (`Var(NEE+MIS) < 0.25 * min(Var(BSDF), Var(NEE))`), nested dielectric & Chiang fur checks, SER `.rgen` vs. `.comp` parity, thermal idle-sleep halt check, and Phase 4 `#37` biased-vs-unbiased `< 2%` per-tile parity + auto-disable-on-pause proof.
  - Stylized (`#17`/`#18`): inactive `0.00 ms` / `0 B` bypass, 5-cue contour accuracy, material-class preservation across all 3 lighting gears, 4 preset regressions (*Arcane* brush LOD, *Spider-Verse* CMYK DoF + 12 FPS stepped cadence + `kGpuInstFlagSteppedSnap`), and `<= 2.5–3.0 ms` @ 1080p budget.
  - Authoring (`#10`–`#16`): extended `usd_vk_command_tests` (USD edit layers & `TsSpline` round-trips), mocked `ILLMProvider` + `.jsonl` replay tests (`usd_vk_agent_tests`, zero live API keys), `AssetNormalizer` + `libusd_usdValidation.so` gates, multi-pass EXR/AOV checks, and NanoVDB `VdbSequenceCache` tests.
- **Documentation Hygiene:** When a **`[TO-DO]`** capability lands on `main`, move it out of `[TO-DO]` sections into the corresponding "Implemented Today" documentation and update this roadmap table in the same PR.

---

## 9. Related Guides

- [`architecture.md`](architecture.md) — Current implemented architecture (incl. `#9` & `src/command/`) and Section 6 `[TO-DO]` evolution summary.
- [`usd_and_materials.md`](usd_and_materials.md) — OpenUSD ingestion, MaterialX/OpenPBR pipeline, and `[TO-DO]` authoring/volume notes.
- [`cli.md`](cli.md) — Implemented CLI flags, Strict Maya/Houdini controls, floating panels, and `[TO-DO]` CLI/hotkey extensions.
- [`building.md`](building.md) — Current build presets and `[TO-DO]` optional build flags & dependencies.
- [`testing.md`](testing.md) — Current 7 CTest suites and `[TO-DO]` Phase 0 stability, RT/PT physics, stylized & authoring verification gates.
