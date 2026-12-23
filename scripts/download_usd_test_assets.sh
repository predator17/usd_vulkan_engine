#!/usr/bin/env bash
#==============================================================================
# download_usd_test_assets.sh
# Tiered downloader & verifier for Tier-2 USD / OpenPBR / MaterialX / GI datasets
#==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DEST_DIR="${REPO_ROOT}/data/external"
DOWNLOADS_DIR="${REPO_ROOT}/data/downloads"
MANIFEST_FILE="${DEST_DIR}/manifest.sha256"

# Live-verified Git pins (2026-12-21)
USD_WG_ASSETS_COMMIT="091bb5c6f8eb665ad4cf9d6c10025cecc07eda88"
MATERIALX_TAG="v1.39.6"
OPENPBR_TAG="v1.1.2"
OPENPBR_PLAYGROUND_TAG="v1.1"
ALAB_TAG="v2.3.0"
CALDERA_TAG="v1.0.1"
GLTF_SAMPLES_COMMIT="6927e3f720516e33929f0361d564a2c075f4b3d2"

# Upstream URLs
URL_USD_WG_ASSETS="https://github.com/usd-wg/assets.git"
URL_MATERIALX="https://github.com/AcademySoftwareFoundation/MaterialX.git"
URL_OPENPBR="https://github.com/AcademySoftwareFoundation/OpenPBR.git"
URL_OPENPBR_PLAYGROUND_GIT="https://github.com/DigitalProductionExampleLibrary/OpenPBRShaderPlayground.git"
URL_OPENPBR_PLAYGROUND_PORTAL="https://dpel.aswf.io/openpbr-shader-playground/"
URL_MOORE_LANE_PORTAL="https://dpel.aswf.io/4004-moore-lane/"
URL_MOORE_LANE_ARCHIVE="https://dpel-assets.aswf.io/4004-moore-lane/4004_Moore_Lane_v1.2.0.zip"
URL_INTEL_SPONZA_PORTAL="https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html"
URL_ALAB_GIT="https://github.com/DigitalProductionExampleLibrary/ALab.git"
URL_ALAB_PORTAL="https://dpel.aswf.io/alab/"
URL_PIXAR_PORTAL="https://openusd.org/release/downloads.html"
URL_CALDERA_GIT="https://github.com/Activision/caldera.git"
URL_GLTF_SAMPLES_GIT="https://github.com/KhronosGroup/glTF-Sample-Assets.git"

# CLI state
TIER=""
DATASETS=()
WITH_SPONZA_ADDONS=0
WITH_ALAB_TEXTURES=0
ACCEPT_ASWF_LICENSE=0
ACCEPT_PIXAR_EULA=0
ACCEPT_NONCOMMERCIAL=0
LIST_ONLY=0
VERIFY_ONLY=0
DRY_RUN=0
CLEAN_ARCHIVES=0
NO_PROXY_FLAG=0

# Colors (disabled when non-TTY)
if [ -t 1 ]; then
    C_BOLD=$'\033[1m'
    C_GREEN=$'\033[32m'
    C_YELLOW=$'\033[33m'
    C_RED=$'\033[31m'
    C_CYAN=$'\033[36m'
    C_RESET=$'\033[0m'
else
    C_BOLD="" C_GREEN="" C_YELLOW="" C_RED="" C_CYAN="" C_RESET=""
fi

log_info()  { printf '%s[INFO]%s %s\n'  "$C_CYAN"   "$C_RESET" "$*"; }
log_ok()    { printf '%s[OK]%s   %s\n'  "$C_GREEN"  "$C_RESET" "$*"; }
log_warn()  { printf '%s[WARN]%s %s\n'  "$C_YELLOW" "$C_RESET" "$*" >&2; }
log_err()   { printf '%s[ERR]%s  %s\n'  "$C_RED"    "$C_RESET" "$*" >&2; }

