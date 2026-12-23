#!/usr/bin/env bash
# Run the NVMe row-read benchmark matrix for the Mooncake RFC.
# Usage: run_rfc.sh TABLE OUTDIR [--smoke] [--dry-run] [--allow-any-disk]
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
BIN="$BUILD/engram_rows_bench"
FULL_ROWS=384000000
SMOKE_ROWS=3000000
MEM_LIMIT_GIB=8

SMOKE=0
DRY=0
ALLOW_ANY=0
POS=()

for arg in "$@"; do
    case "$arg" in
        --smoke) SMOKE=1 ;;
        --dry-run) DRY=1 ;;
        --allow-any-disk) ALLOW_ANY=1 ;;
        -h|--help) echo "usage: $0 TABLE OUTDIR [--smoke] [--dry-run] [--allow-any-disk]"; exit 0 ;;
        -*) echo "error: unknown option $arg" >&2; exit 2 ;;
        *) POS+=("$arg") ;;
    esac
done
if [ "${#POS[@]}" -ne 2 ]; then
    echo "usage: $0 TABLE OUTDIR [--smoke] [--dry-run] [--allow-any-disk]" >&2
    exit 2
fi

TABLE="${POS[0]}"
OUTDIR="${POS[1]}"
RESULTS="$OUTDIR/results.jsonl"

if [ "$SMOKE" = 1 ]; then
    ROWS=$SMOKE_ROWS; BATCHES=50; WARMUP=5; REPEATS=1; FIO_RUNTIME=5; MMAP_WARMUP=50
else
    ROWS=$FULL_ROWS; BATCHES=1000; WARMUP=5; REPEATS=3; FIO_RUNTIME=30; MMAP_WARMUP=1200
fi
INTERVAL_MS=30
row_groups=$(( (ROWS + 14) / 15 ))
EXPECTED_BYTES=$(( row_groups * 4096 ))

if [ "$DRY" = 0 ]; then
    if [ "$(uname -s)" != "Linux" ]; then
        echo "error: this script runs on Linux; use --dry-run elsewhere" >&2
        exit 1
    fi
    if ! command -v python3 >/dev/null 2>&1; then
        echo "error: python3 is required" >&2
        exit 1
    fi
    if ! sudo -n true 2>/dev/null; then
        echo "error: password-less sudo is required (sudo -n true failed)" >&2
        exit 1
    fi
    sudo prlimit --pid $$ --memlock=unlimited
fi

check_disk() {
    local dir src dev disk model
    dir="$(dirname "$TABLE")"
    while [ ! -e "$dir" ] && [ "$dir" != "/" ]; do dir="$(dirname "$dir")"; done
    src="$(findmnt -no SOURCE --target "$dir" 2>/dev/null || true)"
    if [ -z "$src" ] || [ "$src" = "tmpfs" ]; then
        echo "error: cannot find block device for $dir" >&2; exit 1
    fi
    dev="$(readlink -f "$src")"
    disk="$(lsblk -no PKNAME "$dev" 2>/dev/null | head -1 || true)"
    disk="${disk:-$(basename "$dev")}"
    model="$(cat "/sys/block/$disk/device/model" 2>/dev/null || true)"
    case "$dev" in *nvme*) ;; *)
        echo "error: $dir is on $dev, not NVMe (use --smoke or --allow-any-disk)" >&2; exit 1 ;;
    esac
    case "$model" in *"Instance Storage"*) ;; *)
        echo "error: $disk model '$model' is not instance store (use --smoke or --allow-any-disk)" >&2; exit 1 ;;
    esac
}

if [ "$SMOKE" = 0 ] && [ "$ALLOW_ANY" = 0 ] && [ "$DRY" = 0 ]; then
    check_disk
fi
if [ "$SMOKE" = 0 ] && [ "$DRY" = 0 ] && [ ! -x "$BIN" -o ! -x "$BUILD/engram_rows_bench_mc32" ]; then
    echo "error: build first (make -C benchmarks all mooncake)" >&2; exit 1
fi

# GNU stat first: its -f means "file system" and prints to stdout even on failure.
file_size() { stat -c '%s' "$1" 2>/dev/null || stat -f '%z' "$1" 2>/dev/null || echo 0; }

NEED_CREATE=0
if [ ! -e "$TABLE" ]; then
    NEED_CREATE=1
else
    have=$(file_size "$TABLE")
    if [ "$have" != "$EXPECTED_BYTES" ]; then
        if [ "$SMOKE" = 1 ]; then
            TABLE="${TABLE}.smoke"
            have=$(file_size "$TABLE")
            [ "$have" = "$EXPECTED_BYTES" ] || NEED_CREATE=1
        else
            echo "error: $TABLE has $have bytes, expected $EXPECTED_BYTES for $ROWS rows" >&2
            exit 1
        fi
    fi
