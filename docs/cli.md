# CLI & Runtime Reference

Complete command-line flag, interactive viewport navigation, and Dear ImGui panel reference for `usd_vulkan_engine` (verified directly against [`src/app/cli_options.cpp`](../src/app/cli_options.cpp), [`src/app/application.cpp`](../src/app/application.cpp), and [`src/ui/imgui_ui.cpp`](../src/ui/imgui_ui.cpp)).

---

## 1. Synopsis

```bash
usd_vulkan_engine [options] [path/to/scene.usda]
```

- When no scene argument is supplied, `resolveAssetPath()` searches the current working directory and up to 5 ancestor directories of the executable for `data/scenes/01_cornell_box_gi.usda` (falling back to `data/scenes/spinning_cube.usda`).
- Relative paths passed via `[path/to/scene.usda]` or `--scene <path>` also search the current working directory and executable ancestors, so launching directly from the repository root resolves both assets and compiled SPIR-V shaders cleanly without changing directory.
- Passing `-h` or `--help` prints usage and exits with status `0`. Passing an unknown flag, out-of-range numeric value, malformed flag argument, or failing to load an explicit `--scene` / `--headless` target exits with status `1`. If Vulkan reports `VK_ERROR_DEVICE_LOST` or exceeds a bounded GPU fence or timeline-semaphore wait timeout, the engine halts GPU work cleanly and exits with status `2`.

---

## 2. Command-Line Options

### Window, Execution & Capture

| Flag | Values / Default | Description |
| --- | --- | --- |
| `-h`, `--help` | flag | Print CLI usage summary and exit cleanly. |
| `--scene <path>` | USD / MaterialX path | Path to `.usd`, `.usda`, `.usdc`, `.usdz`, or `.mtlx` asset (equivalent to the single positional argument). |
| `--width <px>` | int in `[1, 16384]` *(default `1280`)* | Initial window / framebuffer width in pixels. |
| `--height <px>` | int in `[1, 16384]` *(default `720`)* | Initial window / framebuffer height in pixels. |
| `--headless` | flag | Create a hidden window for automated/batch rendering (disables `imgui.ini` persistence). |
| `--present-mode <mode>` | `fifo`, `mailbox` *(default: auto / `mailbox` fallback `fifo`)* | Select swapchain presentation mode (`fifo` enforces VSync pacing; `mailbox` prefers low-latency non-blocking presentation when supported). |
| `--frames <N>` | uint64 *(default `0` = unlimited; alias `--max-frames`)* | Exit cleanly after rendering `N` frames. **Headless capture default:** when `--headless` is combined with `--screenshot`, `--screenshot-ui`, or `--exr-out` and `--frames` is omitted, defaults to **`24`** frames so temporal GI and TAAU converge cleanly. |
| `--screenshot <out.png>` | file path | Capture a **pre-ImGui, pre-selection-outline** tonemapped sRGB PNG (`Renderer::saveScreenshotPNG`) after the final rendered frame. |
| `--screenshot-ui <out.png>` | file path | Capture a **full-window composite PNG including post-tonemap selection outline and floating Dear ImGui panels** (`Renderer::saveCompositeScreenshotPNG` via a Vulkan §8.2-compatible offscreen capture pass) after the final rendered frame. |
| `--exr-out <out.exr>` | file path | Capture the **pre-ImGui, pre-selection-outline** linear HDR `R16G16B16A16_SFLOAT` buffer as an OpenEXR file (`Renderer::saveScreenshotEXR`) after the final frame (guaranteed zero outline contamination). |
| `--no-validation` | flag | Disable `VK_LAYER_KHRONOS_validation` and `VkDebugUtilsMessengerEXT` at runtime (in builds configured with `USD_VULKAN_ENGINE_VALIDATION=ON`). |

### Rendering, GI, Upscaling & Concurrency