usage() {
    cat << 'EOF'
Usage: ./scripts/download_usd_test_assets.sh [OPTIONS]

Download and verify Tier-2 industry USD / OpenPBR / MaterialX / GI test datasets
into data/external/ (gitignored).

Pack Selection:
  --tier <minimal|standard|full>   Download a predefined tier (default: minimal)
  --dataset <name>                 Download a single named dataset (repeatable):
                                     usd-wg-assets, materialx-resources, openpbr-spec,
                                     openpbr-playground, moore-lane, intel-sponza,
                                     alab, pixar-samples, caldera, gltf-pbr-samples
  --with-sponza-addons             Include Sponza Curtains, Ivy, Trees, Candles (~6.9 GB)
  --with-alab-textures             Include ALab Stage B 4K Texture Pack + Procedurals (~99 GiB alab_full/)

License & EULA Gates (required for restricted datasets):
  --accept-aswf-license            Acknowledge ASWF Digital Assets License v1.1
  --accept-pixar-eula              Acknowledge Pixar USD Asset EULA (non-commercial eval)
  --accept-noncommercial           Acknowledge Activision Non-Commercial License (Caldera)

Operations & Network:
  --list                           Print catalog with sizes, tiers, licenses, install status
  --verify                         Verify SHA256 checksums & pinned git refs of installed assets
  --dry-run                        Print actions, URLs, and disk space required without downloading
  --clean-archives                 Delete cached zip/tar archives after verified extraction
  --dest <dir>                     Override destination (default: <repo>/data/external)
  --no-proxy                       Force direct connection (bypass proxy auto-detection)
  -h, --help                       Show this help message
EOF
}

#------------------------------------------------------------------------------
# Proxy handling (aligned with setup_usd.sh & download_dependencies.sh)
# Honors --no-proxy and explicit HTTP_PROXY="" / inherited env vars; when unset,
# verifies direct connectivity first before probing localhost proxy fallback.
#------------------------------------------------------------------------------
configure_proxy() {
    if [ "$NO_PROXY_FLAG" -eq 1 ]; then
        unset HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy || true
        log_info "Proxy disabled (--no-proxy): using direct connection."
        return 0
    fi

    if [ -n "${HTTP_PROXY+x}" ] || [ -n "${HTTPS_PROXY+x}" ] || [ -n "${http_proxy+x}" ] || [ -n "${https_proxy+x}" ]; then
        local inherited="${HTTPS_PROXY:-${HTTP_PROXY:-${https_proxy:-${http_proxy:-}}}}"
        if [ -z "$inherited" ]; then
            unset HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy || true
            log_info "Proxy explicitly cleared via empty HTTP_PROXY/HTTPS_PROXY: using direct connection."
        else
            log_info "Using inherited proxy environment (HTTP_PROXY=${HTTP_PROXY:-<unset>}, HTTPS_PROXY=${HTTPS_PROXY:-<unset>})."
        fi
        return 0
    fi

    # Neither HTTP_PROXY nor HTTPS_PROXY is set: test direct connectivity first!
    if curl --noproxy '*' --silent --head --max-time 5 https://github.com >/dev/null 2>&1; then
        log_info "Direct GitHub connectivity verified; using direct connection."
        return 0
    fi

    # Direct probe failed; fall back to local proxy probing only if reachable.
    local local_port=8118
    if grep -qi "microsoft" /proc/version 2>/dev/null; then
        local_port=10808
    fi
    local candidate="http://127.0.0.1:${local_port}"
    if curl --proxy "$candidate" --silent --head --max-time 5 https://github.com >/dev/null 2>&1; then
        export HTTP_PROXY="$candidate"
        export HTTPS_PROXY="$candidate"
        export ALL_PROXY="$candidate"
        log_info "Direct probe failed; auto-fallback to listening local proxy at ${candidate}."
    else
        log_info "No proxy configured and no local proxy detected; using direct connection."
    fi
}

#------------------------------------------------------------------------------
# Dataset metadata helpers
#------------------------------------------------------------------------------
ALL_DATASETS=(
    usd-wg-assets
    materialx-resources
    openpbr-spec
    openpbr-playground
    moore-lane
    intel-sponza
    alab
    pixar-samples
    caldera
    gltf-pbr-samples
)

dataset_tier() {
    case "$1" in
        usd-wg-assets|materialx-resources|openpbr-spec) echo "minimal" ;;
        openpbr-playground|moore-lane|intel-sponza)     echo "standard" ;;
        alab|caldera|gltf-pbr-samples)                  echo "full" ;;
        pixar-samples)                                  echo "optional" ;;
        *) return 1 ;;
    esac
}

