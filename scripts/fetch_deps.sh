#!/usr/bin/env bash
# Fetch upstream doomgeneric and Freedoom Phase 1 IWAD without vendoring them in git.
set -euo pipefail

repo_root="$(cd "$(dirname "$0")/.." && pwd)"
doomgeneric_dir="${repo_root}/third_party/doomgeneric"
wads_dir="${repo_root}/wads"
freedoom_version="0.13.0"
freedoom_url="https://github.com/freedoom/freedoom/releases/download/v${freedoom_version}/freedoom-${freedoom_version}.zip"
freedoom_wad="${wads_dir}/freedoom1.wad"

mkdir -p "${repo_root}/third_party" "${wads_dir}"

if [ -d "${doomgeneric_dir}/.git" ]; then
    echo "[deps] doomgeneric already present at ${doomgeneric_dir}"
else
    echo "[deps] Cloning ozkl/doomgeneric (shallow)..."
    git clone --depth 1 https://github.com/ozkl/doomgeneric.git "${doomgeneric_dir}"
fi

if [ -f "${freedoom_wad}" ]; then
    echo "[deps] freedoom1.wad already present at ${freedoom_wad}"
else
    tmp_dir="$(mktemp -d)"
    trap 'rm -rf "${tmp_dir}"' EXIT
    echo "[deps] Downloading Freedoom v${freedoom_version}..."
    curl -fSL "${freedoom_url}" -o "${tmp_dir}/freedoom.zip"
    echo "[deps] Archive contents (matching freedoom1.wad):"
    unzip -l "${tmp_dir}/freedoom.zip" | grep "freedoom1.wad"
    wad_entry="$(unzip -Z1 "${tmp_dir}/freedoom.zip" | grep '/freedoom1.wad$' | head -n 1)"
    if [ -z "${wad_entry}" ]; then
        echo "[deps] ERROR: freedoom1.wad not found inside archive" >&2
        exit 1
    fi
    unzip -j -o "${tmp_dir}/freedoom.zip" "${wad_entry}" -d "${wads_dir}"
    echo "[deps] Extracted ${freedoom_wad}"
fi

echo "[deps] Ready."