| Flag | Values / Default | Description |
| --- | --- | --- |
| `--render-mode <mode>` | `lumen` *(default)*, `raytracer`, `pathtracer`, `openpbr`, `solid`, `wireframe` | Select active rendering gear (`raytracer`/`rt`: authentic pure HW-RT direct/specular/RTAO; `pathtracer`/`pt`: unbiased progressive FP32 Monte Carlo OpenPBR v1.1.2 path tracer with cross-vendor HW SER `.rgen` auto-activation; aliases: `lumengi`, `lumen_gi`, `lumen-gi`, `hybrid`, `hybridgi`, `ray_tracer`, `ray-tracer`, `path_tracer`, `path-tracer`, `pbr`, `wire`). |
| `--spp <N>` | int in `[1, 64]` *(default `1`)* | Path Tracer samples per frame executed via TDR-safe multi-batch dispatches of up to `16` SPP/dispatch (live-motion SVGF preview capped at `16` SPP/frame). |
| `--max-samples <N>` | int in `[0, 1000000]` *(default `256`)* | Path Tracer mandatory laptop thermal idle-sleep cap in accumulated samples (`0` = uncapped offline). When `--headless --render-mode pathtracer --frames F --spp S` is passed without `--max-samples`, the cap automatically lifts to `F * S` so offline renders converge cleanly. |
| `--pt-bounces <N>` | int in `[1, 32]` *(default `8`)* | Path Tracer maximum path depth in `[1, 32]`. |
| `--rt-bounces <N>` | int in `[1, 16]` *(default `4`)* | Ray Tracer maximum recursive mirror/glass reflection/refraction bounces. |
| `--rt-ao-samples <N>` | int in `[1, 16]` *(default `2`)* | Ray Tracer ambient-occlusion rays per pixel (`RTAO`). |
| `--pt-denoiser <mode>` | `svgf` *(default)*, `off` | Path Tracer live-motion denoiser: `svgf` (100% MIT Spatiotemporal SVGF / À-Trous during camera/scene motion, bypassed on stationary FP32 convergence) or `off` (raw unbiased progressive output). |
| `--wireframe` | flag | Shortcut for `--render-mode wireframe`. |
| `--debug-view <view>` | `final` *(default)*, `albedo`, `normals`, `roughness_metallic`, `direct`, `indirect`, `reflections`, `surface_cache`, `motion` | Visualize intermediate G-Buffer, direct/indirect GI, specular reflections, voxel surface cache, or screen-space motion vectors (aliases: `basecolor`, `normal`, `roughness`, `metallic`, `rm`, `direct_lighting`, `directlighting`, `indirect_gi`, `indirectgi`, `gi`, `reflection`, `specular`, `surfacecache`, `cache`, `motion_vectors`, `motionvectors`). Under TAAU, `motion` (`DebugView::MotionVectors`) bypasses temporal accumulation and RCAS sharpening so resting/paused frames show instantaneous velocity with zero temporal ghosting; switching views resets TAAU history cleanly. |
| `--tonemap <mode>` | `aces` *(default)*, `agx`, `none` | Select HDR-to-display tonemapping curve applied prior to hardware sRGB swapchain encode (alias: `linear` for `none`). |
| `--exposure <value>` | finite float `> 0.0` *(default `1.0`)* | Linear exposure multiplier applied prior to tonemapping. |
| `--no-rt` | flag | Force-disable hardware ray tracing (`VK_KHR_ray_query` / `VK_KHR_acceleration_structure`) and run the screen-space + analytical OpenPBR GI fallback (`lumen_gather_fallback.comp`). |
| `--upscaler <backend>` | `none` *(default)*, `taau`, `dlss`, `fsr`, `xess` | Select temporal super-resolution backend (`taau` / `builtin` / `builtintaau` enables `BuiltinTAAU` + FidelityFX RCAS plus display-res Pass 5e `SelectionMaskTAAU` when a selection outline is active; `dlss`/`fsr`/`xess` bind the vendor hook interface with automatic fallback when unavailable; alias: `off`). |
| `--upscale-scale <float>` | float in `[0.5, 1.0]` *(default `1.0`)* | Internal G-Buffer / GI render resolution ratio prior to temporal upscaling (e.g., `0.67` for Quality-tier 1080p). On compact viewports below `1280×720` pixel area, `TemporalUpscaler::computeEffectiveRenderScale()` smoothly lifts the effective scale toward `1.0×` Native TAA (`798×448 @ 0.67× → 798×448`) to preserve thin-fur and diagonal-silhouette density while keeping requested scale exact at `>= 720p`. |
| `--gpu-skinning` | flag | Enable ring-buffered GPU compute `UsdSkel` skinning (`skel_skin.comp`) + same-frame in-place BLAS refit & TLAS update. |
| `--no-gpu-culling` | flag | Disable deterministic 3-pass prefix-sum GPU frustum culling (`frustum_cull.comp`) and `vkCmdDrawIndexedIndirectCount` indirect drawing. |
| `--mtlx-live-shaders` | flag | Enable live-compiled MaterialX `v1.39.6` procedural G-Buffer MRT pipelines (`UsdVkGBufferShaderGenerator` + `MaterialPipelineCache`), with automatic baked fallback. |
| `--async-compute` | flag | Enable dedicated async compute queue submission synchronized with graphics via Vulkan 1.2 timeline semaphores. |
| `--mt-recording` | flag | Enable multi-threaded secondary command buffer recording (`ThreadedCommandRecorder`). |
| `--shader-hot-reload` | flag | Enable live GLSL file watcher polling `src/shaders/` and rebuilding affected pipelines in-process via `shaderc`. |