fi

if [ "$DRY" = 0 ] && [ -s "$RESULTS" ]; then
    echo "error: $RESULTS already has results; use a new output directory" >&2
    exit 1
fi
mkdir -p "$OUTDIR"
[ "$DRY" = 1 ] || touch "$RESULTS"

RUNS=0
EST_S=0
say() { printf '%s\n' "$@"; }

q() {
    local out="" a
    for a in "$@"; do
        if [[ "$a" =~ ^[A-Za-z0-9_./=:+-]+$ ]]; then out+="$a "
        else out+="'${a//\'/\'\\\'\'}' "; fi
    done
    printf '%s' "${out% }"
}

# --- environment -----------------------------------------------------------
record_env() {
    local f="$OUTDIR/env.txt"
    if [ "$DRY" = 1 ]; then
        say "# record date, kernel, cpu, ram, drive model, liburing, git commit -> $f"
        local d
        for d in 128 512 1024; do
            say "$(q fio --name=rfc --filename="$TABLE" --rw=randread --bs=4k --direct=1 --readonly --ioengine=io_uring --numjobs=4 --iodepth=$(( d / 4 )) --runtime=$FIO_RUNTIME --time_based --group_reporting --output-format=json '|' append "$RESULTS")  # depth $d"
        done
        return
    fi
    {
        echo "date: $(date -Is)"
        echo "kernel: $(uname -a)"
        echo "cpu: $(lscpu | grep -E 'Model name|^CPU\(s\)' | tr -s ' ')"
        echo "ram: $(free -g | awk '/^Mem:/{print $2" GiB"}')"
        echo "disks:"; lsblk -d -o NAME,SIZE,MODEL 2>/dev/null || true
        echo "drive: $(findmnt -no SOURCE --target "$(dirname "$TABLE")" 2>/dev/null || echo unknown)"
        echo "liburing: $(pkg-config --modversion liburing 2>/dev/null || echo unknown)"
        echo "git: ${GIT_COMMIT:-$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)}"
    } > "$f"
    local d
    for d in 128 512 1024; do
        sync
        sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'
        say "fio depth $d"
        fio --name=rfc --filename="$TABLE" --rw=randread --bs=4k --direct=1 \
            --readonly --ioengine=io_uring --numjobs=4 --iodepth=$(( d / 4 )) --runtime=$FIO_RUNTIME \
            --time_based --group_reporting --output-format=json > "$OUTDIR/fio_d$d.json" < /dev/null
        python3 - "$OUTDIR/fio_d$d.json" "$d" <<'PY' >> "$RESULTS"
import json, sys
r = json.load(open(sys.argv[1]))["jobs"][0]["read"]
print(json.dumps({
    "section": "fio", "config": f"4k randread depth {sys.argv[2]}", "repeat": 1,
    "prefill_inflight": 0, "memory_limit_gib": None,
    "iops": r["iops"], "bw_mib_s": r["bw_bytes"] / (1024 * 1024),
    "p50_ms": r["clat_ns"]["percentile"]["50.000000"] / 1e6,
    "p99_ms": r["clat_ns"]["percentile"]["99.000000"] / 1e6,
}))
PY
    done
}

# --- one benchmark run -----------------------------------------------------
# Globals set by the caller: SEC CFG INFLIGHT MEMGIB NREG BIN READER SEED ARGS

label_json() {
    python3 - "$1" "$SEC" "$CFG" "$REP" "$INFLIGHT" "$MEMGIB" "$NREG" "$BATCHES" "$OUTDIR/peak.txt" <<'PY'
import json, sys
path, sec, cfg, rep, infl, memgib, expect_reg, batches, peak_path = sys.argv[1:10]
d = json.loads(open(path).readline())
d["section"] = sec
d["config"] = cfg
d["repeat"] = int(rep)
d["prefill_inflight"] = int(infl)
d["memory_limit_gib"] = int(memgib) if memgib else None
d.setdefault("p99_ms", None)
if d.get("prefill_threads"):
    d["prefill_reads_per_s"] = d["prefill"]["reads_per_s"]
    d["prefill_chunk_ms"] = d["prefill"]["chunk_ms"]
try:
    d["memory_peak_bytes"] = int(open(peak_path).read())
except (OSError, ValueError):
    d["memory_peak_bytes"] = None
if memgib and d.get("page_cache_bytes", 0) < 7 * 1024**3:
    print(f"warning: page cache {d.get('page_cache_bytes', 0) / 1024**3:.2f} GiB; the limit was not reached", file=sys.stderr)
d["short_batches"] = d.get("batches", 0) < int(batches)
bad = []
if expect_reg == "1" and d.get("reader") == "mooncake" and d.get("registered") is False:
    bad.append("registered=false")
if d.get("mismatches", 0) or d.get("short_reads", 0) or d.get("errors", 0):
    bad.append("mismatch or short read")
if d.get("prefill", {}).get("mismatches", 0):
    bad.append("prefill mismatch")
with open(path, "w") as f:
    f.write(json.dumps(d) + "\n")
if bad:
    print("error: " + "; ".join(bad), file=sys.stderr)
    sys.exit(1)
PY
}

