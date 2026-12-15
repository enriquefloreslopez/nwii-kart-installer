#!/bin/sh
# Copies runtime sources that differ into an export, leaving unchanged files
# (and their timestamps) alone so Ninja rebuilds only what really changed.
# Usage: sh android/sync-runtime.sh [export-dir]
set -e
export_dir=${1:-export-rmce01-rel}
cd "$(dirname "$0")/.."
find nWiiRuntime -type f | while read -r source; do
    target="$export_dir/$source"
    if ! cmp -s "$source" "$target"; then
        mkdir -p "$(dirname "$target")"
        cp "$source" "$target"
        echo "synced $source"
    fi
done