### OpenUSD Stage, Camera, Playback & Memory Budgets

| Flag | Values / Default | Description |
| --- | --- | --- |
| `--camera <idx\|name\|path>` | integer `>= 0`, camera name, or prim path *(default `0`)* | Select an authored `UsdGeomCamera` by index (e.g., `0`, `2`), leaf name (e.g., `renderCam`), or full USD prim path (e.g., `/root/cameras/renderCam`). |
| `--frame <timeCode>` | finite double *(alias `--start-frame`)* | Evaluate and seek the USD stage to `timeCode` on startup (e.g., `--frame 1004`). |
| `--pause` | flag | Start with timeline playback paused (recommended with `--frame` for deterministic static-frame captures). Pausing (via `--pause`, `Space`, or the ImGui Pause button) immediately flushes resting transform & dynamic-vertex motion vectors via `Scene::clearTransformMotionHistory(true)` (and resets temporal history if animation stepped earlier on the same frame) so paused captures emit exact zero resting motion vectors. |
| `--purpose <mode>` | `render` *(default)*, `proxy`, `both` | Filter `UsdGeomImageable` geometry purpose across regular meshes, scenegraph instances, and `PointInstancer` prototypes (aliases: `render_and_proxy`, `renderandproxy`, `all`). |
| `--mat-purpose <mode>` | `full` *(default)*, `preview`, `all` | Select `UsdShadeMaterialBindingAPI` material purpose (`full` falls back cleanly to `preview` then `allPurpose`; aliases: `allpurpose`, `all_purpose`). |
| `--curves <mode>` | `auto` *(default)*, `ribbon`, `tube` | Select `UsdGeomBasisCurves` tessellation mode (`auto` uses closed Bishop tubes for small bundles and lean camera-billboarded ribbons for dense hair/fur; alias: `tubular`). Applies unit-scaled world-space micro-vellus culling (`< 2.8 mm` long & `< 0.16 mm` wide, plus `>= 85%` pure micro-vellus prim suppression) with topology-locked strand masks across animation frames. |
| `--max-curve-verts <N>` | uint64 *(default `3000000`; `0` = unlimited)* | Global `UsdGeomBasisCurves` vertex budget with adaptive strand striding and `width * sqrt(stride)` volume compensation. |
| `--max-tex-dim <N>` | int in `[1, 16384]` *(default `0` = `TextureManager` default)* | Maximum resident texture dimension cap (e.g., `1024`, `2048`). |
| `--vram-budget-mb <MB>` | uint64 in `[1, 65536]` *(default `0` = auto `clamp(35% VRAM, 256 MiB, 3.5 GiB)`)* | Texture VRAM residency budget in MiB driving fair batch downsampling and virtual mip clamping. |
| `--acescg-exr` | flag | Convert color-channel OpenEXR maps from Academy ACEScg (AP1) to Linear Rec.709 / sRGB on upload (never applied to scalar/normal or explicitly `"raw"`/`"linear"` maps). |

