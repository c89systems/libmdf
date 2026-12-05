#!/usr/bin/env bash
set -euo pipefail
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
version=$("$root/scripts/version.sh")
dist=${LIBMDF_DIST_DIR:-$root/dist}
dist=${dist%/}
"$root/scripts/require_build_path.sh" --artifact "$dist"
scope=${1:-complete}
inventory=$("$root/scripts/release_artifacts.sh" "$scope")
mapfile -t artifacts <<< "$inventory"
case "$scope" in
  binary)
    workspace=${LIBMDF_PACKAGE_WORK_DIR:-$root/build/package}
    "$root/scripts/require_build_path.sh" "$workspace"
    manifest="$workspace/binary-CHECKSUMS";;
  complete)
    [[ -z ${LIBMDF_TARGETS:-} ]] || { printf 'Complete manifest requires the full declared target matrix\n' >&2; exit 1; }
    manifest="$dist/libmdf-$version-CHECKSUMS"
    ;;
  *) printf 'usage: package_checksums.sh [complete|binary]\n' >&2; exit 2;;
esac
"$root/scripts/require_build_path.sh" --artifact "$manifest"
[[ ! -d $manifest ]] || { printf 'Checksum output is a directory: %s\n' "$manifest" >&2; exit 1; }
for artifact in "${artifacts[@]}"; do
  [[ -f $dist/$artifact && ! -L $dist/$artifact ]] || {
    printf 'Missing or borrowed required %s artifact: %s\n' "$scope" "$dist/$artifact" >&2; exit 1;
  }
done
mkdir -p "$(dirname -- "$manifest")"
temporary=$(mktemp "$manifest.tmp.XXXXXXXX")
trap 'rm -f -- "$temporary"' EXIT
trap 'exit 1' HUP INT TERM
(cd "$dist" && sha256sum "${artifacts[@]}") > "$temporary"
if [[ ! -f $manifest ]] || ! cmp -s "$temporary" "$manifest"; then
  chmod 644 "$temporary"
  mv -f -- "$temporary" "$manifest"
fi
printf '%s\n' "$manifest"
