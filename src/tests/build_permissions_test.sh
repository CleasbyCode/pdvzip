#!/usr/bin/env bash
# Standalone release check. Keep the nested CMake build outside the CTest tree.
set -euo pipefail
source_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
scratch="$(mktemp -d)"
trap 'rm -rf -- "$scratch"' EXIT
export PDVZIP_BUILD_DIR="$scratch/build" PDVZIP_OUTPUT="$scratch/pdvzip"

bash "$source_dir/compile_pdvzip.sh"
chmod a-x "$PDVZIP_OUTPUT"
bash "$source_dir/compile_pdvzip.sh"
cmp -- "$PDVZIP_BUILD_DIR/pdvzip" "$PDVZIP_OUTPUT"
[[ -x "$PDVZIP_OUTPUT" ]]
"$PDVZIP_OUTPUT" --info >/dev/null
echo "PASS: incremental build restored execute permission"
