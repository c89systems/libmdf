#!/usr/bin/env bash
# Invalid selected paths must preserve non-staging data and start no producer.
set -euo pipefail
unset LIBMDF_RELEASE_VERSION LIBMDF_DIST_DIR LIBMDF_PACKAGE_WORK_DIR
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
work="$root/build/test-build-path-ownership"
rm -rf -- "$work"
source="$work/source"
mkdir -p "$source/scripts" "$source/lua" "$source/build" "$source/sentinel" "$source/dist" "$work/borrowed/stage"
mkdir -p "$source/docs"
printf 'fixture\n' > "$source/docs/guide.md"
cp "$root/scripts/"{require_build_path.sh,stage_lua_rock_sources.sh,package.sh,package_checksums.sh,release_targets.sh,release_artifacts.sh,version.sh,test.sh,verify_packages.sh,invalidate_checks.sh} "$source/scripts/"
cp "$root/scripts/build.sh" "$source/scripts/configure-build.sh"
for file in LICENSE README.md libmdf-scm-1.rockspec.in lua/libmdf.lua lua/libmdf_core.c; do printf 'fixture\n' > "$source/$file"; done
printf 'preserve\n' > "$source/sentinel/marker"
printf 'preserve\n' > "$work/borrowed/stage/marker"
printf 'preserve\n' > "$source/build/marker"
ln -s "$work/borrowed" "$source/build/borrowed"
for path in "$source/build/../sentinel" "$source/build/" "$source/build/borrowed/stage"; do
  if bash "$source/scripts/stage_lua_rock_sources.sh" 0.0.0 "$path" > "$work/stage.log" 2>&1; then
    printf 'Unsafe Lua staging path accepted: %s\n' "$path" >&2; exit 1;
  fi
  test -f "$source/sentinel/marker"; test -f "$work/borrowed/stage/marker"; test -f "$source/build/marker"
done
bash "$source/scripts/stage_lua_rock_sources.sh" 0.0.0 "$source/build/normal staging/stage" > "$work/valid-stage.log"
cmp "$source/LICENSE" "$source/build/normal staging/stage/libmdf-lua-0.0.0/LICENSE"
cat > "$source/scripts/build.sh" <<'SCRIPT'
#!/usr/bin/env bash
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
printf 'producer\n' >> "$root/producer.log"
SCRIPT
chmod +x "$source/scripts/build.sh"
mkdir -p "$work/borrowed/checks"
printf 'preserve\n' > "$work/borrowed/checks/native.pass"
ln -s "$work/borrowed" "$source/build/debug"
ln -s "$work/borrowed" "$source/build/package-checks"
for entry in configure-build.sh test.sh verify_packages.sh invalidate_checks.sh; do
  if "$source/scripts/$entry" > "$work/$entry.log" 2>&1; then
    printf 'Borrowed build path accepted by %s\n' "$entry" >&2; exit 1
  fi
  grep -Fq 'Owned path cannot use a symlink' "$work/$entry.log"
done
grep -Fxq preserve "$work/borrowed/checks/native.pass"
test ! -f "$source/producer.log"
rm "$source/build/debug"
mkdir -p "$source/build/owned-artifacts"
ln -s "$source/build/owned-artifacts" "$source/build/artifact-alias"
cat > "$source/scripts/with_target_env.sh" <<'SCRIPT'
#!/usr/bin/env bash
printf '%s\n' "$1 $2 $3" >> configure.log
SCRIPT
chmod +x "$source/scripts/with_target_env.sh"
LIBMDF_DIST_DIR="$source/build/artifact-alias" "$source/scripts/configure-build.sh" debug > "$work/non-package.log" 2>&1 || {
  cat "$work/non-package.log" >&2; exit 1;
}
grep -Fxq 'debug cmake --preset' "$source/configure.log"
grep -Fxq 'debug cmake --build' "$source/configure.log"
export LIBMDF_TARGETS=x86_64-linux-gnu
for product in libmdf cmdf; do printf 'fixture\n' > "$source/dist/$product-0.0.0-x86_64-linux-gnu.tar.gz"; done
for path in "$source/build/../sentinel" "$source/build/" "$source/build/borrowed/stage" \
            "$source/build/package-verify/binary/selected"; do
  if LIBMDF_PACKAGE_WORK_DIR="$path" "$source/scripts/package.sh" > "$work/package.log" 2>&1; then
    printf 'Unsafe binary inventory path accepted: %s\n' "$path" >&2; exit 1;
  fi
  test ! -f "$source/producer.log"
  if LIBMDF_PACKAGE_WORK_DIR="$path" "$source/scripts/package_checksums.sh" binary > "$work/checksums.log" 2>&1; then
    printf 'Unsafe direct checksum path accepted: %s\n' "$path" >&2; exit 1;
  fi
  test ! -f "$source/sentinel/binary-CHECKSUMS"; test ! -f "$work/borrowed/stage/binary-CHECKSUMS"
done
for dist in "$work/borrowed" "$source/build/borrowed/stage" "$source/build/../sentinel" \
            "$source/build//artifacts" "$work/borrowed:$source/build/stage" \
            "label:$source/build/stage" \
            "$source/build/package-source/selected" "$source/build/lua-release/stage/selected" \
            "$source/build/package-verify/binary/selected" \
            "$source/build/aarch64-linux-gnu-release/package/selected"; do
  if LIBMDF_DIST_DIR="$dist" "$source/scripts/package.sh" > "$work/dist.log" 2>&1; then
    printf 'Borrowed artifact path accepted: %s\n' "$dist" >&2; exit 1
  fi
  test ! -f "$source/producer.log" || { printf 'Started producer with invalid artifact directory: %s\n' "$dist" >&2; exit 1; }
done
binary="$source/dist/libmdf-0.0.0-x86_64-linux-gnu.tar.gz"
rm "$binary"
ln -s "$work/borrowed/stage/marker" "$binary"
if "$source/scripts/package.sh" > "$work/borrowed-artifact.log" 2>&1; then exit 1; fi
grep -Fq 'Owned path cannot use a symlink' "$work/borrowed-artifact.log"
test ! -f "$source/producer.log"
rm "$binary"
printf 'fixture\n' > "$binary"
LIBMDF_DIST_DIR="$source/dist/" LIBMDF_PACKAGE_WORK_DIR="$source/build/normal inventory" \
  "$source/scripts/package.sh" > "$work/valid-package.log"
(cd "$source/dist" && sha256sum -c "$source/build/normal inventory/binary-CHECKSUMS")
mkdir -p "$source/build/directory inventory/binary-CHECKSUMS"
if LIBMDF_PACKAGE_WORK_DIR="$source/build/directory inventory" "$source/scripts/package_checksums.sh" binary > "$work/manifest-directory.log" 2>&1; then
  printf 'Checksum producer accepted a directory as its output\n' >&2; exit 1
fi
grep -Fq 'Expected a regular artifact file' "$work/manifest-directory.log"
