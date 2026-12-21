# Tier-2 External USD / OpenPBR / MaterialX / GI Test Datasets

This directory holds **gitignored Tier-2 industry datasets** downloaded on demand via [`scripts/download_usd_test_assets.sh`](../../scripts/download_usd_test_assets.sh). Only `.gitkeep`, `README.md`, and `manifest.sha256` are tracked in Git.

## Quick Start

```bash
# List available datasets, tiers, licenses, and install status
./scripts/download_usd_test_assets.sh --list

# Dry-run the CI-safe permissive minimal tier (~200 MB)
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download minimal tier (usd-wg/assets, MaterialX v1.39.6 resources, OpenPBR v1.1.2 spec)
./scripts/download_usd_test_assets.sh --tier minimal

# Download RTX 3080 standard tier (+ OpenPBR Shader Playground, 4004 Moore Lane, Intel Sponza)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against manifest.sha256 and pinned git commits/tags
./scripts/download_usd_test_assets.sh --verify
```

## Drop-In Cache for Web / EULA-Gated Portals

Some upstream datasets (Pixar OpenUSD sample packs, Intel Sponza Atrium 2.0, Disney Moana Island USD, Amazon Lumberyard Bistro, NVIDIA Omniverse Sample Scenes) are distributed behind browser click-through EULAs or dynamic CDN portals. To install them cleanly:

1. Download the official archive from the URL printed by `--list` or `--dry-run`.
2. Place the `.zip` / `.tar.gz` archive into `data/downloads/` (gitignored).
3. Run `./scripts/download_usd_test_assets.sh --dataset <name> [--accept-pixar-eula|--accept-aswf-license]`.
4. The script validates the file (rejecting accidental HTML error pages), verifies any matching digest in `data/external/manifest.sha256`, extracts into `data/external/<name>/`, writes an `.installed_manifest` stamp, and updates `data/external/LICENSES_SUMMARY.md`.

See [`doc/USD_TEST_DATASETS.md`](../../doc/USD_TEST_DATASETS.md) for the complete dataset catalog, licenses, RTX 3080 VRAM notes, and Tier-1/Tier-2 verification matrix.
