#!/usr/bin/env sh
set -eu

if [ "$#" -ne 1 ]; then
  printf '%s\n' "usage: $0 /path/to/golden_render" >&2
  exit 2
fi

RENDER=$1
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
MANIFEST_CMD="$ROOT/scripts/libmdf_golden_manifest.sh"
GOLDEN_DIR="$ROOT/testdata/goldens/libmdf"
REQUIRED_CASES="$GOLDEN_DIR/REQUIRED_CASES.txt"
TMP=${TMPDIR:-/tmp}/libmdf-goldens.$$
seen=

cleanup() {
  rm -rf "$TMP"
}
trap cleanup EXIT HUP INT TERM
mkdir -p "$TMP"
"$MANIFEST_CMD" > "$TMP/MANIFEST.txt"

if ! cmp -s "$TMP/MANIFEST.txt" "$GOLDEN_DIR/MANIFEST.txt"; then
  printf '%s\n' "stale golden manifest: run make golden-update" >&2
  diff -u "$GOLDEN_DIR/MANIFEST.txt" "$TMP/MANIFEST.txt" >&2 || true
  exit 1
fi

if [ ! -f "$REQUIRED_CASES" ]; then
  printf '%s\n' "missing required golden cases: $REQUIRED_CASES" >&2
  exit 1
fi
cut -d ' ' -f 2- "$TMP/MANIFEST.txt" > "$TMP/arguments"
while read -r case_kind case_path case_width case_right extra; do
  case "$case_kind" in
    ''|'#'*) continue ;;
    ansi)
      case_right=${case_right:-0}
      if [ -n "$extra" ] || ! printf '%s\n' "$case_right" | grep -Eq '^[0-9]+$' ||
         ! printf '%s\n' "$case_width" | grep -Eq '^[1-9][0-9]*$'; then
        printf '%s\n' "invalid ANSI golden case: $case_kind $case_path $case_width $case_right${extra:+ $extra}" >&2
        exit 1
      fi
      golden_count=$(grep -F -c " $case_path --ansi " "$TMP/MANIFEST.txt" || true)
      if [ "$golden_count" -lt 4 ]; then
        printf '%s\n' "golden case lacks four ANSI goldens: $case_path" >&2
        exit 1
      fi
      if ! grep -Fx "$case_path --ansi -w $case_width --margin-left 0 --margin-right $case_right" "$TMP/arguments" >/dev/null ||
         ! grep -Fx "$case_path --ansi --boring -w $case_width --margin-left 0 --margin-right $case_right" "$TMP/arguments" >/dev/null; then
        printf '%s\n' "golden case lacks styled and boring goldens at width $case_width and right margin $case_right: $case_path" >&2
        exit 1
      fi
      ;;
    html)
      if [ -n "$case_right" ] || [ -n "${case_width:-}" ] || [ -n "${extra:-}" ]; then
        printf '%s\n' "invalid HTML golden case: $case_kind $case_path${case_width:+ $case_width}${extra:+ $extra}" >&2
        exit 1
      fi
      golden_count=$(grep -F -c " $case_path --html" "$TMP/MANIFEST.txt" || true)
      if [ "$golden_count" -lt 2 ]; then
        printf '%s\n' "HTML golden case lacks two HTML goldens: $case_path" >&2
        exit 1
      fi
      ;;
    *)
      printf '%s\n' "invalid golden case kind: $case_kind" >&2
      exit 1
      ;;
  esac
done < "$REQUIRED_CASES"

while read -r name input args; do
  case "$name" in
    ''|'#'*) continue ;;
  esac
  expected="$GOLDEN_DIR/$name.golden"
  actual="$TMP/$name"
  seen="$seen $name.golden"
  if [ ! -f "$ROOT/$input" ]; then
    printf '%s\n' "missing golden input: $input" >&2
    exit 1
  fi
  if [ ! -f "$expected" ]; then
    printf '%s\n' "missing golden: $expected" >&2
    exit 1
  fi
  # shellcheck disable=SC2086
  "$RENDER" $args "$ROOT/$input" > "$actual"
  diff -u "$expected" "$actual"
  # A regenerated snapshot must still close the spans on the final line
  # of every document and slide.
  case "$name" in
    *.html.*|*.deck.*)
      if ! LC_ALL=C awk -v RS='<' '
        /^span[ >]/ { depth++ }
        /^\/span>/ { depth-- }
        depth < 0 || (depth && /^\/(main|section)>/) { failed = 1 }
        END { exit (failed || depth != 0) }
      ' "$actual"; then
        printf '%s\n' "unbalanced HTML spans: $name" >&2
        exit 1
      fi
      ;;
  esac
done < "$TMP/MANIFEST.txt"

for golden in "$GOLDEN_DIR"/*.golden; do
  [ -e "$golden" ] || continue
  base=${golden##*/}
  case " $seen " in
    *" $base "*) ;;
    *)
      printf '%s\n' "unlisted golden: $golden" >&2
      exit 1
      ;;
  esac
done
