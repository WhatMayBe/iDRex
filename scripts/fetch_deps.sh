#!/usr/bin/env bash
# Fetch upstream doomgeneric and freely distributable Doom-engine IWADs
# without vendoring them in git.
#
# Installed IWADs (all normalized to lowercase filenames in ./wads/):
#   - doom1.wad      Doom Shareware v1.9 (id Software, Debian non-free mirror)
#   - freedoom1.wad  Freedoom: Phase 1 (v0.13.0)
#   - freedoom2.wad  Freedoom: Phase 2 (v0.13.0)
#   - freedm.wad     FreeDM (v0.13.0)
#   - hacx.wad       Hacx 1.2 (freeware total conversion)
#
# Commercial id Software IWADs (doom.wad, doom2.wad, tnt.wad, plutonia.wad)
# cannot be downloaded automatically. Drop copies you own into
# ~/.local/share/idrex/wads/ and they appear automatically in `iDRex: Play…`.
set -euo pipefail

repo_root="$(cd "$(dirname "$0")/.." && pwd)"
doomgeneric_dir="${repo_root}/third_party/doomgeneric"
wads_dir="${repo_root}/wads"

freedoom_version="0.13.0"
freedoom_url="https://github.com/freedoom/freedoom/releases/download/v${freedoom_version}/freedoom-${freedoom_version}.zip"
freedm_url="https://github.com/freedoom/freedoom/releases/download/v${freedoom_version}/freedm-${freedoom_version}.zip"
doom1_url="https://deb.debian.org/debian/pool/non-free/d/doom-wad-shareware/doom-wad-shareware_1.9.fixed.orig.tar.gz"
hacx_url="https://drnostromo.com/hacx/files/hacx12.zip"

mkdir -p "${repo_root}/third_party" "${wads_dir}"

tmp_dir="$(mktemp -d)"
trap 'rm -rf "${tmp_dir}"' EXIT

extract_zip_wad() {
    local zip_path="$1"
    local match_lower="$2"
    local out_path="$3"
    local entry
    entry="$(unzip -Z1 "${zip_path}" | grep -iE "(^|/)${match_lower}$" | head -n 1 || true)"
    if [ -z "${entry}" ]; then
        echo "[deps] WARNING: ${match_lower} not found in ${zip_path}" >&2
        return 1
    fi
    unzip -p "${zip_path}" "${entry}" > "${out_path}"
    echo "[deps] Extracted ${out_path} (from ${entry})"
}

if [ -d "${doomgeneric_dir}/.git" ]; then
    echo "[deps] doomgeneric already present at ${doomgeneric_dir}"
else
    echo "[deps] Cloning ozkl/doomgeneric (shallow)..."
    git clone --depth 1 https://github.com/ozkl/doomgeneric.git "${doomgeneric_dir}"
fi

# 1. Freedoom: Phase 1 & Phase 2
if [ ! -f "${wads_dir}/freedoom1.wad" ] || [ ! -f "${wads_dir}/freedoom2.wad" ]; then
    echo "[deps] Downloading Freedoom v${freedoom_version}..."
    curl -fSL "${freedoom_url}" -o "${tmp_dir}/freedoom.zip"
    [ -f "${wads_dir}/freedoom1.wad" ] || extract_zip_wad "${tmp_dir}/freedoom.zip" "freedoom1.wad" "${wads_dir}/freedoom1.wad"
    [ -f "${wads_dir}/freedoom2.wad" ] || extract_zip_wad "${tmp_dir}/freedoom.zip" "freedoom2.wad" "${wads_dir}/freedoom2.wad"
else
    echo "[deps] freedoom1.wad and freedoom2.wad already present"
fi

# 2. FreeDM
if [ ! -f "${wads_dir}/freedm.wad" ]; then
    echo "[deps] Downloading FreeDM v${freedoom_version}..."
    curl -fSL "${freedm_url}" -o "${tmp_dir}/freedm.zip"
    extract_zip_wad "${tmp_dir}/freedm.zip" "freedm.wad" "${wads_dir}/freedm.wad"
else
    echo "[deps] freedm.wad already present"
fi

# 3. Doom Shareware v1.9 (id Software)
if [ ! -f "${wads_dir}/doom1.wad" ]; then
    echo "[deps] Downloading Doom Shareware v1.9..."
    curl -fSL "${doom1_url}" -o "${tmp_dir}/doom1.tar.gz"
    mkdir -p "${tmp_dir}/doom1"
    tar -xzf "${tmp_dir}/doom1.tar.gz" -C "${tmp_dir}/doom1"
    doom1_src="$(find "${tmp_dir}/doom1" -type f -iname 'doom1.wad' | head -n 1 || true)"
    if [ -z "${doom1_src}" ]; then
        echo "[deps] ERROR: doom1.wad not found inside tarball" >&2
        exit 1
    fi
    cp "${doom1_src}" "${wads_dir}/doom1.wad"
    echo "[deps] Extracted ${wads_dir}/doom1.wad"
else
    echo "[deps] doom1.wad already present"
fi

# 4. Hacx 1.2 (freeware)
if [ ! -f "${wads_dir}/hacx.wad" ]; then
    echo "[deps] Downloading Hacx 1.2..."
    curl -fSL "${hacx_url}" -o "${tmp_dir}/hacx12.zip"
    extract_zip_wad "${tmp_dir}/hacx12.zip" "hacx.wad" "${wads_dir}/hacx.wad"
else
    echo "[deps] hacx.wad already present"
fi

echo "[deps] Ready. Installed WADs:"
ls -lh "${wads_dir}"/*.wad
