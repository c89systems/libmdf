#!/usr/bin/env sh
set -eu

if [ "$#" -ne 4 ]; then
  printf '%s\n' "usage: $0 /path/to/golden_render /path/to/incremental_decision_parity /path/to/cmdf /path/to/test_destination_policy" >&2
  exit 2
fi

RENDER=$1
INCREMENTAL=$2
CMDF=$3
PTY=$4
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
INPUT_HEX="$ROOT/tests/golden-fixtures/narrow-quote-url.md.hex"
EXPECTED_HEX="$ROOT/testdata/goldens/libmdf/narrow-quote-url.ansi.boring.w8.margin-l0-r0.golden.hex"
TMP=${TMPDIR:-/tmp}/libmdf-narrow-quote-url-streaming.$$

cleanup() {
  rm -rf "$TMP"
}
trap cleanup EXIT HUP INT TERM
mkdir -p "$TMP"

decode_hex() {
  awk '
    {
      gsub(/[[:space:]]/, "");
      data = data $0;
    }
    END {
      digits = "0123456789abcdef";
      for (i = 1; i <= length(data); i += 2) {
        high = index(digits, tolower(substr(data, i, 1))) - 1;
        low = index(digits, tolower(substr(data, i + 1, 1))) - 1;
        if (high < 0 || low < 0) exit 1;
        printf "%c", high * 16 + low;
      }
    }
  ' "$1"
}

decode_hex "$INPUT_HEX" > "$TMP/input.md"
INPUT="$TMP/input.md"

check_geometry() {
  left=$1
  for mode in off on; do
    set -- --ansi --boring -w 8 --margin-left "$left" --margin-right 0
    if [ "$mode" = on ]; then set -- "$@" --osc8; fi
    timeout 5 "$RENDER" "$@" "$INPUT" > "$TMP/libmdf.out"
    cmp "$TMP/$mode.expected" "$TMP/libmdf.out"
    timeout 5 "$INCREMENTAL" "$@" "$INPUT"
  done

  # Only the child PTY receives these capability hints. Exercise explicit
  # overrides as well as both auto outcomes with the same bytewise feeds.
  for term in dumb xterm-256color; do
    for mode in off on auto; do
      expected=$mode
      if [ "$mode" = auto ]; then
        if [ "$term" = dumb ]; then expected=off; else expected=on; fi
      fi
      for driver in source incremental; do
        set -- --osc8 "$mode" --boring -w 8 --margin-left "$left" --simulate-chunk 1
        if [ "$driver" = incremental ]; then set -- "$@" --incremental; fi
        TERM="$term" OSC8= DOMTERM= WT_SESSION= TERM_PROGRAM= VTE_VERSION= \
          timeout 5 "$PTY" "$CMDF" "$TMP" --pty "$@" \
          --trace-writes "$TMP/$mode.$driver.trace" "$INPUT" > "$TMP/cmdf.out"
        cmp "$TMP/$expected.expected" "$TMP/cmdf.out"
        test -s "$TMP/$mode.$driver.trace"
        cmp "$TMP/$expected.source.trace" "$TMP/$mode.$driver.trace"
      done
    done
  done
}

decode_hex "$EXPECTED_HEX" > "$TMP/off.expected"
printf 'hello\n\n> \033]8;;http://example.com\033\\hello\033]8;;\033\\\n' > "$TMP/on.expected"
check_geometry 0

# Five margin columns plus the quote leave one label column.
# OSC8 must reopen and close the same target around each character.
for mode in off on; do
  {
    printf '     hel\n     lo\n\n     >\n'
    for letter in h e l l o; do
      if [ "$mode" = on ]; then
        printf '     > \033]8;;http://example.com\033\\%s\033]8;;\033\\\n' "$letter"
      else
        printf '     > %s\n' "$letter"
      fi
    done
    if [ "$mode" = off ]; then printf '     > (http://example.com)\n'; fi
  } > "$TMP/$mode.expected"
done
check_geometry 5
