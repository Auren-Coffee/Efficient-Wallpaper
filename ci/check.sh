#!/bin/bash
# Runs every check even after failures; everything lands in report/. Start from the repo root.
set -u
MIN=${FUZZ_MINUTES:-25}
C=app/src/main/cpp
R=$PWD/report
B=$PWD/build-ci
mkdir -p "$R/crashes" "$B/seeds" "$B/corpus"
LIBS="/usr/lib/libmupdf.a /usr/lib/libmupdf-third.a -lfreetype -lharfbuzz -ljpeg -lz -ljbig2dec -lopenjp2 -lmujs -lgumbo -lm -lpthread"
SAN="-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
export ASAN_OPTIONS=detect_leaks=1:exitcode=99:allocator_may_return_null=1
export UBSAN_OPTIONS=print_stacktrace=1:exitcode=99
FAILED=0
echo -e "# Bug report\n\n| check | result |\n|---|---|" > "$R/SUMMARY.md"

run() {   # run NAME command...
    local name=$1; shift
    if "$@" > "$R/$name.log" 2>&1; then echo "| $name | pass |" >> "$R/SUMMARY.md"
    else echo "| $name | **FINDINGS**, see $name.log |" >> "$R/SUMMARY.md"; FAILED=1; fi
}
clean_log() {   # fail when a tool that exits 0 still printed warnings
    local out; out=$("$@" 2>&1); local rc=$?
    echo "$out"
    [ $rc -eq 0 ] && ! grep -q "warning:" <<< "$out"
}

# ---- static analysis
INC="-I$C -Ici/stub -I$JAVA_HOME/include -I$JAVA_HOME/include/linux"
run cppcheck cppcheck --enable=warning,performance,portability --inconclusive --error-exitcode=1 \
    --suppress=missingIncludeSystem -I$C $C
for f in core pdf reflow; do
    run gcc-analyzer-$f clean_log gcc -c -fanalyzer -Wall -Wextra -Wno-unused-parameter $INC $C/$f.c -o "$B/$f.o"
    run clang-analyzer-$f clean_log clang --analyze --analyzer-output text $INC $C/$f.c -o "$B/$f.plist"
    run clang-tidy-$f clean_log clang-tidy $C/$f.c \
        '--checks=-*,bugprone-*,clang-analyzer-*,concurrency-*,-bugprone-easily-swappable-parameters,-bugprone-narrowing-conversions' \
        -- $INC
done

# ---- builds
run build-asan bash -c "clang $SAN -I$C $C/core.c ci/test_core.c -o $B/test_asan $LIBS &&
                        clang $SAN $C/reflow.c -o $B/reflow_asan $LIBS"
run build-plain bash -c "gcc -g -O0 -I$C $C/core.c ci/test_core.c -o $B/test_plain $LIBS &&
                         gcc -g -O0 $C/reflow.c -o $B/reflow_plain $LIBS"
run build-fuzzer clang $SAN -fsanitize=fuzzer -I$C $C/core.c ci/fuzz_core.c -o $B/fuzz_core $LIBS
run seeds python3 ci/mkpdfs.py "$B/seeds"
cp ci/corpus/*.pdf "$B/seeds/" 2>/dev/null

# ---- sanitizers on all seeds (heap, undefined behaviour, leaks)
run asan-core "$B/test_asan" "$B"/seeds/*.pdf
reflow_all() {   # reflow_all BINARY [wrapper...]
    local bin=$1 bad=0 rc f flag; shift
    for f in "$B"/seeds/*.pdf; do
        for flag in --no-scan --scan --hide-figures; do
            "$@" "$bin" "$f" "$B/out.html" $flag; rc=$?
            if [ $rc -ne 0 ] && [ $rc -ne 1 ]; then echo "FAILED rc=$rc: $f $flag"; bad=1; fi
        done
    done
    return $bad
}
run asan-reflow reflow_all "$B/reflow_asan"

# ---- regressions for bugs already fixed
regress() {
    "$B/reflow_plain" "$B/seeds/inject.pdf" "$B/i.html" && ! grep -q '<img src=x' "$B/i.html" &&
    "$B/reflow_plain" "$B/seeds/code.pdf" "$B/c.html" && grep -q '<pre><code>.*def f(x):' "$B/c.html" &&
    ! grep -q 'def f(x): if x' "$B/c.html"
}
run regressions regress
reader_js() {
    "$B/reflow_plain" "$B/seeds/book.pdf" "$B/b.html" &&
    sed -n '/^<script>$/,/^<\/script>$/p' "$B/b.html" | sed '1d;$d' > "$B/reader.js" &&
    [ -s "$B/reader.js" ] && node --check "$B/reader.js"
}
run reader-javascript reader_js

# ---- valgrind: uninitialised reads and leaks; helgrind: thread races
VG="valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=definite,indirect --errors-for-leak-kinds=definite,indirect --track-origins=yes"
run valgrind-core $VG "$B/test_plain" "$B"/seeds/*.pdf
run valgrind-reflow reflow_all "$B/reflow_plain" $VG -q
run helgrind-core valgrind --tool=helgrind --error-exitcode=99 "$B/test_plain" -t "$B/seeds/book.pdf" "$B/seeds/image.pdf"

# ---- fuzzing (most of the hour)
fuzz_core() {
    cp "$B"/seeds/*.pdf "$B/corpus/"
    "$B/fuzz_core" -max_total_time=$((MIN * 60)) -fork=2 -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1 \
        -timeout=30 -rss_limit_mb=2048 -max_len=200000 -artifact_prefix="$R/crashes/core-" "$B/corpus"
    ! ls "$R"/crashes/core-* > /dev/null 2>&1
}
run fuzz-core fuzz_core
run fuzz-reflow python3 ci/mutate.py "$B/reflow_asan" "$B/seeds" "$R/crashes" $((MIN * 60))

[ -n "${GITHUB_STEP_SUMMARY:-}" ] && cat "$R/SUMMARY.md" >> "$GITHUB_STEP_SUMMARY"
exit $FAILED
