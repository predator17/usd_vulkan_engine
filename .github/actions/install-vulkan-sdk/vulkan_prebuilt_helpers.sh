# helper functions for downloading/installing platform-specific Vulkan SDKs
# originally meant for use from GitHub Actions
#   see: https://github.com/humbletim/install-vulkan-sdk
# -- humbletim 2022.02
# Hardened for usd_vulkan_engine with fail-closed SHA-256 verification before
# extraction or privileged (`sudo`) installer execution.

# example of running manually:
# $ . vulkan_prebuilt_helpers.sh
# $ VULKAN_SDK_VERSION=1.4.370.0 download_vulkan_installer linux
# $ VULKAN_SDK=$PWD/VULKAN_SDK unpack_vulkan_installer linux

function _os_filename() {
  case "$1" in
    mac) echo vulkan_sdk.zip ;;
    linux) echo vulkan_sdk.tar.gz ;;
    windows) echo vulkan_sdk.exe ;;
    *) echo "unknown $1" >&2 ; return 9 ;;
  esac
}

function _expected_vulkan_sha256() {
  local version="$1"
  local os="$2"
  if [[ -n "${VULKAN_SDK_SHA256:-}" ]] ; then
    local override
    override=$(printf '%s' "${VULKAN_SDK_SHA256}" | tr 'A-F' 'a-f' | tr -d '[:space:]')
    if [[ ! "$override" =~ ^[0-9a-f]{64}$ ]] ; then
      echo "ERROR: VULKAN_SDK_SHA256 is not a valid 64-char hex SHA-256 digest: '${VULKAN_SDK_SHA256}'" >&2
      return 33
    fi
    echo "$override"
    return 0
  fi

  # Verified against official LunarG checksum endpoints:
  #   https://sdk.lunarg.com/sdk/sha/1.4.370.0/windows/vulkansdk-windows-X64-1.4.370.0.exe.txt
  #   https://sdk.lunarg.com/sdk/sha/1.4.370.0/mac/vulkansdk-macos-1.4.370.0.zip.txt
  #   https://sdk.lunarg.com/sdk/sha/1.4.370.0/linux/vulkansdk-linux-x86_64-1.4.370.0.tar.xz.txt
  case "${version}:${os}" in
    1.4.370.0:windows)
      echo "05b984f7279c82b5e4cee9db326ade1f759230fa07a37f5f1f486f158f3a4102"
      ;;
    1.4.370.0:mac)
      echo "9129b49478ec1712354b67b48bc862875cde6616eb8477a994c41b3d8aac8348"
      ;;
    1.4.370.0:linux)
      echo "bb620dd5874ca198e07aebaff9a5824af6dc15074927dc93c43dc525bf42fdc4"
      ;;
    *)
      echo "ERROR: no pinned SHA-256 hash configured for Vulkan SDK ${version} (${os}); refusing unverified installer." >&2
      echo "       Update pinned hashes in vulkan_prebuilt_helpers.sh or set VULKAN_SDK_SHA256 explicitly." >&2
      return 33
      ;;
  esac
}

function _compute_sha256() {
  local file="$1"
  if command -v sha256sum >/dev/null 2>&1 ; then
    sha256sum "$file" | awk '{print $1}' | tr 'A-F' 'a-f' | tr -d '\r'
  elif command -v shasum >/dev/null 2>&1 ; then
    shasum -a 256 "$file" | awk '{print $1}' | tr 'A-F' 'a-f' | tr -d '\r'
  elif command -v python3 >/dev/null 2>&1 ; then
    python3 -c 'import hashlib, sys; h = hashlib.sha256()
with open(sys.argv[1], "rb") as f:
    for chunk in iter(lambda: f.read(1048576), b""):
        h.update(chunk)
print(h.hexdigest())' "$file" | tr -d '\r'
  elif command -v python >/dev/null 2>&1 ; then
    python -c 'import hashlib, sys; h = hashlib.sha256()
with open(sys.argv[1], "rb") as f:
    for chunk in iter(lambda: f.read(1048576), b""):
        h.update(chunk)
print(h.hexdigest())' "$file" | tr -d '\r'
  else
    echo "ERROR: no SHA-256 tool found (checked sha256sum, shasum, python3, python)" >&2
    return 35
  fi
}

function verify_vulkan_installer() {
  local os="$1"
  local file="$2"
  if [[ ! -f "$file" ]] ; then
    echo "ERROR: Vulkan SDK installer file not found for SHA-256 verification: $file" >&2
    return 34
  fi
  local expected
  expected=$(_expected_vulkan_sha256 "${VULKAN_SDK_VERSION}" "$os") || return $?
  local actual
  actual=$(_compute_sha256 "$file") || return $?
  if [[ ! "$actual" =~ ^[0-9a-f]{64}$ ]] ; then
    echo "ERROR: invalid SHA-256 digest computed for $file: '$actual'" >&2
    return 34
  fi
  if [[ "$actual" != "$expected" ]] ; then
    echo "ERROR: SHA-256 mismatch for Vulkan SDK ${VULKAN_SDK_VERSION} (${os}) file '$file'!" >&2
    echo "  expected: $expected" >&2
    echo "  actual:   $actual" >&2
    return 34
  fi
  echo "Verified SHA-256 ($actual) for Vulkan SDK ${VULKAN_SDK_VERSION} (${os}): $file" >&2
}

