#!/usr/bin/env python3
"""Print Markdown tables from run_rfc.sh results: median across repeats with min/max."""
import json
import statistics
import sys

METRICS = [
    ("p50_ms", "p50 ms", 1, 2),
    ("p99_ms", "p99 ms", 1, 2),
    ("max_ms", "max ms", 1, 2),
    ("late_share", "late %", 0.01, 2),
    ("start_lag_p99_ms", "start lag p99 ms", 1, 3),
    ("read_cpu_ms_per_batch", "read cpu ms/batch", 1, 2),
    ("rss_bytes", "peak RSS GiB", 1024**3, 2),
]


def load(path):
    rows = []
    for ln in open(path):
        ln = ln.strip()
        if ln:
            rows.append(json.loads(ln))
    return rows


def fmt(v, scale, digits):
    if v is None:
        return "n/a"
    v = v / scale if scale else v
    return f"{v:.{digits}f}"


def agg(rows, key, scale, digits):
    vals = [r[key] for r in rows if r.get(key) is not None]
    if not vals:
        return "n/a"
    med = statistics.median(vals)
    if len(vals) == 1:
        return fmt(med, scale, digits)
    return f"{fmt(med, scale, digits)} ({fmt(min(vals), scale, digits)}..{fmt(max(vals), scale, digits)})"


def section_table(rows, cols, label):
    print(f"## {label}\n")
    hdr = ["config", "repeats"]
    for _, h, _, _ in cols:
        hdr.append(h)
    print("| " + " | ".join(hdr) + " |")
    print("|" + "|".join(["---"] * len(hdr)) + "|")
    for cfg in sorted({r.get("config", "?") for r in rows}):
        sub = [r for r in rows if r.get("config") == cfg]
        reps = sorted({r.get("repeat") for r in sub})
        n = f"{len(reps)}"
        if len(reps) < 3:
            n += " **<3**"
        cells = [cfg, n]
        for key, _, scale, digits in cols:
            cells.append(agg(sub, key, scale, digits))
        print("| " + " | ".join(cells) + " |")
    print()


def main():
    if len(sys.argv) != 2:
        print("usage: summarize_rfc.py RESULTS.jsonl", file=sys.stderr)
        return 2
    rows = load(sys.argv[1])
    if not rows:
        print("no results", file=sys.stderr)
        return 1

    prefill_cols = [("prefill_inflight", "prefill in flight", 1, 0)] + METRICS + [
        ("prefill_reads_per_s", "prefill reads/s", 1, 0), ("prefill_chunk_ms", "prefill chunk ms", 1, 0)]

    for sec, label in (("decode", "Decode"), ("prefill", "Decode with prefill")):
        sub = [r for r in rows if r.get("section") == sec]
        if not sub:
            continue
        if sec == "prefill":
            sub.sort(key=lambda r: (r.get("config", ""), r.get("prefill_inflight", 0)))
            for u in sorted({r.get("config", "").split("u=")[-1] for r in sub}):
                part = [r for r in sub if r.get("config", "").endswith(f"u={u}")]
                if part:
                    section_table(part, prefill_cols, f"{label} unique={u}")
            continue
        for b in (1536, 3072):
            part = [r for r in sub if r.get("batch_rows") == b]
            if part:
                section_table(part, METRICS, f"{label} {b} rows")

    mm = [r for r in rows if r.get("section") == "mmap"]
    if mm:
        cols = [
            *METRICS[:-1],
            ("page_cache_bytes", "page cache GiB", 1024**3, 2),
            ("memory_peak_bytes", "cgroup peak GiB", 1024**3, 2),
            ("major_faults", "major faults", 0, 0),
        ]
        section_table(mm, cols, "Mmap")

    fio = [r for r in rows if r.get("section") == "fio"]
    if fio:
        cols = [
            ("iops", "IOPS", 0, 0),
            ("bw_mib_s", "MiB/s", 0, 0),
            ("p50_ms", "p50 ms", 1, 4),
            ("p99_ms", "p99 ms", 1, 4),
        ]
        section_table(fio, cols, "fio 4k random read")

    missing = sum(1 for r in rows if r.get("p99_ms") is None)
    if missing:
        print(f"note: {missing} lines have no p99 (fewer than 1,000 batches); shown as n/a")
    short_rep = sorted({r.get("config", "?") for r in rows
                        if r.get("section") in ("decode", "prefill", "mmap")
                        and len({x.get("repeat") for x in rows
                                 if x.get("config") == r.get("config")
                                 and x.get("section") == r.get("section")}) < 3})
    if short_rep:
        print("fewer than 3 repeats: " + ", ".join(short_rep))
    return 0


if __name__ == "__main__":
    sys.exit(main())