### Initial UI State & Prim Selection

| Flag | Values / Default | Description |
| --- | --- | --- |
| `--ui-panels <csv>` | comma-separated subset of `none`, `stats`, `gi`, `outliner`, `skeleton`, `profiler`, `all` *(default: `stats`)* | Override initial visibility of floating Dear ImGui panels (aliases: `lumen`/`lumen_gi`/`lumen-gi` for `gi`, `hierarchy` for `outliner`, `skel` for `skeleton`, `telemetry` for `profiler`). Including `outliner` auto-expands the root hierarchy two levels. |
| `--select-prim <path>` | USD prim path | Pre-select a USD prim via `selection.set` on startup (highlighting it in the viewport, auto-expanding its ancestor tree, and scrolling to it in the **Scene Outliner**, e.g., `/World/Geometry/TallBox`). |

### Runtime Environment Variables (Opt-In Diagnostics, Host-Safety & Overrides)

| Variable | Values / Default | Description |
| --- | --- | --- |
| `USD_VK_HEARTBEAT_SEC` | float seconds in `[0.5, 3600]` *(unset = disabled)* | Periodically log and flush `[Heartbeat]` stability telemetry during long playback runs (`application.cpp`). |
| `USD_VK_FRAME_SLEEP_MS` | float milliseconds in `[0.5, 5000]` *(rounded via `std::llround`; unset = disabled)* | Sleep between rendered frames to reduce GPU duty cycle while running background captures or interactive sessions alongside other desktop applications. |
| `USD_VK_FENCE_TIMEOUT_SEC` | float seconds in `[0.1, 3600]` *(default `90` Release / `120` Validation)* | Override the bounded GPU wait ceiling governing both `waitForFenceBounded` and `waitForTimelineSemaphoreBounded`; warns every 10 s and latches `VK_ERROR_DEVICE_LOST` cleanly (exit code `2`) if exceeded. |
| `USD_VK_ALLOW_CPU_RT` | `1` *(unset / `0` = disabled)* | Opt into experimental hardware-RT extensions on `eCpu` physical devices (e.g., Mesa `llvmpipe`); disabled by default so CPU Vulkan devices use the non-RT fallback path (see also [`docs/building.md`](building.md)). |
| `MATERIALX_SEARCH_PATH` | directory path *(unset = auto-discover)* | Runtime override for the MaterialX `v1.39.6` standard library search directory (see also [`docs/usd_and_materials.md`](usd_and_materials.md)). |

### `[Diagnostics]` & `[Heartbeat]` Output Format

- **`[Diagnostics]` (logged on shutdown):** Emits `prototypes`, `instances`, `triangles` (`protoTris`), `textures` (`udimSets`, `udimTiles`, `droppedMips`), `texVRAM`, `geo+BLAS`, `totalVMA`, `vmaAllocs`, `peakRSS`, `avgFrame` (`firstFrame`), optional `gpuTotal [pass=ms, ...]`, `frames`, `waitIdle`, `singleTimeSubmits`, `graphicsSubmits`, `fenceTimeouts`, `tlasAllocs`, `tlasInPlace`, `blasRefits`, `blasCleanRebuilds`, `lightUploads`, `deviceLost`, and `validationErrors`.
- **`[Heartbeat]` (logged periodically when `USD_VK_HEARTBEAT_SEC` is set):** Emits `frame`, `vmaMB`, `vmaAllocs`, `rssMB`, `waitIdle`, `singleTimeSubmits`, `tlasAllocs`, `tlasInPlace`, `blasCleanRebuilds`, and `lightUploads`.

---

## 3. Common Launch Recipes

