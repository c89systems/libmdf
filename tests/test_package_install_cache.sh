#!/usr/bin/env bash
# Exercise the actual package entrypoint with an isolated native Release producer.
set -euo pipefail
unset LIBMDF_RELEASE_VERSION LIBMDF_TARGETS LIBMDF_DIST_DIR LIBMDF_PACKAGE_WORK_DIR
if [[ ${LIBMDF_TEST_WORKER_STACK:-} == 1 ]]; then
  printf 'Host packaging tools inherited the worker-stack test setup\n' >&2; exit 1
fi
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
work="$root/build/test-package-native"
source="$work/source"
mkdir -p "$source/tests"
cp "$root/"{CMakeLists.txt,CMakePresets.json,LICENSE,README.md} "$source/"
cp -R "$root/"{src,include,cmake,scripts,assets,docs} "$source/"
cp -R "$root/"{tests,benchmarks} "$source/"
version=$("$source/scripts/version.sh")
build="$source/build/x86_64-linux-gnu-release"
export LIBMDF_TARGETS=x86_64-linux-gnu LIBMDF_DIST_DIR="$source/build/artifacts" LIBMDF_PACKAGE_WORK_DIR="$source/build/staging"
dist=$LIBMDF_DIST_DIR
mkdir -p "$dist"
printf 'keep sibling\n' > "$dist/unrelated-artifact.txt"
printf 'keep stale candidate\n' > "$dist/libmdf-9.9.9-armhf-linux-gnu.tar.gz"
"$source/scripts/package.sh" > "$work/package.log" 2>&1
grep -Fxq "CMAKE_HOME_DIRECTORY:INTERNAL=$source" "$build/CMakeCache.txt"
for binary in libmdf.a "libmdf.so.$version" cmdf; do cp -p "$build/$binary" "$work/warm-$binary"; done
sdk="libmdf-$version-x86_64-linux-gnu"
cli="cmdf-$version-x86_64-linux-gnu"
cp "$dist/$sdk.tar.gz" "$work/first.tar.gz"
find "$build/package" -exec touch -t 203001010101 {} +
(umask 077; "$root/scripts/archive.sh" "$build/package" "$sdk" "$work/changed-timestamps.tar.gz")
cmp "$work/first.tar.gz" "$work/changed-timestamps.tar.gz"
cat > "$work/failing-tar.sh" <<'SCRIPT'
#!/usr/bin/env bash
if [[ $1 == --version ]]; then printf 'fixture GNU tar\n'; exit 0; fi
printf 'incomplete archive'
exit 1
SCRIPT
chmod +x "$work/failing-tar.sh"
for output in "$work/changed-timestamps.tar.gz" "$work/missing.tar.gz"; do
  if LIBMDF_TAR="$work/failing-tar.sh" "$root/scripts/archive.sh" "$build/package" "$sdk" "$output"; then
    printf 'Archive producer accepted failed tar for %s\n' "$output" >&2; exit 1
  fi
done
cmp "$work/first.tar.gz" "$work/changed-timestamps.tar.gz"
test ! -e "$work/missing.tar.gz"
if compgen -G "$work/*.tar.gz.tmp.*" >/dev/null; then
  printf 'Failed archive producer left incomplete output\n' >&2; exit 1
fi
(umask 077; "$source/scripts/package.sh" >> "$work/package.log" 2>&1)
for binary in libmdf.a "libmdf.so.$version" cmdf; do
  test ! "$build/$binary" -nt "$work/warm-$binary" || { printf 'Warm packaging rebuilt %s\n' "$binary" >&2; exit 1; }
done
cmp "$work/first.tar.gz" "$dist/$sdk.tar.gz"
overlap="$build/package/$sdk/selected"
mkdir -p "$overlap"
printf 'preserve component-stage fixture\n' > "$overlap/marker"
if "$source/scripts/package_component.sh" "$build" sdk "$overlap/$sdk.tar.gz" Linux > "$work/component-overlap.log" 2>&1; then
  printf 'Component packaging accepted an archive inside its staging tree\n' >&2
  exit 1
