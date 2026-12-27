#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
source "$root/scripts/release_targets.sh"
version=$("$root/scripts/version.sh")
dist=${LIBMDF_DIST_DIR:-$root/dist}
dist=${dist%/}
workspace=${LIBMDF_PACKAGE_WORK_DIR:-$root/build/package}
"$root/scripts/require_build_path.sh" "$workspace"
"$root/scripts/require_build_path.sh" --toolchain-cache
"$root/scripts/require_build_path.sh" --artifact-directory "$dist"
archives=()
for target in "${release_targets[@]}"; do
  for product in libmdf cmdf; do
    archives+=("$dist/$product-$version-$target.tar.gz")
  done
done
"$root/scripts/require_build_path.sh" --artifact "$workspace/binary-CHECKSUMS" "${archives[@]}"
for target in "${release_targets[@]}"; do
  [[ $target == arm64-apple-darwin ]] || continue
  resolver="$root/scripts/cpkt-toolchains.sh"
  report=$("$root/scripts/with_target_env.sh" "$target" "$resolver" discover "$target")
  if ! grep -Fxq status=ready <<<"$report"; then
    printf '%s\n' "$report" >&2
    exit 1
  fi
  "$root/scripts/check_darwin_sdk.sh" "$(sed -n 's/^sysroot=//p' <<<"$report")"
  mkdir -p -- "$workspace"
  "$root/scripts/with_target_env.sh" "$target" "$resolver" smoke "$target" "$workspace" "${MACOSX_DEPLOYMENT_TARGET:-}"
done
for target in "${release_targets[@]}"; do
  preset="$target-release"
  "$root/scripts/build.sh" "$preset" --target package-sdk package-cli
  for product in libmdf cmdf; do test -f "$dist/$product-$version-$target.tar.gz"; done
done
"$root/scripts/package_checksums.sh" binary
