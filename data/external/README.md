# Tier-2 External USD / OpenPBR / MaterialX / GI Test Datasets

This directory holds **gitignored Tier-2 industry datasets** downloaded on demand via [`scripts/download_usd_test_assets.sh`](../../scripts/download_usd_test_assets.sh). Only `README.md` and `manifest.sha256` are tracked in Git.

## Quick Start

```bash
# List available datasets, tiers, licenses, and install status
./scripts/download_usd_test_assets.sh --list

# Dry-run the CI-safe permissive minimal tier (~200 MB)
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download minimal tier (usd-wg/assets, MaterialX v1.39.6 resources, OpenPBR v1.1.2 spec)
./scripts/download_usd_test_assets.sh --tier minimal

# Download standard look-dev + GI tier (+ OpenPBR Shader Playground, 4004 Moore Lane, Intel Sponza)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against manifest.sha256 and pinned git commits/tags
./scripts/download_usd_test_assets.sh --verify
```

## Drop-In Cache for Web / EULA-Gated Portals

Some upstream datasets (Pixar OpenUSD sample packs, Intel Sponza Atrium 2.0, Disney Moana Island USD, Amazon Lumberyard Bistro, NVIDIA Omniverse Sample Scenes) are distributed behind browser click-through EULAs or dynamic CDN portals. To install them cleanly:

1. Download the official archive from the URL printed by `--list` or `--dry-run`.
2. Place the `.zip` / `.tar.gz` archive into `data/downloads/` (gitignored).
3. Run `./scripts/download_usd_test_assets.sh --dataset <name> [--accept-pixar-eula|--accept-aswf-license]`.
4. The script validates the file (rejecting accidental HTML error pages), verifies any matching digest in `data/external/manifest.sha256`, extracts into `data/external/<name>/`, writes an `.installed_manifest` stamp, and updates the local gitignored `data/external/LICENSES_SUMMARY.md`.

See [`docs/usd_test_datasets.md`](../../docs/usd_test_datasets.md) for the complete dataset catalog, licenses, VRAM notes, and Tier-1/Tier-2 verification matrix.

## ASWF ALab (`v2.3.0` / `v2.2.0` Non-3DGS) External Setup & Tailoring

Production **ASWF DPEL ALab** archives (`101 GiB` compressed → `99 GiB` pristine `alab_full/` + `11 GiB` Stage A `alab_techvars/`, with all 3D Gaussian Splatting files excluded) should be stored **externally** (e.g., `/path/to/alab` via `$ALAB_STORAGE_DIR`) and linked into the workspace via a **gitignored symlink** (`data/external/alab`, explicitly excluded in `.gitignore` along with `data/external/alab/`, `*.zip`, `*.tar.gz`, `*.tgz`, `*.tar.xz`):

```bash
# Link external ALab storage into the workspace (gitignored — never committed)
export ALAB_STORAGE_DIR=/path/to/alab
ln -sfn "$ALAB_STORAGE_DIR" data/external/alab

# Tailor pristine Stage B (alab_full: 99 GiB 4K EXR + 23 GiB baked_procedurals)
# into a 2.69 GiB tex disk / 2.57 GiB active tex VRAM real-time GPU assembly
# (--tier hero defaults to --curve-budget 850000 and --lookdev-screens; pass --no-lookdev-screens to disable)
python3 tools/alab_tailor/tailor_alab.py \
  --source data/external/alab/alab_full \
  --output data/external/alab/alab_tailored \
  --tier hero --curve-budget 850000
```

[`tools/alab_tailor/tailor_alab.py`](../../tools/alab_tailor/tailor_alab.py) automatically compiles the zero-dependency C++20 block compressor ([`tools/alab_tailor/bc_encode.cpp`](../../tools/alab_tailor/bc_encode.cpp) → `usd_vk_bc_encode_<hash>.so` via `g++` on Linux or `.dll` via MSVC `cl.exe` on Windows in `tempfile.gettempdir()`) to convert all `6,854` OpenEXR textures into validated hardware **BC7 / BC4 / BC6H DDS DX10** (`5,775/5,775` validated DDS, `0/1,083` NaN IORs, `2048px` promoted foreground props, ACEScg → Linear Rec.709 color conversion, and normal UV-gutter repair) and adaptively decimates the 12 animated fur/hair/cloth `UsdGeomBasisCurves` prims (`23 GiB → 590.9 MiB`, `843.4K` segments/frame across frames `1004..1057` with `stride=1` seamless knit & tail) without modifying the pristine source tree.

Because public ALab omits private RenderMan Glimpse `lightMap` / emissive shaders on the oscilloscope and portable TV screens, `--lookdev-screens` (default ON; disable with `--no-lookdev-screens`) authors strictly non-destructive external screen overrides inside `alab_tailored/` (`electronics_oscilloscope01` glowing green phosphor wireframe + `electronics_portable_tv01` `"ANIMAL LOGIC COLOUR"` test card behind glossy glass).

Generated tailored entry points inside `data/external/alab/alab_tailored/ALab/`:
- `entry_tailored_realtime.usda` — Complete production scene (300+ assets, BC7/BC4/BC6H maps, 28 cameras, 53 lights, **+ all 12 tailored animated fur/cloth curves**).
- `entry_tailored_no_fur.usda` — Clean A/B baseline without `baked_procedurals`.

See [`docs/usd_test_datasets.md`](../../docs/usd_test_datasets.md#6-production-stress-test-aswf-alab-tailoring-pipeline) for exact package inventory, tailoring options, launch commands, and reference GPU benchmarks.
