#!/usr/bin/env bash
set -euo pipefail

build="$1"
base="${BASE_SHA:-}"

if [[ -z "$base" || "$base" =~ ^0+$ ]] || ! git fetch --no-tags --depth=1 origin "$base"; then
    echo "::notice::No base commit to compare against, skipping clang-tidy"
    exit 0
fi

root="$(pwd -P)"
compiled="$(jq -r '.[].file' "$build/compile_commands.json")"
files=()
while IFS= read -r -d '' file; do
    # Sources for other platforms are not in the database and cannot be analysed here
    if grep -qxF "$root/$file" <<<"$compiled"; then
        files+=("$file")
    fi
done < <(git diff -z --name-only --diff-filter=AMR "$base" HEAD -- 'proxy-*/*.cpp')

if [[ "${#files[@]}" = 0 ]]; then
    echo "No changed sources to analyse"
    exit 0
fi

log="$(mktemp)"
status=0
git diff -U0 --no-color "$base" HEAD -- "${files[@]}" |
    clang-tidy-diff-19.py -p1 -path "$build" -j "$(nproc)" -clang-tidy-binary clang-tidy-19 2>&1 |
    tee "$log" || status=$?

# Some versions of the driver exit 0 even when clang-tidy reports errors
if [[ "$status" != 0 ]] || grep -qE ':[0-9]+:[0-9]+: error:' "$log"; then
    echo "::error::clang-tidy found errors in the changed lines"
    exit 1
fi
