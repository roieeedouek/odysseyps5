#!/bin/sh
# test-codemod-sites' second half: what tools/gen.py --sites writes for a game module, compiled as the game code is
# (clang -O1 -fvisibility=hidden ...), linked, and read with nm. From a generated module's folder:
#   - every file compiles, with no error and no -Wout-of-scope-function warning (the runtime's declarations are at file
#     scope, not inside a function body);
#   - it links (every runtime symbol free: the game library's are the app's);
#   - the entry sites' bodies (f_X_original) are external (T, the module's own: -fvisibility=hidden keeps them in),
#     defined by the chunk files, and <module>_sites.c - which registers them - has none undefined, nor does any other
#     object ask for one no object defines.
# With no folder: the test's own tiny module (tools/test_codemod_sites_shapes.py: the generator's shapes, in a chunk
# and a file of their own). No game files either way.
# usage: tools/test_codemod_sites_gen.sh [<a generated module's folder>] [<log>]
set -e
CC="${CC:-clang}"
RD=$(cd "$(dirname "$0")/.." && pwd)
W=$1
LOG=$2
GEN=0  # (the test's own module: generated, by this; a game module's folder is not)
if [ -z "$W" ]; then
    W=$RD/build/test_codemod_sites_gen
    GEN=1
fi
if [ "$GEN" = 1 ] || [ -z "$(ls "$W"/*.c 2>/dev/null)" ]; then
    mkdir -p "$W"
    "$RD/tools/venv/bin/python" -B "$RD/tools/test_codemod_sites_shapes.py" > "$W/shapes.c"
fi
L=${LOG:-$W/log.txt}
: > "$L"
n=$(ls "$W"/*.c | wc -l)
ls "$W"/*.c | xargs -P 30 -I{} sh -c "$CC -O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label \
    -fvisibility=hidden -I\"$RD/runtime\" -fPIC -c {} -o {}.o 2> {}.err" || true
for f in "$W"/*.c; do [ -s "$f.err" ] && { echo "== $f" >> "$L"; cat "$f.err" >> "$L"; }; done
bad=$(cat "$W"/*.err | grep -c "error:\|out-of-scope" || true)
echo "compiled $n file(s): $bad errors or out-of-scope warnings" >> "$L"
if ld.lld -shared --unresolved-symbols=ignore-all -o "$W/all.so" "$W"/*.o 2>> "$L"; then
    echo "linked: $n object(s) -> all.so" >> "$L"
else
    echo "link failed" >> "$L"
fi
# (the sites file, if the folder has one: under its module's name; otherwise every object's)
sites=$(ls "$W"/*_sites.c.o 2>/dev/null || ls "$W"/*.c.o)
nm -g "$W"/*.c.o | awk '$1 == "U" && $2 ~ /^f_.*_original$/ { print $2 }' | sort -u > "$W/needed"
nm -g --defined-only "$W"/*.c.o | awk '$2 == "T" { print $3 }' | sort -u > "$W/defined"
undef=$(for s in $sites; do nm -u "$s" | awk '$2 ~ /^f_.*_original$/ { print $2 }'; done | sort -u | wc -l)
miss=$(comm -23 "$W/needed" "$W/defined" | wc -l)
echo "f_*_original the objects ask for: $(wc -l < "$W/needed") (undefined in the sites file: $undef)" >> "$L"
echo "f_*_original wanted but defined by no object: $miss" >> "$L"
cat "$L"
grep -q ": 0 errors or out-of-scope warnings" "$L" || exit 1
grep -q "^linked:" "$L" || exit 1
grep -q "defined by no object: 0" "$L" || exit 1
exit 0
