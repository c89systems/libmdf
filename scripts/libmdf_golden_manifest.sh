#!/usr/bin/env sh
set -eu

emit_case() {
  name=$1
  input=$2
  shift 2
  printf '%s %s' "$name" "$input"
  for arg do
    printf ' %s' "$arg"
  done
  printf '\n'
}

emit_ansi_grid() {
  fixture=$1
  input=$2
  widths='20 40 80 120'
  profiles='0:0 2:0 0:1 4:6 20:20'

  for style in styled boring; do
    for width in $widths; do
      for profile in $profiles; do
        left=${profile%:*}
        right=${profile#*:}
        if [ $((width - left - right)) -lt 15 ]; then
          continue
        fi
        case "$style" in
          styled)
            emit_case "$fixture.ansi.$style.w$width.margin-l$left-r$right" "$input" \
              --ansi -w "$width" --margin-left "$left" --margin-right "$right"
            ;;
          boring)
            emit_case "$fixture.ansi.$style.w$width.margin-l$left-r$right" "$input" \
              --ansi --boring -w "$width" --margin-left "$left" --margin-right "$right"
            ;;
        esac
      done
    done
  done

}

emit_html_deck() {
  fixture=$1
  input=$2

  emit_case "$fixture.html.default" "$input" --html
  emit_case "$fixture.html.w42" "$input" --html -w 42
  emit_case "$fixture.deck.default" "$input" --deck
  emit_case "$fixture.deck.w42" "$input" --deck -w 42
  emit_case "$fixture.deck.slide-numbers.fade" "$input" --deck --slide-numbers -x fade
  emit_case "$fixture.deck.boring" "$input" --deck --boring
}

emit_fixture() {
  fixture=$1
  input=$2

  emit_ansi_grid "$fixture" "$input"
  emit_html_deck "$fixture" "$input"
}

emit_url_wrap_fixture() {
  fixture=$1
  input=$2
  shift 2

  for style in styled boring; do
    case "$style" in
      styled)
        emit_case "$fixture.ansi.$style.w20.margin-l0-r0" "$input" --ansi -w 20 --margin-left 0 --margin-right 0
        emit_case "$fixture.ansi.$style.w40.margin-l10-r10" "$input" --ansi -w 40 --margin-left 10 --margin-right 10
        ;;
      boring)
        emit_case "$fixture.ansi.$style.w20.margin-l0-r0" "$input" --ansi --boring -w 20 --margin-left 0 --margin-right 0
        emit_case "$fixture.ansi.$style.w40.margin-l10-r10" "$input" --ansi --boring -w 40 --margin-left 10 --margin-right 10
        ;;
    esac
  done

  for width in "$@"; do
    [ "$width" = 20 ] && continue
    for style in styled boring; do
      case "$style" in
        styled)
          emit_case "$fixture.ansi.$style.w$width.margin-l0-r0" "$input" --ansi -w "$width" --margin-left 0 --margin-right 0
          ;;
        boring)
          emit_case "$fixture.ansi.$style.w$width.margin-l0-r0" "$input" --ansi --boring -w "$width" --margin-left 0 --margin-right 0
          ;;
      esac
    done
  done
}

emit_styled_link_label_fixture() {
  fixture=$1
  input=$2

  emit_fixture "$fixture" "$input"
  # Pin both zero-margin styles at the intermediate width of 100.
  emit_case "$fixture.ansi.styled.w100.margin-l0-r0" "$input" \
    --ansi -w 100 --margin-left 0 --margin-right 0
  emit_case "$fixture.ansi.boring.w100.margin-l0-r0" "$input" \
    --ansi --boring -w 100 --margin-left 0 --margin-right 0
}

printf '%s\n' '# name input args...'
emit_fixture comprehensive testdata/deck-corpus/comprehensive.md
emit_fixture mixed-layout tests/golden-fixtures/mixed-layout.md
emit_fixture container-charts tests/golden-fixtures/container-charts.md
# Below, at and above the four-column nested quote prefix, then the
# standard corpus widths. A positive right margin forces hard wrapping.
for fixture in wrap-boundaries inline-boundaries quote-blocks quote-emphasis emphasis-closures; do
  for width in 4 5 6 20 40 80 100 120; do
    right=0
    if [ "$width" -lt 20 ]; then right=1; fi
    emit_case "$fixture.ansi.styled.w$width.margin-l0-r$right" "testdata/$fixture.md" \
      --ansi -w "$width" --margin-left 0 --margin-right "$right"
    emit_case "$fixture.ansi.boring.w$width.margin-l0-r$right" "testdata/$fixture.md" \
      --ansi --boring -w "$width" --margin-left 0 --margin-right "$right"
  done
done
# External fonts keep the exact HTML structure readable in these snapshots.
for fixture in quote-blocks quote-emphasis emphasis-closures; do
  emit_case "$fixture.html.styled" "testdata/$fixture.md" --html --external-font
  emit_case "$fixture.html.boring" "testdata/$fixture.md" --html --external-font --boring
