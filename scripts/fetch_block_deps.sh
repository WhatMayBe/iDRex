#!/usr/bin/env bash
# Fetch cJSON (MIT), used only by idrex-block, the Rex block plugin.
# Pinned to an exact commit so a moved tag can't change what gets compiled.
set -euo pipefail

repo_root="$(cd "$(dirname "$0")/.." && pwd)"
cjson_dir="${repo_root}/third_party/cJSON"
cjson_tag="v1.7.19"
cjson_commit="c859b25da02955fef659d658b8f324b5cde87be3"

if [ -d "${cjson_dir}/.git" ]; then
    echo "[deps] cJSON already present at ${cjson_dir}"
else
    echo "[deps] Cloning DaveGamble/cJSON ${cjson_tag} (shallow)..."
    git clone --depth 1 --branch "${cjson_tag}" https://github.com/DaveGamble/cJSON.git "${cjson_dir}"
fi
actual_cjson_commit="$(git -C "${cjson_dir}" rev-parse HEAD)"
if [ "${actual_cjson_commit}" != "${cjson_commit}" ]; then
    echo "[deps] ERROR: cJSON is at ${actual_cjson_commit}, expected ${cjson_commit}" >&2
    exit 1
fi