function download_vulkan_installer() {
  local os="$1"
  local filename
  filename=$(_os_filename "$os") || exit $?
  local url="https://sdk.lunarg.com/sdk/download/$VULKAN_SDK_VERSION/$os/$filename?Human=true"
  echo "_download_os_installer $os $filename $url" >&2
  # Validate that a pinned SHA-256 exists before downloading.
  _expected_vulkan_sha256 "${VULKAN_SDK_VERSION}" "$os" >/dev/null || exit 33
  if [[ -f "$filename" ]] ; then
    echo "using cached: $filename" >&2
    if ! verify_vulkan_installer "$os" "$filename" ; then
      echo "Cached installer '$filename' failed SHA-256 verification; removing and re-downloading." >&2
      rm -f "$filename"
    fi
  fi
  if [[ ! -f "$filename" ]] ; then
    curl --fail-with-body -s -L -o "${filename}.tmp" "$url" || { echo "curl failed with error code: $?" >&2 ; curl -s -L --head "$url" >&2 ; rm -f "${filename}.tmp" ; exit 32 ; }
    test -f "${filename}.tmp"
    if ! verify_vulkan_installer "$os" "${filename}.tmp" ; then
      rm -f "${filename}.tmp"
      exit 34
    fi
    mv -v "${filename}.tmp" "${filename}"
  fi
  ls -lh "$filename" >&2
}

function unpack_vulkan_installer() {
  local os="$1"
  local filename
  filename=$(_os_filename "$os") || exit $?
  test -f "$filename"
  # Fail closed before extraction or sudo execution (defense-in-depth).
  verify_vulkan_installer "$os" "$filename" || exit 34
  install_"${os}"
}

function install_linux() {
  test -d "$VULKAN_SDK" && test -f vulkan_sdk.tar.gz
  echo "extract just the SDK's prebuilt binaries ($VULKAN_SDK_VERSION/x86_64) from vulkan_sdk.tar.gz into $VULKAN_SDK" >&2
  tar -C "$VULKAN_SDK" --strip-components 2 -xf vulkan_sdk.tar.gz "$VULKAN_SDK_VERSION/x86_64"
}

function install_windows() {
  test -d "$VULKAN_SDK" && test -f vulkan_sdk.exe
  7z x vulkan_sdk.exe -aoa -o"$VULKAN_SDK"
}

function install_mac() {
  test -d "$VULKAN_SDK" && test -f vulkan_sdk.zip
  unzip vulkan_sdk.zip
  local InstallVulkan
  if [[ -d "InstallVulkan-${VULKAN_SDK_VERSION}.app/Contents" ]] ; then
    InstallVulkan="InstallVulkan-${VULKAN_SDK_VERSION}"
  elif [[ -d "vulkansdk-macOS-${VULKAN_SDK_VERSION}.app/Contents" ]] ; then
    InstallVulkan="vulkansdk-macOS-${VULKAN_SDK_VERSION}"
  elif [[ -d "InstallVulkan.app/Contents" ]] ; then
    InstallVulkan="InstallVulkan"
  else
    echo "expecting ..vulkan.app/Contents folder (perhaps lunarg changed the archive layout again?): vulkan_sdk.zip" >&2
    echo "file vulkan_sdk.zip" >&2
    file vulkan_sdk.zip
    echo "unzip -t vulkan_sdk.zip" >&2
    unzip -t vulkan_sdk.zip
    exit 7
  fi
  echo "recognized zip layout 'vulkan_sdk.zip' ${InstallVulkan}.app/Contents" >&2
  local sdk_temp="${VULKAN_SDK}.tmp"
  sudo "${InstallVulkan}.app/Contents/MacOS/${InstallVulkan}" --root "$sdk_temp" --accept-licenses --default-answer --confirm-command install
  du -hs "$sdk_temp"
  test -d "$sdk_temp/macOS" || { echo "unrecognized dmg folder layout: $sdk_temp" >&2 ; ls -l "$sdk_temp" >&2 ; exit 10 ; }
  cp -r "$sdk_temp/macOS/"* "$VULKAN_SDK/"
  if [[ -d "${InstallVulkan}.app/Contents" ]] ; then
    sudo rm -rf "$sdk_temp"
    rm -rf "${InstallVulkan}.app"
  fi
}
