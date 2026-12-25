#!/usr/bin/env bash
# Assemble a BuzzBridge-Linux-<version>.tar.gz release tarball from the
# output of build-linux-wine.sh. Designed to be called both from the CI
# release workflow and from a developer shell.
#
# Input:  dist-wine/BuzzBridge.vst3   (produced by build-linux-wine.sh)
# Output: dist-wine/BuzzBridge-Linux-<version>.tar.gz
#
# Prefer an explicit version or an exact release tag. Local development
# packages use the configured plugin version without a release asset URL.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
DIST_DIR="${REPO_ROOT}/dist-wine"
PLUGIN_FILE="${DIST_DIR}/BuzzBridge.vst3"

if [[ ! -f "${PLUGIN_FILE}" ]]; then
    echo "ERROR: ${PLUGIN_FILE} not found. Run scripts/build-linux-wine.sh first." >&2
    exit 1
fi

if [[ -n "${1:-}" ]]; then
    VERSION="$1"
else
    VERSION="$(git -C "${REPO_ROOT}" describe --tags --exact-match 2>/dev/null || true)"
    if [[ -z "${VERSION}" ]]; then
        VERSION=dev
        CACHE="${REPO_ROOT}/build-wine/CMakeCache.txt"
        if [[ -f "${CACHE}" ]]; then
            BUILD_VERSION="$(sed -n 's/^CMAKE_PROJECT_VERSION:STATIC=\([0-9]*\.[0-9]*\.[0-9]*\)\.0$/\1/p' "${CACHE}")"
            VERSION="dev${BUILD_VERSION:+-${BUILD_VERSION}}"
        fi
    fi
fi

PKG_NAME="BuzzBridge-Linux-${VERSION}"
STAGING="${DIST_DIR}/${PKG_NAME}"
TARBALL="${DIST_DIR}/${PKG_NAME}.tar.gz"

echo "[package-linux] version: ${VERSION}"
echo "[package-linux] staging: ${STAGING}"

rm -rf "${STAGING}" "${TARBALL}"
mkdir -p "${STAGING}"

cp "${PLUGIN_FILE}"                        "${STAGING}/BuzzBridge.vst3"
cp "${SCRIPT_DIR}/install-linux.sh"        "${STAGING}/installer.sh"
cp "${SCRIPT_DIR}/uninstall-linux.sh"      "${STAGING}/uninstall.sh"
chmod +x "${STAGING}/installer.sh" "${STAGING}/uninstall.sh"

# Substitute the machine database release-asset URL into installer.sh. Only
# valid for tagged releases (version starts with "v"); dev/ci tarballs get
# an empty URL so installer.sh shows a helpful manual-download message.
MDB_URL=""
if [[ "${VERSION}" =~ ^v[0-9] ]]; then
    MDB_URL="https://github.com/${GITHUB_REPOSITORY:-aleph-void/JeskolaBuzzVST}/releases/download/${VERSION}/mdb_machines.zip"
fi
# Substitute ONLY the assignment line (anchored on `MDB_URL="@MDB_URL@"`), not
# every occurrence. installer.sh also references the @MDB_URL@ token inside its
# "was this substituted?" guard; a global replace would clobber that too and
# make the guard always fire, breaking the machine-DB download on real releases.
# macOS sed needs the backup arg; GNU sed does not. Handle both.
if sed --version >/dev/null 2>&1; then
    sed -i "s|^MDB_URL=\"@MDB_URL@\"|MDB_URL=\"${MDB_URL}\"|" "${STAGING}/installer.sh"
else
    sed -i '' "s|^MDB_URL=\"@MDB_URL@\"|MDB_URL=\"${MDB_URL}\"|" "${STAGING}/installer.sh"
fi

cat > "${STAGING}/README.txt" <<EOF
BuzzBridge ${VERSION} — Linux (WINE + yabridge) build
=====================================================

This package contains a 32-bit Windows VST3 plugin that exposes Jeskola
Buzz machine DLLs to any VST3 host. On Linux, it is designed to run via
yabridge (https://github.com/robbert-vdh/yabridge), which bridges Windows
VST3 plugins into native Linux DAWs through WINE.

Requirements:
  - WINE (any recent version)
  - yabridge + yabridgectl

Install:
  ./installer.sh

Uninstall:
  ./uninstall.sh

See the project README at https://github.com/aleph-void/JeskolaBuzzVST for
more details on pointing BuzzBridge at your Jeskola Buzz machine directory
via the BUZZVST_GEAR_DIR environment variable.
EOF

tar -czf "${TARBALL}" -C "${DIST_DIR}" "${PKG_NAME}"
rm -rf "${STAGING}"

echo "[package-linux] tarball: ${TARBALL}"