done
# Long plain URLs: natural terminal continuation at zero right margin, plus
# a positive-right-margin control. Every case also checks incremental decisions.
for width in 30 80; do
  for profile in 0:0 2:0 6:0 2:2; do
    left=${profile%:*}
    right=${profile#*:}
    emit_case "terminal-wrapped-links.ansi.styled.w$width.margin-l$left-r$right" \
      tests/golden-fixtures/terminal-wrapped-links.md --ansi -w "$width" --margin-left "$left" --margin-right "$right"
    emit_case "terminal-wrapped-links.ansi.boring.w$width.margin-l$left-r$right" \
      tests/golden-fixtures/terminal-wrapped-links.md --ansi --boring -w "$width" --margin-left "$left" --margin-right "$right"
  done
done

# Manual TEXT/NEWLINE input and storage limits are independent API dimensions.
# Pin exact SGR bytes with tiny/default spools and a memory-backed control.
for width in 80 8192; do
  for style in styled boring; do
    for word_buffer in 0 7 8192; do
      set -- --ansi --text-tokens -w "$width" --word-buffer "$word_buffer"
      if [ "$style" = boring ]; then set -- "$@" --boring; fi
      emit_case "emphasis-suffix-storage.ansi.$style.w$width.word-$word_buffer" \
        tests/golden-fixtures/emphasis-suffix-storage.md "$@"
    done
  done
done
for width in 12 80; do
  emit_case "emphasis-token-boundaries.ansi.styled.w$width" \
    tests/golden-fixtures/emphasis-token-boundaries.md --ansi --text-tokens -w "$width"
  emit_case "emphasis-token-boundaries.ansi.boring.w$width" \
    tests/golden-fixtures/emphasis-token-boundaries.md --ansi --text-tokens --boring -w "$width"
done
emit_url_wrap_fixture url-wrap-centaur testdata/centaur-post.md
emit_url_wrap_fixture url-wrap-frontmatter2 testdata/frontmatter2.md
emit_url_wrap_fixture url-wrap-linkify testdata/future/linkify.md 40 80 100 120
emit_url_wrap_fixture url-wrap-reflinks testdata/future/reflinks.md 40 80 100 120
emit_styled_link_label_fixture styled-link-labels testdata/styled-link-labels.md
# The opening parenthesis and five-column label fit together at width nine.
for width in 6 7 8 9 20 40 80 100 120; do
  emit_case "wrapped-link-labels.ansi.styled.w$width.margin-l2-r1" testdata/wrapped-link-labels.md \
    --ansi -w "$width" --margin-left 2 --margin-right 1
  emit_case "wrapped-link-labels.ansi.boring.w$width.margin-l2-r1" testdata/wrapped-link-labels.md \
    --ansi --boring -w "$width" --margin-left 2 --margin-right 1
done
emit_url_wrap_fixture escaped-code-pipes testdata/table-corpus/escaped-code-pipes.md 40 80 100 120
emit_html_deck escaped-code-pipes testdata/table-corpus/escaped-code-pipes.md

# Preserve literal NBSP bytes through final emission.
for width in 12 80; do
  emit_case "literal-nbsp.ansi.styled.w$width" testdata/parity-regressions/literal-nbsp.md --ansi -w "$width"
  emit_case "literal-nbsp.ansi.boring.w$width" testdata/parity-regressions/literal-nbsp.md --ansi --boring -w "$width"
done
emit_case literal-nbsp.html.default testdata/parity-regressions/literal-nbsp.md --html
emit_case literal-nbsp.html.boring testdata/parity-regressions/literal-nbsp.md --html --boring

# Keep underscores literal in identifiers and math-like text.
for width in 20 40 80 100 120; do
  emit_case "intraword-underscores.ansi.styled.w$width.margin-l0-r0" testdata/parity-regressions/intraword-underscores.md --ansi -w "$width" --margin-left 0 --margin-right 0
  emit_case "intraword-underscores.ansi.boring.w$width.margin-l0-r0" testdata/parity-regressions/intraword-underscores.md --ansi --boring -w "$width" --margin-left 0 --margin-right 0
  emit_case "nbsp-identifiers.ansi.styled.w$width.margin-l0-r0" testdata/parity__nbsp.md --ansi -w "$width" --margin-left 0 --margin-right 0
  emit_case "nbsp-identifiers.ansi.boring.w$width.margin-l0-r0" testdata/parity__nbsp.md --ansi --boring -w "$width" --margin-left 0 --margin-right 0
done
emit_case intraword-underscores.html.default testdata/parity-regressions/intraword-underscores.md --html
emit_case intraword-underscores.html.w42 testdata/parity-regressions/intraword-underscores.md --html -w 42
emit_case nbsp-identifiers.html.default testdata/parity__nbsp.md --html
emit_case nbsp-identifiers.html.w42 testdata/parity__nbsp.md --html -w 42
emit_case essay-10x.html.default testdata/10x.md --html
emit_case essay-10x.html.w42 testdata/10x.md --html -w 42

# Explicit OSC8 cases exercise label color, leading spaces, and word wrapping.
for width in 12 80; do
  emit_case "osc8-labels.ansi.styled.w$width.margin-l0-r0" tests/golden-fixtures/osc8-labels.md \
    --ansi --osc8 -w "$width" --margin-left 0 --margin-right 0
  emit_case "osc8-labels.ansi.boring.w$width.margin-l0-r0" tests/golden-fixtures/osc8-labels.md \
    --ansi --osc8 --boring -w "$width" --margin-left 0 --margin-right 0
done
