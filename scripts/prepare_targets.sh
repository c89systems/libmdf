#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
source "$root/scripts/release_targets.sh"
"$root/scripts/require_build_path.sh" --toolchain-cache
for target in "${release_targets[@]}"; do "$root/scripts/cpkt-toolchains.sh" ensure "$target"; done