run_bench() {
    local raw="$OUTDIR/raw_$RUNS.json"
    local cmd=(${MEMCMD[@]+"${MEMCMD[@]}"} "$BINPATH" "${RUNARGS[@]}")
    if [ "$DRY" = 1 ]; then
        local show=("${cmd[@]}")
        local i
        for (( i=0; i<${#show[@]}; i++ )); do
            case "${show[$i]}" in
                "$BIN"|"$BUILD"/*) show[$i]="build/$(basename "${show[$i]}")" ;;
            esac
        done
        say "$(q "${show[@]}")"
        EST_S=$((EST_S + RUN_EST))
        return
    fi
    sync
    sudo sh -c 'echo 3 > /proc/sys/vm/drop_caches'
    say "run $RUNS $SEC/$CFG (repeat $REP)"
    rm -f "$OUTDIR/peak.txt"
    if ! "${cmd[@]}" > "$raw" < /dev/null; then
        echo "error: run $RUNS failed; stopping" >&2
        exit 1
    fi
    label_json "$raw" || exit 1
    cat "$raw" >> "$RESULTS"
}

# --- specs and matrix ------------------------------------------------------
# A spec line is TAB-separated:
# section config inflight memgib noreg binary reader args...
emit() {
    local sec="$1" cfg="$2" infl="$3" mem="$4" noreg="$5" bin="$6" reader="$7"; shift 7
    printf '%s|%s|%s|%s|%s|%s|%s|%s\n' \
        "$sec" "$cfg" "$infl" "$mem" "$noreg" "$bin" "$reader" "$*"
}

build_matrix() {
    local b t d u total pt
    for b in 1536 3072; do
        for t in 4 8 16; do
            emit decode "mc32 x $t" 0 "" 1 "$BUILD/engram_rows_bench_mc32" mooncake \
                --batch-rows "$b" --threads "$t"
        done
        if [ "$b" = 3072 ]; then
            for d in 64 128 255; do
                emit decode "mc$d x 4" 0 "" 1 "$BUILD/engram_rows_bench_mc$d" mooncake \
                    --batch-rows "$b" --threads 4
            done
            emit decode "refill 4 x 64" 0 "" 1 "$BIN" refill --batch-rows "$b" --threads 4 --depth 64
            emit decode "refill 4 x 128" 0 "" 1 "$BIN" refill --batch-rows "$b" --threads 4 --depth 128
            emit decode "refill 4 x 255" 0 "" 1 "$BIN" refill --batch-rows "$b" --threads 4 --depth 255
            emit decode "refill 16 x 32" 0 "" 1 "$BIN" refill --batch-rows "$b" --threads 16 --depth 32
        fi
        emit decode "pread x 128" 0 "" 1 "$BIN" pread --batch-rows "$b" --threads 128
    done
    if [ "$REP" = 1 ]; then
        emit decode "mc32 x 16 no-register" 0 "" 0 "$BUILD/engram_rows_bench_mc32" mooncake \
            --batch-rows 3072 --threads 16 --no-register
    fi
    for u in 0.33 0.71; do
        for total in 64 128 256 512; do
            pt=$(( total / 32 ))
            emit prefill "mc32 x 16 prefill $pt x 32 u=$u" "$total" "" 1 \
                "$BUILD/engram_rows_bench_mc32" mooncake --batch-rows 3072 --threads 16 \
                --prefill-threads "$pt" --prefill-unique "$u"
            if [ "$total" -ge 128 ]; then
                pt=$(( total / 128 ))
                emit prefill "mc128 x 4 prefill $pt x 128 u=$u" "$total" "" 1 \
                    "$BUILD/engram_rows_bench_mc128" mooncake --batch-rows 3072 --threads 4 \
                    --prefill-threads "$pt" --prefill-unique "$u"
            fi
            if [ "$total" = 64 ]; then
                emit prefill "refill 4 x 128 prefill 1 x 64 u=$u" "$total" "" 1 \
                    "$BIN" refill --batch-rows 3072 --threads 4 --depth 128 \
                    --prefill-threads 1 --prefill-depth 64 --prefill-unique "$u"
            else
                pt=$(( total / 128 ))
                emit prefill "refill 4 x 128 prefill $pt x 128 u=$u" "$total" "" 1 \
                    "$BIN" refill --batch-rows 3072 --threads 4 --depth 128 \
                    --prefill-threads "$pt" --prefill-depth 128 --prefill-unique "$u"
            fi
        done
    done
    for t in 16 128; do
        emit mmap "mmap x $t capped ${MEM_LIMIT_GIB}G" 0 "$MEM_LIMIT_GIB" 1 "$BIN" mmap \
            --batch-rows 3072 --threads "$t"
        emit mmap "mmap x $t uncapped" 0 "" 1 "$BIN" mmap --batch-rows 3072 --threads "$t"
    done
}

# Parse one spec line into globals and build the full command.
load_spec() {
    local sec cfg infl mem noreg bin reader rest
    IFS='|' read -r sec cfg infl mem noreg bin reader rest <<< "$1"
    SEC="$sec"; CFG="$cfg"; INFLIGHT="$infl"; MEMGIB="$mem"; NREG="$noreg"
    BINPATH="$bin"; READER="$reader"
    read -r -a RUNARGS <<< "$rest"
    RUNS=$((RUNS + 1))
    local warm="$WARMUP"
    if [ "$sec" = mmap ]; then warm=$MMAP_WARMUP; fi
    RUNARGS+=(--seed $(( 1000 + REP * 100 + RUNS )) --batches "$BATCHES"
              --warmup-batches "$warm" --file "$TABLE" --rows "$ROWS"
              --reader "$READER" --interval-ms "$INTERVAL_MS")
    MEMCMD=()
    UNIT=""
    if [ -n "$mem" ]; then
        UNIT="rfc-mmap-$$-$RUNS"
        MEMCMD=(sudo systemd-run --unit="$UNIT" --wait --pipe -q
                "--uid=$(id -un)" "--gid=$(id -gn)"
                -p "MemoryMax=${mem}G" -p "MemorySwapMax=0" -p "MemoryAccounting=yes" -- bash -c
                '"$@"; rc=$?; cat "/sys/fs/cgroup$(cut -d: -f3 /proc/self/cgroup)/memory.peak" > "$0" 2>/dev/null; exit $rc'
                "$OUTDIR/peak.txt")
    fi
    RUN_EST=$(( (BATCHES + warm) * INTERVAL_MS / 1000 + 4 ))
}

main() {
    if [ "$NEED_CREATE" = 1 ]; then
        say "# create table $TABLE ($ROWS rows, $EXPECTED_BYTES bytes, ~$(( EXPECTED_BYTES / 1024 / 1024 / 1024 )) GiB)"
        if [ "$DRY" = 1 ]; then
            say "$(q "$BIN" --create --file "$TABLE" --rows "$ROWS")"
        else
            "$BIN" --create --file "$TABLE" --rows "$ROWS"
        fi
    elif [ "$DRY" = 1 ]; then
        say "# reuse existing table $TABLE"
    fi

    record_env

    local r
    local runs_total=0 est=$(( FIO_RUNTIME * 3 + 10 )) n_all n_mmap
    [ "$NEED_CREATE" = 0 ] || est=$(( est + 120 ))
    for (( r=1; r<=REPEATS; r++ )); do
        n_all=$(REP=$r build_matrix | grep -c .)
        n_mmap=$(REP=$r build_matrix | grep -c '^mmap|')
        runs_total=$(( runs_total + n_all ))
        est=$(( est + (n_all - n_mmap) * ((BATCHES + WARMUP) * INTERVAL_MS / 1000 + 4)
                    + n_mmap * ((BATCHES + MMAP_WARMUP) * INTERVAL_MS / 1000 + 4) ))
    done
    say "### total: $runs_total benchmark runs, estimated $(( (est + 59) / 60 )) min"
    for (( r=1; r<=REPEATS; r++ )); do
        REP=$r
        local lines
        lines="$(build_matrix)"
        if [ "$SMOKE" = 0 ]; then
            lines="$(printf '%s\n' "$lines" | python3 -c '
import random, sys
lines = sys.stdin.read().splitlines()
random.Random(20261223 + int(sys.argv[1])).shuffle(lines)
print("\n".join(lines))
' "$r")"
        fi
        local n
        n=$(printf '%s\n' "$lines" | grep -c .)
        say "### repeat $r: $n runs"
        local line
        while IFS= read -r line; do
            [ -n "$line" ] || continue
            load_spec "$line"
            run_bench
        done <<< "$lines"
    done

    if [ "$DRY" = 1 ]; then
        say "$(q python3 "$ROOT/benchmarks/summarize_rfc.py" "$RESULTS")"
    else
        python3 "$ROOT/benchmarks/summarize_rfc.py" "$RESULTS"
    fi
}

main "$@"
