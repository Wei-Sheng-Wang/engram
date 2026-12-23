#!/usr/bin/env bash
# Fetch Mooncake's uring reader at a pinned commit and produce patched
# QUEUE_DEPTH variants under build/mooncake/.
set -euo pipefail

REPO="kvcache-ai/Mooncake"
COMMIT="f5990e4fa1b4947eff49cd7c2aa3ec423465be71"

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SHIM_SRC="$ROOT/benchmarks/mooncake_shim"
OUT="$ROOT/build/mooncake"
CACHE="$OUT/.upstream"

# Pinned SHA-256 of the upstream files at COMMIT.
sha256() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

check_sum() {
    local path="$1" want="$2" got
    got="$(sha256 "$path")"
    if [ "$got" != "$want" ]; then
        echo "checksum mismatch: $path" >&2
        echo "  want $want" >&2
        echo "  got  $got" >&2
        exit 1
    fi
}

# fetch <upstream-path> <sha256>: download into cache once, verify every run.
fetch() {
    local p="$1" want="$2" dest="$CACHE/$1"
    if [ ! -f "$dest" ] || [ "$(sha256 "$dest")" != "$want" ]; then
        mkdir -p "$(dirname "$dest")"
        curl -fsSL "https://raw.githubusercontent.com/$REPO/$COMMIT/$p" \
            -o "$dest.tmp"
        mv "$dest.tmp" "$dest"
    fi
    check_sum "$dest" "$want"
}

F_URING="mooncake-store/src/uring_file.cpp"
F_IFACE="mooncake-store/include/file_interface.h"
F_SUBMIT="mooncake-store/src/uring_submit.h"
F_HOOKS="mooncake-store/src/uring_test_hooks.h"
F_POSIX="mooncake-store/src/posix_file.cpp"
F_IOVEC="mooncake-store/src/iovec_cursor.h"

fetch "$F_URING" "6503df53a9d1ae1c76277b69a7109287503cc50f7335bba1e8310c75d19cc528"
fetch "$F_IFACE" "79fcfff711095526a979cda244ad849af82a2aaf541e6318fc1cb5ca11088f7f"
fetch "$F_SUBMIT" "a16ee0a7d9eb7a8a08ff12961f557d56e485a4aecffdca0c6a59c2163229e6fd"
fetch "$F_HOOKS" "5ef41437bf1032d2771d4188123bc28b3385ac4d48f950411534e0aa3e864735"
fetch "$F_POSIX" "904ade1a21bd07d2596eaa55d6521440fa47375497611d2649d7dd3907088cfc"
fetch "$F_IOVEC" "5dc57f25eeb945f85f9331aa5cc44c4c35ad0ca067f5e451b2c9475b42856ef3"

# Unmodified sources, mirroring upstream relative layout.
mkdir -p "$OUT/include" "$OUT/src" "$OUT/shim"
cp "$CACHE/$F_IFACE" "$OUT/include/file_interface.h"
cp "$CACHE/$F_SUBMIT" "$OUT/src/uring_submit.h"
cp "$CACHE/$F_HOOKS" "$OUT/src/uring_test_hooks.h"
cp "$CACHE/$F_POSIX" "$OUT/src/posix_file.cpp"
cp "$CACHE/$F_IOVEC" "$OUT/src/iovec_cursor.h"

# Shim headers replace types.h and mutex.h; placed first on the include path.
cp "$SHIM_SRC/types.h" "$SHIM_SRC/mutex.h" "$OUT/shim/"

# uring_file.cpp hard-codes QUEUE_DEPTH = 32. BATCH_INDEX_BITS is 8, so
# BATCH_INDEX_MASK is 255 and the static_assert allows at most 255; 255 is
# the largest patched depth. Each variant changes only this one line.
BASE_LINE="    static constexpr unsigned QUEUE_DEPTH = 32;"
for depth in 32 64 128 255; do
    mkdir -p "$OUT/d$depth"
    if [ "$depth" = 32 ]; then
        cp "$CACHE/$F_URING" "$OUT/d32/uring_file.cpp"
    else
        python3 - "$CACHE/$F_URING" "$OUT/d$depth/uring_file.cpp" \
            "$BASE_LINE" "    static constexpr unsigned QUEUE_DEPTH = $depth;" <<'PY'
import sys
src, dst, old, new = sys.argv[1:5]
text = open(src).read()
count = text.count(old)
if count != 1:
    sys.exit(f"patch failed: expected 1 match for {old!r}, found {count}")
out = text.replace(old, new)
if sum(a != b for a, b in zip(text.splitlines(), out.splitlines())) != 1:
    sys.exit("patch failed: more than one line differs")
open(dst, "w").write(out)
PY
    fi
    # Guard against a silently reverted patch.
    if ! grep -qF "QUEUE_DEPTH = $depth;" "$OUT/d$depth/uring_file.cpp"; then
        echo "QUEUE_DEPTH = $depth missing from d$depth/uring_file.cpp" >&2
        exit 1
    fi
done

echo "Mooncake $COMMIT fetched into $OUT"
for depth in 32 64 128 255; do
    echo "  d$depth: QUEUE_DEPTH=$(grep -oE 'QUEUE_DEPTH = [0-9]+;' "$OUT/d$depth/uring_file.cpp" | head -1)"
done