dataset_size_mb() {
    case "$1" in
        usd-wg-assets)       echo 150 ;;
        materialx-resources) echo 35 ;;
        openpbr-spec)        echo 20 ;;
        openpbr-playground)  echo 1986 ;;
        moore-lane)          echo 7885 ;;
        intel-sponza)        if [ "$WITH_SPONZA_ADDONS" -eq 1 ]; then echo 10865; else echo 3800; fi ;;
        alab)                if [ "$WITH_ALAB_TEXTURES" -eq 1 ]; then echo 101376; else echo 11060; fi ;;
        pixar-samples)       echo 170 ;;
        caldera)             echo 4096 ;;
        gltf-pbr-samples)    echo 150 ;;
        *) echo 0 ;;
    esac
}

dataset_license() {
    case "$1" in
        usd-wg-assets)       echo "Apache-2.0 / CC BY 4.0" ;;
        materialx-resources) echo "Apache-2.0" ;;
        openpbr-spec)        echo "Apache-2.0" ;;
        openpbr-playground)  echo "ASWF Digital Assets License v1.1" ;;
        moore-lane)          echo "ASWF Digital Assets License v1.1" ;;
        intel-sponza)        echo "Intel Open Research Samples License" ;;
        alab)                echo "ASWF Digital Assets License v1.1" ;;
        pixar-samples)       echo "Pixar USD Asset EULA (Non-Commercial)" ;;
        caldera)             echo "Activision Non-Commercial License" ;;
        gltf-pbr-samples)    echo "CC0 / CC BY 4.0 / MIT" ;;
        *) echo "Unknown" ;;
    esac
}

dataset_source_url() {
    case "$1" in
        usd-wg-assets)       echo "${URL_USD_WG_ASSETS} @ ${USD_WG_ASSETS_COMMIT:0:12}" ;;
        materialx-resources) echo "${URL_MATERIALX} @ ${MATERIALX_TAG} (sparse)" ;;
        openpbr-spec)        echo "${URL_OPENPBR} @ ${OPENPBR_TAG}" ;;
        openpbr-playground)  echo "${URL_OPENPBR_PLAYGROUND_GIT} @ ${OPENPBR_PLAYGROUND_TAG} (${URL_OPENPBR_PLAYGROUND_PORTAL})" ;;
        moore-lane)          echo "${URL_MOORE_LANE_ARCHIVE} (${URL_MOORE_LANE_PORTAL})" ;;
        intel-sponza)        echo "${URL_INTEL_SPONZA_PORTAL} (drop-in cache)" ;;
        alab)                echo "${URL_ALAB_GIT} @ ${ALAB_TAG} (${URL_ALAB_PORTAL})" ;;
        pixar-samples)       echo "${URL_PIXAR_PORTAL} (drop-in cache)" ;;
        caldera)             echo "${URL_CALDERA_GIT} @ ${CALDERA_TAG}" ;;
        gltf-pbr-samples)    echo "${URL_GLTF_SAMPLES_GIT} @ ${GLTF_SAMPLES_COMMIT:0:12} (sparse)" ;;
        *) echo "" ;;
    esac
}

is_installed() {
    [ -f "${DEST_DIR}/$1/.installed_manifest" ]
}

print_catalog() {
    printf '%s%-21s %-9s %-9s %-10s %-37s %s%s\n' \
        "$C_BOLD" "DATASET" "TIER" "SIZE" "STATUS" "LICENSE" "SOURCE" "$C_RESET"
    printf '%s\n' "-------------------------------------------------------------------------------------------------------------------------------------"
    local ds tier mb size_str status lic url
    for ds in "${ALL_DATASETS[@]}"; do
        tier="$(dataset_tier "$ds")"
        mb="$(dataset_size_mb "$ds")"
        if [ "$mb" -ge 1024 ]; then
            size_str="$(awk "BEGIN { printf \"%.1f GB\", ${mb}/1024 }")"
        else
            size_str="${mb} MB"
        fi
        if is_installed "$ds"; then
            status="installed"
        else
            status="missing"
        fi
        lic="$(dataset_license "$ds")"
        url="$(dataset_source_url "$ds")"
        printf '%-21s %-9s %-9s %-10s %-37s %s\n' "$ds" "$tier" "$size_str" "$status" "$lic" "$url"
    done
    cat << 'EOF'

Manual Drop-In Benchmarks (download via official web portal into data/downloads/):
  - Amazon Lumberyard Bistro (CC BY 4.0, ~3.0 GB):  https://developer.nvidia.com/orca/amazon-lumberyard-bistro
  - Disney Moana Island USD (Disney Research, 15 GB): https://www.disneyanimation.com/resources/moana-island-scene/
  - NVIDIA Omniverse Sample Scenes (26-67 GB):      https://docs.omniverse.nvidia.com/usd/latest/usd_datasets/index.html
EOF
}