```bash
# Default interactive viewer (loads data/scenes/01_cornell_box_gi.usda)
./build/gcc15-release/src/app/usd_vulkan_engine

# Tier-1 MaterialX live G-Buffer specialization
./build/gcc15-release/src/app/usd_vulkan_engine \
  --mtlx-live-shaders data/scenes/03_materialx_nodegraph_showcase.usda

# GPU compute skinning + async compute + multi-threaded command recording
./build/gcc15-release/src/app/usd_vulkan_engine \
  --gpu-skinning --async-compute --mt-recording data/scenes/walk_cycle.usda

# Headless TAAU + AgX capture (defaults to 24 convergence frames)
./build/gcc15-release/src/app/usd_vulkan_engine --headless \
  --upscaler taau --upscale-scale 0.67 --tonemap agx \
  --screenshot /tmp/cornell.png --exr-out /tmp/cornell.exr \
  data/scenes/01_cornell_box_gi.usda

# Headless composite UI screenshot with explicit floating panels & prim highlight
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 32 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --ui-panels stats,gi,outliner --select-prim /World/Geometry/TallBox \
  --screenshot-ui /tmp/cornell_ui.png data/scenes/01_cornell_box_gi.usda

# Non-RT screen-space + analytical OpenPBR fallback
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 --no-rt \
  data/scenes/01_cornell_box_gi.usda

# Tailored ASWF ALab Stage-B interactive 1080p TAAU session
./build/gcc15-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --pause --max-tex-dim 2048 \
  --tonemap aces --exposure 0.85 --upscaler taau --upscale-scale 0.67 --no-validation
```

---

## 4. Viewport Navigation & Keyboard Shortcuts

Viewport navigation follows **Strict Maya/Houdini** conventions with Dear ImGui input isolation: camera navigation requires `Alt` with mouse buttons (freeing plain `LMB` for picking & marquee selection and reserving plain `MMB`/`RMB`), drags started inside floating ImGui panels never affect the viewport, drags started in the viewport continue smoothly across panels and release cleanly, and viewport hotkeys are suppressed whenever an ImGui popup, menu, combo, or text-input widget is active.

| Input | Action |
| --- | --- |
| `Alt + LMB` drag | **Tumble / Orbit** around target (strict Maya/Houdini; world `+Y` horizon, gimbal-safe `±89.5°` pole clamp) |
| `Alt + MMB` drag | **Track / Pan** camera (exact 1:1 Maya screen-space pixel tracking) |
| `Alt + RMB` drag | **Dolly / Zoom** exponentially (drag right/down = in, left/up = out) |
| Mouse wheel | **Dolly / Zoom** exponentially without `Alt` (scroll up = in, scroll down = out) |
| `LMB` click (`<= 4 px`, no `Alt`) | **Pick Replace** via 6th G-Buffer ID MRT (`m_gObjectId`); empty sky clears selection. Repeated plain `LMB` clicks within `<= 2 px` (same camera/scene) cycle deeper through transparent glass / overlapping meshes and wrap back to front-most on miss. |
| `LMB` drag (`> 4 px`, no `Alt`) | **Marquee Box-Select Replace** with live rubber-band overlay |
| `Shift + LMB` click / drag *(no `Alt`)* | **Pick / Marquee Add** to active selection |
| `Ctrl + LMB` click / drag *(no `Alt`)* | **Pick / Marquee Toggle** in active selection |
| `Q` | **Select Tool** (`ViewportTool::Select`) |
| `F` | **Frame Selection Union** (fits union bounds of selected prims and/or `PointInstancer` sub-instances via `Scene::computeSelectionBounds()`; falls back to **Frame All** if empty or bounds are invalid) |
| `A` | **Frame All** (fits the entire scene bounding sphere in the viewport) |
| `Home` | **Reset Camera** to the active authored `UsdGeomCamera` (restoring exact authored `fovY` and camera roll) or default framing |
| `Ctrl + Z` | **Undo** (`CommandHistory`) |
| `Ctrl + Shift + Z` / `Ctrl + Y` | **Redo** (`CommandHistory`) |
| `Space` | **Play / Pause** timeline animation (`usd_vk::AnimationPlayer`; pausing immediately flushes resting motion vectors and resets temporal history if animation already stepped on the same frame) |
| `Left` / `Right` | **Step Previous / Next Frame** (supports key repeat; flushes discontinuous step velocity and resets temporal history on frame change) |
| `Ctrl + O` | **Open File Loader** (`.usd`, `.usda`, `.usdc`, `.usdz`, `.mtlx`) |
| `Esc` | **Non-Quitting Layered Dismiss:** 1) Dismiss active popup/menu/dialog (File Loader, `ImGuiFileDialog`, or About) → 2) Cancel active marquee drag without changing selection → 3) Clear non-empty selection (`selection.clear`). **`Esc` never quits.** |
| `Ctrl + Q` / `Alt + F4` | **Exit** application immediately (also `File → Exit`) |

