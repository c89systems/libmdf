#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
source "$root/scripts/release_targets.sh"
"$root/scripts/require_build_path.sh" --toolchain-cache
for target in "${release_targets[@]}"; do
  if [[ $target == arm64-apple-darwin && -v OSXCROSS_SDKROOT ]]; then
    report=$("$root/scripts/cpkt-toolchains.sh" ensure "$target")
    "$root/scripts/check_darwin_sdk.sh" "$(sed -n 's/^sysroot=//p' <<<"$report")"
    printf '%s\n' "$report"
  else
    "$root/scripts/cpkt-toolchains.sh" ensure "$target"
  fi
done
