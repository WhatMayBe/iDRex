#!/usr/bin/env bash
# Fetch the tested engine revision and verify the extracted game data. Never
# overwrite an existing checkout or a different copy of a bundled WAD.
set -euo pipefail
cd "$(dirname "$0")/.."

engine=third_party/doomgeneric
revision=e257a09527062bfb986b6e5e0780839b6cbd5b71
stage=""
trap 'if [ -n "$stage" ]; then rm -rf "$stage"; fi' EXIT

fetch_engine() {
    if [ ! -e "$engine" ] && [ ! -L "$engine" ]; then
        echo "[deps] Fetching doomgeneric $revision"
        mkdir -p third_party
        stage=$(mktemp -d third_party/.fetch.XXXXXX)
        git init -q "$stage/doomgeneric"
        git -C "$stage/doomgeneric" remote add origin https://github.com/ozkl/doomgeneric.git
        git -C "$stage/doomgeneric" fetch -q --depth 1 origin "$revision"
        git -C "$stage/doomgeneric" checkout -q --detach "$revision"
        mv "$stage/doomgeneric" "$engine"
        rmdir "$stage"
        stage=""
    fi

    if [ ! -e "$engine/.git" ] || [ ! -f "$engine/doomgeneric/doomgeneric.c" ] ||
       [ "$(git -C "$engine" rev-parse --verify HEAD)" != "$revision" ]; then
        echo "[deps] Expected doomgeneric $revision at $engine." >&2
        echo "[deps] Move your existing copy aside and rerun make to fetch the pinned version." >&2
        exit 1
    fi
}

wad_digest() {
    local file="$1" result
    if command -v sha256sum >/dev/null 2>&1; then
        result=$(sha256sum < "$file")
    else
        result=$(shasum -a 256 < "$file")
    fi
    printf '%s\n' "${result%% *}"
}

verify_wad() {
    local file="$1" expected="$2"
    if [ "$(wad_digest "$file")" != "$expected" ]; then
        echo "[deps] SHA-256 mismatch for $file. Check scripts/wads.sha256 or move the file aside to retry." >&2
        exit 1
    fi
}

# Select one member case-insensitively and stream it to the staging directory.
extract_wad() {
    local wad="$1" archive url entry
    local release=https://github.com/freedoom/freedoom/releases/download/v0.13.0
    case "$wad" in
        freedoom1.wad|freedoom2.wad) url="$release/freedoom-0.13.0.zip" ;;
        freedm.wad) url="$release/freedm-0.13.0.zip" ;;
        doom1.wad) url=https://deb.debian.org/debian/pool/non-free/d/doom-wad-shareware/doom-wad-shareware_1.9.fixed.orig.tar.gz ;;
        hacx.wad) url=https://drnostromo.com/hacx/files/hacx12.zip ;;
        *) echo "[deps] Unknown bundled file $wad" >&2; exit 1 ;;
    esac
    archive="$stage/${url##*/}"
    if [ ! -f "$archive" ]; then
        echo "[deps] Downloading ${url##*/}"
        curl -fsSL --retry 3 "$url" -o "$archive"
    fi
    case "$archive" in
        *.zip) unzip -Z1 "$archive" ;;
        *.tar.gz) tar -tzf "$archive" ;;
    esac > "$stage/members"
    entry=$(awk -F/ -v name="$wad" 'tolower($NF) == name { print; exit }' "$stage/members")
    if [ -z "$entry" ]; then
        echo "[deps] Could not find $wad in $archive" >&2
        exit 1
    fi
    case "$archive" in
        *.zip) unzip -p "$archive" "$entry" ;;
        *.tar.gz) tar -xOzf "$archive" "$entry" ;;
    esac > "$stage/$wad"
}

fetch_wads() {
    local checksum wad
    mkdir -p wads
    stage=$(mktemp -d wads/.fetch.XXXXXX)
    while read -r checksum wad; do
        if [ "$1" = "--freedoom-only" ] && [[ "$wad" != freedoom[12].wad ]]; then continue; fi
        if [ -f "wads/$wad" ]; then
            verify_wad "wads/$wad" "$checksum"
        elif [ -e "wads/$wad" ] || [ -L "wads/$wad" ]; then
            echo "[deps] Cannot install over wads/$wad" >&2
            exit 1
        else
            extract_wad "$wad"
            verify_wad "$stage/$wad" "$checksum"
            mv "$stage/$wad" "wads/$wad"
        fi
    done < scripts/wads.sha256
}

# Only paths from the pinned manifest are eligible. The receipt records
# exactly what we installed last time, including across a bundled update.
sync_wads() {
    local action="$1" data="$2" wad checksum file previous current
    local receipt="$data/.installed-wads.sha256"
    if [ "$action" = install ]; then
        stage=$(mktemp -d "$data/wads/.install.XXXXXX")
        : > "$stage/receipt"
    elif [ ! -f "$receipt" ]; then
        return
    fi
    while read -r checksum wad; do
        file="$data/wads/$wad"
        current=""
        if [ -e "$file" ] || [ -L "$file" ]; then
            previous=""
            if [ -f "$receipt" ]; then
                previous=$(awk -v name="$wad" '$2 == name { print $1; exit }' "$receipt")
            fi
            if [ -z "$previous" ] || [ -L "$file" ] || [ ! -f "$file" ] ||
               ! current=$(wad_digest "$file") || [ "$current" != "$previous" ]; then
                echo "[$action] Preserving local WAD $file"
                continue
            fi
            if [ "$action" = uninstall ]; then
                rm -f "$file"
                continue
            fi
        fi
        if [ "$action" = install ]; then
            if [ "$current" != "$checksum" ]; then
                install -m 644 "wads/$wad" "$stage/$wad"
                verify_wad "$stage/$wad" "$checksum"
                mv "$stage/$wad" "$file"
            fi
            printf '%s  %s\n' "$checksum" "$wad" >> "$stage/receipt"
        fi
    done < scripts/wads.sha256
    if [ "$action" = install ]; then
        mv "$stage/receipt" "$receipt"
    else
        rm -f "$receipt"
    fi
}

case "${1:-}" in
    --engine-only) fetch_engine ;;
    --install-wads) sync_wads install "$2" ;;
    --uninstall-wads) sync_wads uninstall "$2" ;;
    --wads-only|--freedoom-only) fetch_wads "$1" ;;
    "") fetch_engine; fetch_wads --wads-only ;;
    *) echo "usage: $0 [--engine-only|--wads-only|--freedoom-only|--install-wads DIR|--uninstall-wads DIR]" >&2; exit 2 ;;
esac
