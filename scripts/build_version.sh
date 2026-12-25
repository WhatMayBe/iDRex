#!/bin/sh
# Identify the source used for all of the executables.
set -eu
cd "$(dirname "$0")/.."
version=$(cat VERSION)
case "$version" in
    ""|*[!a-zA-Z0-9.-]*) echo "Invalid iDRex VERSION" >&2; exit 1 ;;
esac

# Exported sources can live inside another repository. Only stamp this repo.
if [ -e .git ] && rev=$(git rev-parse --verify --short=12 HEAD 2>/dev/null); then
    version="$version+g$rev"
    if ! git diff --no-ext-diff --quiet HEAD --; then
        version="$version.dirty"
    fi
fi

printf '%s\n' "$version"