---

## 5. Floating Dear ImGui Panels & Menus

Dear ImGui `v1.93.1` is configured with **floating** panels (non-docking release) whose window layout persists in the OS user configuration directory during interactive runs (never creating a stray `./imgui.ini` in the working directory):

- **Linux:** `$XDG_CONFIG_HOME/usd_vulkan_engine/imgui.ini` (fallback `$HOME/.config/usd_vulkan_engine/imgui.ini`)
- **Windows:** `%APPDATA%\usd_vulkan_engine\imgui.ini` (fallback `%LOCALAPPDATA%\usd_vulkan_engine\imgui.ini`)
- **macOS:** `~/Library/Application Support/usd_vulkan_engine/imgui.ini`
- **Headless / Test Runs:** Disabled (`IniFilename = nullptr`).

### Main Menu Bar

- **`File`:** `Open USD / MaterialX...` (`Ctrl+O`), `Exit` (`Ctrl+Q`).
- **`Edit`:** `Undo` (`Ctrl+Z`), `Redo` (`Ctrl+Shift+Z`), `Clear Selection` (`Esc`), `Frame Selected` (`F`).
- **`View`:** Panel visibility toggles (`Show Stats`, `Lumen GI & Render Controls`, `Scene Outliner`, `Skeleton Inspector`, `GPU Profiler & Telemetry`), `Reset / Frame Camera` (`Home`), `Selection Outline`, `Wireframe Mode`, `Render Mode` (`Lumen GI`, `Ray Tracer (HW RT)`, `Path Tracer (Unbiased PT)`, `OpenPBR`, `Solid`, `Wireframe`), `GI / Material Debug` (all 9 debug views), `Tonemapper` (`ACES`, `AgX`, `None`), `Scene Cameras` (when authored cameras exist), and `USD Variants` (when `VariantSet`s exist).
- **`Help`:** `About`.

### Floating Windows (Non-Overlapping 1920×1080 Defaults)