#------------------------------------------------------------------------------
# License gate checks
#------------------------------------------------------------------------------
check_license_gate() {
    local ds="$1"
    case "$ds" in
        openpbr-playground|moore-lane|alab)
            if [ "$ACCEPT_ASWF_LICENSE" -ne 1 ]; then
                log_err "Dataset '${ds}' is licensed under the ASWF Digital Assets License v1.1."
                log_err "Re-run with --accept-aswf-license after reviewing https://dpel.aswf.io/"
                return 1
            fi
            ;;
        pixar-samples)
            if [ "$ACCEPT_PIXAR_EULA" -ne 1 ]; then
                log_err "Dataset '${ds}' is licensed under the Pixar USD Asset EULA (non-commercial evaluation only)."
                log_err "Re-run with --accept-pixar-eula after reviewing ${URL_PIXAR_PORTAL}"
                return 1
            fi
            ;;
        caldera)
            if [ "$ACCEPT_NONCOMMERCIAL" -ne 1 ]; then
                log_err "Dataset '${ds}' is licensed under the Activision Non-Commercial Use License."
                log_err "Re-run with --accept-noncommercial after reviewing https://github.com/Activision/caldera"
                return 1
            fi
            ;;
    esac
    return 0
}

#------------------------------------------------------------------------------
# Disk space preflight
#------------------------------------------------------------------------------
preflight_disk_space() {
    local total_mb=0 ds mb
    for ds in "${DATASETS[@]}"; do
        if ! is_installed "$ds"; then
            mb="$(dataset_size_mb "$ds")"
            total_mb=$((total_mb + mb))
        fi
    done

    # Allow 2x headroom when extracting archives unless --clean-archives
    local required_mb=$((total_mb * 2))
    if [ "$CLEAN_ARCHIVES" -eq 1 ]; then
        required_mb=$((total_mb + total_mb / 2))
    fi
    local required_gb=$(((required_mb + 1023) / 1024))
    [ "$required_gb" -lt 1 ] && required_gb=1

    local probe_dir="$DEST_DIR"
    [ -d "$probe_dir" ] || probe_dir="$REPO_ROOT"
    local avail_gb
    avail_gb="$(df -Pk "$probe_dir" | awk 'NR==2 && $4 ~ /^[0-9]+$/ { printf "%d", int($4 / 1048576) }')"
    log_info "Disk preflight: estimated download ~${total_mb} MB (recommended headroom: ${required_gb} GB; available on target filesystem: ${avail_gb:-unknown} GB)."
    if [ -n "$avail_gb" ] && [ "$avail_gb" -lt "$required_gb" ]; then
        log_err "Insufficient disk space in ${probe_dir}: need at least ${required_gb} GB, only ${avail_gb} GB available."
        return 1
    fi
    return 0
}

#------------------------------------------------------------------------------
# Integrity helpers (portable SHA256 + magic bytes / HTML error rejection)
#------------------------------------------------------------------------------
compute_sha256() {
    local file="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$file" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$file" | awk '{print $1}'
    elif command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$file" | awk '{print $NF}'
    else
        log_err "No SHA-256 tool found (expected sha256sum, shasum, or openssl)."
        return 1
    fi
}
lookup_manifest_sha256() {
    local filename="$1"
    [ -f "$MANIFEST_FILE" ] || return 1
    awk -v f="$filename" '
        /^[[:space:]]*#/ || NF < 2 { next }
        $2 == f { print $1; exit 0 }
    ' "$MANIFEST_FILE"
}

verify_archive_file() {
    local archive_path="$1"
    local base_name
    base_name="$(basename "$archive_path")"

    if [ ! -f "$archive_path" ] || [ ! -s "$archive_path" ]; then
        log_err "Archive missing or empty: ${archive_path}"
        return 1
    fi

    # Reject HTML error/login pages masquerading as .zip / .tar.gz
    local head_bytes
    head_bytes="$(head -c 64 "$archive_path" 2>/dev/null | tr -dc '[:print:]' || true)"
    if echo "$head_bytes" | grep -qiE '<!doctype html|<html|access denied|<error>'; then
        log_err "File ${archive_path} appears to be an HTML/XML portal page rather than an archive."
        log_err "Download the archive via a browser and place it in ${DOWNLOADS_DIR}/."
        return 1
    fi

    # Verify archive structure for zip files
    if [[ "$base_name" == *.zip ]] && command -v unzip >/dev/null 2>&1; then
        if ! unzip -tq "$archive_path" >/dev/null 2>&1; then
            log_err "ZIP integrity check failed for ${archive_path}"
            return 1
        fi
    fi

    local expected actual
    actual="$(compute_sha256 "$archive_path")"
    expected="$(lookup_manifest_sha256 "$base_name" || true)"
    if [ -n "$expected" ]; then
        if [ "$actual" != "$expected" ]; then
            log_err "SHA-256 mismatch for ${base_name}!"
            log_err "  Expected: ${expected}"
            log_err "  Actual:   ${actual}"
            return 1
        fi
        log_ok "SHA-256 verified for ${base_name} (${actual:0:16}...)."
    else
        log_warn "No locked SHA-256 in manifest.sha256 for ${base_name} (actual: ${actual})."
    fi
    return 0
}