fi
grep -Fxq 'preserve component-stage fixture' "$overlap/marker"
grep -Fq 'Artifact output overlaps packaging staging' "$work/component-overlap.log"
printf 'borrowed archive fixture\n' > "$work/borrowed"
for component in sdk cli; do
  archive="$dist/${!component}.tar.gz"
  mv "$archive" "$work/saved-archive.tar.gz"
  ln -s "$work/borrowed" "$archive"
  status=0
  if cmake --build "$build" --target "package-$component" > "$work/borrowed-$component.log" 2>&1; then
    status=1
  fi
  test -L "$archive" || status=1
  grep -Fxq 'borrowed archive fixture' "$work/borrowed"
  rm "$archive"
  mv "$work/saved-archive.tar.gz" "$archive"
  if ((status)); then
    printf 'Warm CMake packaging failed to reject a borrowed %s archive intact\n' "$component" >&2
    exit 1
  fi
  grep -Fq 'Owned path cannot use a symlink' "$work/borrowed-$component.log"
done
# Documentation-only changes must refresh archives without rebuilding code.
printf '\nDocumentation packaging fixture.\n' >> "$source/docs/pager.md"
"$source/scripts/package.sh" >> "$work/package.log" 2>&1
for binary in libmdf.a "libmdf.so.$version" cmdf; do
  test ! "$build/$binary" -nt "$work/warm-$binary" || { printf 'Documentation packaging rebuilt %s\n' "$binary" >&2; exit 1; }
done
mkdir -p "$work/docs-test"
tar -C "$work/docs-test" -xzf "$dist/$sdk.tar.gz"
cmp "$source/docs/pager.md" "$work/docs-test/$sdk/share/doc/libmdf/docs/pager.md"
grep -Fxq 'keep sibling' "$dist/unrelated-artifact.txt"
grep -Fxq 'keep stale candidate' "$dist/libmdf-9.9.9-armhf-linux-gnu.tar.gz"
test ! -e "$dist/libmdf-$version-CHECKSUMS"
"$source/scripts/package-verify.sh" binary > "$work/verify.log" 2>&1
cp "$dist/$cli.tar.gz" "$work/valid-cli.tar.gz"
for notice in LICENSE OFL.txt docs/pager.md; do
  notice_label=${notice//\//_}
  rm -rf "$work/notice-test"
  mkdir -p "$work/notice-test"
  tar -C "$work/notice-test" -xzf "$work/valid-cli.tar.gz"
  rm "$work/notice-test/$cli/share/doc/cmdf/$notice"
  "$root/scripts/archive.sh" "$work/notice-test" "$cli" "$dist/$cli.tar.gz"
  "$source/scripts/package_checksums.sh" binary > "$work/notice-$notice_label-checksums.log"
  if "$source/scripts/package-verify.sh" binary > "$work/notice-$notice_label.log" 2>&1; then
    printf 'CLI verification accepted missing %s\n' "$notice" >&2; exit 1;
  fi
  if [[ $notice == docs/* ]]; then
    grep -Fq "Missing documentation file: $notice" "$work/notice-$notice_label.log"
  else
    grep -Fq "Missing mandatory CLI payload: share/doc/cmdf/$notice" "$work/notice-$notice_label.log"
  fi
  test ! -d "$source/build/package-verify/binary/libmdf-$version-x86_64-linux-gnu.tar.gz/consumers"
done
cp "$work/valid-cli.tar.gz" "$dist/$cli.tar.gz"
"$source/scripts/package_checksums.sh" binary > "$work/restored-checksums.log"
if LIBMDF_TARGETS=unsupported "$source/scripts/package.sh" > "$work/invalid.log" 2>&1; then exit 1; fi
test -f "$dist/unrelated-artifact.txt"

overlap="$source/build/package-verify/binary/selected"
mkdir -p "$overlap"
cp "$dist/$cli.tar.gz" "$dist/$sdk.tar.gz" "$overlap/"
if LIBMDF_DIST_DIR="$overlap" "$source/scripts/verify_packages.sh" binary > "$work/overlap.log" 2>&1; then
  printf 'Binary verifier accepted artifact inputs inside verification scratch\n' >&2
  exit 1
fi
cmp "$dist/$cli.tar.gz" "$overlap/$cli.tar.gz"
cmp "$dist/$sdk.tar.gz" "$overlap/$sdk.tar.gz"
grep -Fq 'Verification inputs must be outside' "$work/overlap.log"