| Window Title | `--ui-panels` Token | Purpose |
| --- | --- | --- |
| **`Stats`** | `stats` | Active GPU device name (`GPU: <deviceName>`), live FPS & total GPU frame time (`GI #frame`), animation frame/state, active render mode, tonemapper & exposure, active debug view (when non-`Final`), Hardware RT status, scene prototype/instance/light counts, material (incl. procedural MtlX) & GPU culling visible/total counts, BLAS count & texture VRAM MiB / resident texture count, active selection summary, and loaded asset filename. On compact viewports (`< 960×540` logical DPI-scaled), automatically collapses into a 2-line compact HUD (`FPS | GPU ms | internal WxH`, `[+]`/`[-]` expand/collapse toggle, and `Anim` + debug/selection status). |
| **`Scene Outliner`** | `outliner` | Collapsible USD prim hierarchy tree with prim type tags, bidirectional multi-select highlights (primary orange / secondary cyan) with `LMB`/`Shift+LMB`/`Ctrl+LMB`, auto-expand & scroll-to-prim reveal on viewport picks, inline `[#idx]` / `[#idx +N]` `PointInstancer` badges, selection header summary with `Frame (F)` & `Clear` buttons, double-click select+frame, and per-prim cascading `##vis` visibility toggles (synced with `primvars:glimpse:visibility:{primary,shadow}` hidden proxies). |
| **`Lumen GI Controls`** | `gi` | Interactive GI intensity, ray count, bounce/surface-cache controls, denoiser tuning, exposure, upscaler backend & render scale (displaying `Internal -> Display` plus `(floor N%)` when the `< 720p` compact-viewport TAAU floor is active), RCAS sharpness, GPU culling/skinning, live MaterialX shaders, volumetrics, async compute, MT recording, Shader Hot-Reload (`Reload Shaders Now`), and Section 4 **`Ray Tracer & Path Tracer (RT / PT)`** controls (lighting gear selector, RT bounces / RTAO samples, PT bounces / SPP / thermal idle cap / Russian Roulette / HW SER / live denoiser / firefly clamp / `Reset Accumulation`). |
| **`GPU Profiler & Telemetry`** | `profiler` | Active GPU device name (`GPU: <deviceName>`), per-pass Vulkan hardware timestamp bars across the 11 baseline GPU passes (starting with Pass 0a `SceneSync`, followed by `Culling`, `GBuffer`, `HiZ`, `SurfaceCache`, `LumenGather`, `Denoise`, `Volumetrics`, `Upscale`, `Tonemap`, `ImGui`, plus 5 on-demand selection/picking scopes: `SelectionMaskTAAU`, `SelectionHighlight`, `PickCopy`, `MarqueePick`, `RayPick`), GPU culling draw counts, `TextureManager` VRAM residency stats, and RT/async-compute/MT/volumetrics/upscaler telemetry. |
| **`Skeleton Inspector`** | `skeleton` | `UsdSkel` joint hierarchy tree, animated joint world transforms, and CPU/GPU compute skinning toggle. |
| **`PlaybackControls`** | *(always shown, bottom-center)* | Play/Pause, step previous/next, frame slider, speed drag control (`-4.0×..4.0×` in UI; `AnimationPlayer` supports `-10×..10×`), and Loop toggle anchored at bottom-center; automatically slims padding, buttons, and slider width on compact viewports (`< 960×540` logical DPI-scaled). |
| **`Open USD / MaterialX File`** | *(opened via `Ctrl+O`)* | Direct path entry, recent files list, and `ImGuiFileDialog v0.6.8` browser. |

---

## 6. `[TO-DO]` Planned CLI, Hotkey & Workspace Extensions

> [!NOTE]
> **Not yet implemented in code:** Every flag, hotkey, and panel listed in this section is a **`[TO-DO]` planned RFC capability** tracked in [`docs/roadmap.md`](roadmap.md). Passing any flag below to `usd_vulkan_engine` today exits with an unknown-flag error. *(Viewport 3D picking, marquee selection, Strict Maya/Houdini controls, non-quitting layered `Esc`, `Q` Select tool, and `Ctrl+Z` / `Ctrl+Shift+Z` / `Ctrl+Y` Undo/Redo landed in [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) [CLOSED] and are documented in Sections 4–5 above.)*

### `[TO-DO]` Planned CLI Flags