curl_resumable_download() {
    local url="$1"
    local dest_file="$2"
    local part_file="${dest_file}.part"

    if [ "$DRY_RUN" -eq 1 ]; then
        log_info "[DRY-RUN] curl --continue-at - -L '${url}' -o '${part_file}' && mv '${part_file}' '${dest_file}'"
        return 0
    fi

    mkdir -p "$(dirname "$dest_file")"
    local curl_args=(
        --fail --location --continue-at -
        --retry 5 --retry-delay 5 --retry-all-errors
        --connect-timeout 30 --progress-bar
    )
    if [ "$NO_PROXY_FLAG" -eq 1 ]; then
        curl_args+=(--noproxy '*')
    fi

    log_info "Downloading ${url} -> ${dest_file}"
    if curl "${curl_args[@]}" -o "$part_file" "$url"; then
        mv "$part_file" "$dest_file"
        return 0
    else
        log_warn "Direct download failed for ${url}."
        return 1
    fi
}

write_install_stamp() {
    local ds="$1"
    local ref="$2"
    local src="$3"
    local lic
    lic="$(dataset_license "$ds")"
    cat > "${DEST_DIR}/${ds}/.installed_manifest" << EOF
dataset=${ds}
ref=${ref}
source=${src}
license=${lic}
installed_utc=$(date -u +%Y-%m-%dT%H:%M:%SZ)
EOF
}