| Planned Flag | Phase & Issue | Planned Behavior |
| --- | --- | --- |
| `--exr-passes <csv\|all>` | Phase 1 ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)) | Select multi-pass AOV layers (`Beauty`, `DirectDiffuse`, `DirectSpecular`, `IndirectDiffuse`, `IndirectSpecular`, `Emission`, `Albedo`, `ShadingNormal`, `GeoNormal`, `Roughness`, `Metallic`, `DepthZ`, `MotionVectors`, `ObjectID`, `MaterialID`, `Cryptomatte`, `AO`, `ShadowTransmittance`) for OpenEXR export. |
| `--exr-compression <codec>`, `--exr-multipart`, `--exr-colorspace <linear_srgb\|acescg>` | Phase 1 ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)) | Control single-part vs. multi-part EXR layout, FP16 color / FP32 data precision, linear Rec.709 vs. ACEScg chromaticities, and compression (`tinyexr v1.0.13` supports multi-channel/multi-part `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE` today; `DWAA`/`DWAB` + `HTJ2K` are an open choice against adding CY2027 `ASWF/OpenEXR 3.5.x` `>= 3.5.5`). |
| `--mcp-server <stdio\|http-local>` | Phase 3 ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)) | Expose the unified `CommandRegistry` over Model Context Protocol `2026-07-28` stateless core (`stdio` MVP default; loopback `127.0.0.1`-only Streamable HTTP with bearer auth, strict `Origin` `403` validation, and `server/discover`) so external coding/3D agents can inspect and author live stages with identical undo and guardrail protection. |
| `--agent-replay <session.jsonl>` | Phase 3 ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)) | Deterministically replay recorded agent command sessions offline for regression testing and CI verification without live API keys. |
| `--style <none\|arcane\|spiderverse\|codehunters\|fallen-art>`, `--style-config <path.json>` | Phase 4 ([`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)) | Activate Dial 2 Stylized Stage 3 rendering (and `--ui-panels style` for `Stylized Look-Dev`) with built-in or custom JSON presets uniformly over any Dial 1 lighting gear (`LumenGI`, `RayTracer`, `PathTracer`). |
| `--omm <auto\|on\|off>` | Phase 4 ([`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | Control Opacity Micromap (`VK_KHR_opacity_micromap` / `VK_EXT_opacity_micromap`) baking for alpha-cutout BLAS submeshes alongside Phase 2B dynamic path tracing and opt-in AI denoiser controls. |
| `--vdb-cache-mb <MB>` | Phase 5 ([`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14)) | Configure the CPU/GPU LRU frame-cache budget for `VdbSequenceCache` during sparse OpenVDB/NanoVDB sequence playback. |

### `[TO-DO]` Planned Viewport Hotkeys

- **Interactive 3D Transform Gizmos (Phase 2 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11)):**
  - `W` (Translate), `E` (Rotate), `R` (Scale) complementing implemented `Q` (Select), `Ctrl` snap hold/toggle, and Local/World & Pivot toggles over the unified `CommandHistory`.
- **Keyframe Animation Authoring (Phase 2 — [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13)):**
  - `S` / `K` (Set Keyframe for selected prim TRS + visibility), `Shift+W` / `Shift+E` / `Shift+R` (channel-specific keying), `,` / `.` (Jump Previous / Next Keyframe), and `Del` (Delete selected timeline keys).
- **Sub-Object Mesh Editing (Phase 5 — [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):**
  - `1` / `2` / `3` / `4` (Object / Vertex / Edge / Face modes) and `B` (Soft Selection falloff toggle), staged as Phase 5A (topology-preserving Vertex/Edge/Face TRS + soft selection) first, followed by optional Phase 5B (half-edge topology-mutating Extrude/Bevel/Delete/Weld).

### `[TO-DO]` Planned Workspace Panels & Dear ImGui Docking Question

- **Planned Panels:** **Phase 2B/4 Dynamic Path-Tracing & AI Denoiser Controls** ([`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37); Phase 1/2A [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36) controls already ship in Section 4 of `Lumen GI Controls`), **AOV Viewer / Split-Compare & OpenEXR Export Dialog** ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)), **Transform / Material / Light Inspector & USD Layer Diff Modal** ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)), **Expandable Timeline Keyframe Strip & Dope-Sheet / Curve Editor** ([`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13)), **Native AI Agent Workspace (`src/ui/agent_panel.{hpp,cpp}`)** ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)), **`Stylized Look-Dev` Panel (`--ui-panels style`)** ([`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)), and **Asset / Animation / VFX Creator Panel** ([`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)).
- **Open Workspace RFC (`v1.93.1` Floating vs. `v1.93.1-docking`):** Adding 4–5 new authoring panels alongside the 6 existing floating windows motivates evaluating a CPM pin update from non-docking Dear ImGui `v1.93.1` to **`v1.93.1-docking`** (vs. retaining floating windows with a tabbed inspector drawer); see [`docs/roadmap.md`](roadmap.md).