regenerate_licenses_summary() {
    [ "$DRY_RUN" -eq 1 ] && return 0
    mkdir -p "$DEST_DIR"
    local summary="${DEST_DIR}/LICENSES_SUMMARY.md"
    cat > "$summary" << EOF
# Installed Tier-2 External Datasets & License Attribution

*Auto-generated by \`scripts/download_usd_test_assets.sh\` on $(date -u +%Y-%m-%dT%H:%M:%SZ).*

| Dataset | Pinned Ref / Digest | License | Source | Installed (UTC) |
| --- | --- | --- | --- | --- |
EOF
    local stamp ds ref lic src ts
    for ds in "${ALL_DATASETS[@]}"; do
        stamp="${DEST_DIR}/${ds}/.installed_manifest"
        if [ -f "$stamp" ]; then
            ref="$(grep '^ref=' "$stamp" | cut -d= -f2-)"
            lic="$(grep '^license=' "$stamp" | cut -d= -f2-)"
            src="$(grep '^source=' "$stamp" | cut -d= -f2-)"
            ts="$(grep '^installed_utc=' "$stamp" | cut -d= -f2-)"
            printf '| `%s` | `%s` | %s | %s | %s |\n' "$ds" "$ref" "$lic" "$src" "$ts" >> "$summary"
        fi
    done
    log_ok "Updated ${summary}"
}

#------------------------------------------------------------------------------
# Git clone / sparse checkout helper
#------------------------------------------------------------------------------
install_git_dataset() {
    local ds="$1"
    local url="$2"
    local ref="$3"       # tag or full 40-char commit SHA
    local sparse_paths="$4" # space-separated paths or empty for full clone
    local target="${DEST_DIR}/${ds}"

    if is_installed "$ds"; then
        log_ok "Dataset '${ds}' already installed at ${target} (skipping)."
        return 0
    fi

    if [ "$DRY_RUN" -eq 1 ]; then
        if [ -n "$sparse_paths" ]; then
            log_info "[DRY-RUN] git sparse clone '${url}' (ref=${ref}, paths=[${sparse_paths}]) -> ${target}"
        else
            log_info "[DRY-RUN] git clone '${url}' (ref=${ref}) -> ${target}"
        fi
        return 0
    fi

    rm -rf "$target"
    mkdir -p "$(dirname "$target")"

    if [ -n "$sparse_paths" ]; then
        log_info "Sparse-cloning ${ds} (${ref}) from ${url}..."
        git clone --filter=blob:none --no-checkout --depth 1 "$url" "$target"
        git -C "$target" sparse-checkout init --cone
        # shellcheck disable=SC2086
        git -C "$target" sparse-checkout set $sparse_paths
        git -C "$target" fetch --depth 1 origin "$ref"
        git -C "$target" checkout FETCH_HEAD
    else
        log_info "Cloning ${ds} (${ref}) from ${url}..."
        git init "$target"
        git -C "$target" remote add origin "$url"
        git -C "$target" fetch --depth 1 origin "$ref"
        git -C "$target" checkout FETCH_HEAD
    fi

    if command -v git-lfs >/dev/null 2>&1 && [ -f "${target}/.gitattributes" ] && grep -q 'filter=lfs' "${target}/.gitattributes" 2>/dev/null; then
        log_info "Fetching Git LFS objects for ${ds}..."
        git -C "$target" lfs pull || log_warn "git lfs pull failed or skipped for ${ds}."
    fi

    local resolved_sha
    resolved_sha="$(git -C "$target" rev-parse HEAD)"
    write_install_stamp "$ds" "${ref} (${resolved_sha:0:12})" "$url"
    log_ok "Installed '${ds}' -> ${target} (HEAD=${resolved_sha:0:12})."
}

#------------------------------------------------------------------------------
# Archive / drop-in portal helper
#------------------------------------------------------------------------------
install_archive_or_dropin() {
    local ds="$1"
    local archive_name="$2"
    local direct_url="$3"    # empty if portal-only
    local portal_url="$4"
    local target="${DEST_DIR}/${ds}"
    local archive_path="${DOWNLOADS_DIR}/${archive_name}"

    if is_installed "$ds"; then
        log_ok "Dataset '${ds}' already installed at ${target} (skipping)."
        return 0
    fi

    if [ "$DRY_RUN" -eq 1 ]; then
        if [ -f "$archive_path" ]; then
            log_info "[DRY-RUN] Found cached archive ${archive_path}; would verify SHA-256 and extract -> ${target}"
        elif [ -n "$direct_url" ]; then
            log_info "[DRY-RUN] Download ${direct_url} -> ${archive_path}, verify SHA-256, extract -> ${target}"
        else
            log_info "[DRY-RUN] Portal-gated dataset '${ds}': download ${archive_name} from ${portal_url} into ${DOWNLOADS_DIR}/ and re-run."
        fi
        return 0
    fi

    mkdir -p "$DOWNLOADS_DIR"
    if [ ! -f "$archive_path" ]; then
        if [ -n "$direct_url" ]; then
            if ! curl_resumable_download "$direct_url" "$archive_path"; then
                log_err "Direct download failed for '${ds}'. Portal fallback: download ${archive_name} manually from:"
                log_err "  ${portal_url}"
                log_err "and drop it into ${archive_path}, then re-run this script."
                return 1
            fi
        else
            log_err "Dataset '${ds}' requires manual browser download (EULA / web portal):"
            log_err "  URL:          ${portal_url}"
            log_err "  Drop-in path: ${archive_path}"
            log_err "Place the archive there and re-run with --dataset ${ds}."
            return 1
        fi
    else
        log_info "Using cached drop-in archive: ${archive_path}"
    fi

    verify_archive_file "$archive_path"
    rm -rf "$target"
    mkdir -p "$target"

    log_info "Extracting ${archive_path} -> ${target}..."
    case "$archive_name" in
        *.zip)
            unzip -q "$archive_path" -d "$target"
            ;;
        *.tar.gz|*.tgz)
            tar -xzf "$archive_path" -C "$target"
            ;;
        *.tar.xz)
            tar -xJf "$archive_path" -C "$target"
            ;;
        *)
            log_err "Unsupported archive extension: ${archive_name}"
            return 1
            ;;
    esac

    local digest
    digest="$(compute_sha256 "$archive_path")"
    write_install_stamp "$ds" "sha256:${digest:0:16}" "${direct_url:-$portal_url}"
    log_ok "Installed '${ds}' -> ${target}."

    if [ "$CLEAN_ARCHIVES" -eq 1 ]; then
        rm -f "$archive_path"
        log_info "Removed cached archive (--clean-archives): ${archive_path}"
    fi
}

#------------------------------------------------------------------------------
# Per-dataset dispatch
#------------------------------------------------------------------------------
install_dataset() {
    local ds="$1"
    check_license_gate "$ds" || return 1

    case "$ds" in
        usd-wg-assets)
            # Note: git sparse-checkout --cone automatically includes top-level root files (e.g., LICENSE).
            install_git_dataset "$ds" "$URL_USD_WG_ASSETS" "$USD_WG_ASSETS_COMMIT" \
                "full_assets/StandardShaderBall full_assets/Teapot full_assets/OpenChessSet test_assets/schemaTests"
            ;;
        materialx-resources)
            # Note: git sparse-checkout --cone automatically includes top-level root files (e.g., LICENSE).
            install_git_dataset "$ds" "$URL_MATERIALX" "$MATERIALX_TAG" \
                "libraries resources/Materials/Examples resources/Geometry resources/Lights"
            ;;
        openpbr-spec)
            install_git_dataset "$ds" "$URL_OPENPBR" "$OPENPBR_TAG" ""
            ;;
        openpbr-playground)
            install_git_dataset "$ds" "$URL_OPENPBR_PLAYGROUND_GIT" "$OPENPBR_PLAYGROUND_TAG" ""
            ;;
        moore-lane)
            install_archive_or_dropin "$ds" "4004_Moore_Lane_v1.2.0.zip" "$URL_MOORE_LANE_ARCHIVE" "$URL_MOORE_LANE_PORTAL"
            ;;
        intel-sponza)
            install_archive_or_dropin "$ds" "main_sponza.zip" "" "$URL_INTEL_SPONZA_PORTAL"
            if [ "$WITH_SPONZA_ADDONS" -eq 1 ]; then
                log_info "Optional Sponza add-ons requested (--with-sponza-addons): place pkg_curtains.zip, pkg_ivy.zip, pkg_trees.zip, pkg_candles.zip in ${DOWNLOADS_DIR}/."
            fi
            ;;
        alab)
            install_git_dataset "$ds" "$URL_ALAB_GIT" "$ALAB_TAG" ""
            if [ "$WITH_ALAB_TEXTURES" -eq 1 ]; then
                log_info "Optional ALab 4K/UDIM textures requested (--with-alab-textures): see ${URL_ALAB_PORTAL} for texture pack download."
            fi
            ;;
        pixar-samples)
            install_archive_or_dropin "$ds" "Kitchen_set.zip" "" "$URL_PIXAR_PORTAL"
            ;;
        caldera)
            if ! command -v git-lfs >/dev/null 2>&1; then
                log_warn "git-lfs not found; Caldera USD binary assets require git-lfs."
            fi
            install_git_dataset "$ds" "$URL_CALDERA_GIT" "$CALDERA_TAG" ""
            ;;
        gltf-pbr-samples)
            install_git_dataset "$ds" "$URL_GLTF_SAMPLES_GIT" "$GLTF_SAMPLES_COMMIT" \
                "Models/DamagedHelmet Models/TransmissionTest Models/IridescenceLamp Models/SheenChair Models/ClearCoatTest Models/DragonAttenuation"
            ;;
        *)
            log_err "Unknown dataset: '${ds}'. Run with --list to see valid dataset names."
            return 1
            ;;
    esac
}

#------------------------------------------------------------------------------
# Verify installed datasets
#------------------------------------------------------------------------------
verify_installed() {
    local failures=0 checked=0 ds target
    log_info "Verifying installed datasets in ${DEST_DIR}..."
    for ds in "${ALL_DATASETS[@]}"; do
        target="${DEST_DIR}/${ds}"
        if [ -d "$target" ] && [ -f "${target}/.installed_manifest" ]; then
            checked=$((checked + 1))
            if [ -d "${target}/.git" ]; then
                local head_sha
                head_sha="$(git -C "$target" rev-parse HEAD 2>/dev/null || echo INVALID)"
                if [ "$head_sha" = "INVALID" ]; then
                    log_err "${ds}: corrupted git repository at ${target}"
                    failures=$((failures + 1))
                else
                    log_ok "${ds}: git HEAD=${head_sha:0:12} (valid)"
                fi
            else
                log_ok "${ds}: stamp present at ${target}/.installed_manifest"
            fi
        fi
    done

    # Also verify any cached archives in data/downloads against manifest.sha256
    if [ -d "$DOWNLOADS_DIR" ]; then
        local f
        for f in "${DOWNLOADS_DIR}"/*; do
            [ -f "$f" ] || continue
            [[ "$f" == *.part ]] && continue
            checked=$((checked + 1))
            if ! verify_archive_file "$f"; then
                failures=$((failures + 1))
            fi
        done
    fi

    if [ "$checked" -eq 0 ]; then
        log_info "No Tier-2 datasets or cached archives are installed yet (run with --tier minimal)."
        return 0
    fi
    if [ "$failures" -gt 0 ]; then
        log_err "Verification failed with ${failures} error(s)."
        return 1
    fi
    log_ok "All ${checked} installed dataset(s)/archive(s) passed verification."
    return 0
}

#------------------------------------------------------------------------------
# Argument parsing
#------------------------------------------------------------------------------
while [ $# -gt 0 ]; do
    case "$1" in
        --tier)
            [ $# -ge 2 ] || { log_err "--tier requires an argument (minimal|standard|full)"; exit 2; }
            TIER="$2"; shift 2 ;;
        --dataset)
            [ $# -ge 2 ] || { log_err "--dataset requires a dataset name"; exit 2; }
            DATASETS+=("$2"); shift 2 ;;
        --with-sponza-addons)   WITH_SPONZA_ADDONS=1; shift ;;
        --with-alab-textures)   WITH_ALAB_TEXTURES=1; shift ;;
        --accept-aswf-license)  ACCEPT_ASWF_LICENSE=1; shift ;;
        --accept-pixar-eula)    ACCEPT_PIXAR_EULA=1; shift ;;
        --accept-noncommercial) ACCEPT_NONCOMMERCIAL=1; shift ;;
        --list)                 LIST_ONLY=1; shift ;;
        --verify)               VERIFY_ONLY=1; shift ;;
        --dry-run)              DRY_RUN=1; shift ;;
        --clean-archives)       CLEAN_ARCHIVES=1; shift ;;
        --dest)
            [ $# -ge 2 ] || { log_err "--dest requires a directory path"; exit 2; }
            DEST_DIR="$2"; MANIFEST_FILE="${DEST_DIR}/manifest.sha256"; shift 2 ;;
        --no-proxy)             NO_PROXY_FLAG=1; shift ;;
        -h|--help)              usage; exit 0 ;;
        *)
            log_err "Unknown option: $1"
            usage
            exit 2 ;;
    esac
done

if [ "$LIST_ONLY" -eq 1 ]; then
    print_catalog
    exit 0
fi

if [ "$VERIFY_ONLY" -eq 1 ]; then
    verify_installed
    exit $?
fi

# Resolve tier -> dataset list if --dataset was not explicitly given
if [ "${#DATASETS[@]}" -eq 0 ]; then
    [ -z "$TIER" ] && TIER="minimal"
    case "$TIER" in
        minimal)
            DATASETS=(usd-wg-assets materialx-resources openpbr-spec)
            ;;
        standard)
            DATASETS=(usd-wg-assets materialx-resources openpbr-spec openpbr-playground moore-lane intel-sponza)
            [ "$ACCEPT_PIXAR_EULA" -eq 1 ] && DATASETS+=(pixar-samples)
            ;;
        full)
            DATASETS=(usd-wg-assets materialx-resources openpbr-spec openpbr-playground moore-lane intel-sponza alab caldera gltf-pbr-samples)
            [ "$ACCEPT_PIXAR_EULA" -eq 1 ] && DATASETS+=(pixar-samples)
            ;;
        *)
            log_err "Invalid --tier '${TIER}'. Expected: minimal, standard, or full."
            exit 2
            ;;
    esac
fi

configure_proxy
preflight_disk_space

FAILED_DATASETS=()
for ds in "${DATASETS[@]}"; do
    if ! install_dataset "$ds"; then
        FAILED_DATASETS+=("$ds")
    fi
done

regenerate_licenses_summary
if [ "${#FAILED_DATASETS[@]}" -gt 0 ]; then
    log_err "Failed to install ${#FAILED_DATASETS[@]} dataset(s): ${FAILED_DATASETS[*]}"
    exit 1
fi
if [ "$DRY_RUN" -eq 1 ]; then
    log_ok "Dry-run completed for ${#DATASETS[@]} dataset(s)."
else
    log_ok "Finished processing ${#DATASETS[@]} dataset(s) into ${DEST_DIR}."
fi
