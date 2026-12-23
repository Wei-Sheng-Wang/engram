# Engram NVMe benchmark

Can one local NVMe drive serve DeepSeek-V4.1-Flash's layer-14 Engram table fast enough for decode?

This is a storage test only. There is no GPU and no real model.

## What it tests

- **Table:** 384,000,000 rows of 264 bytes, packed 15 to a 4 KiB block (about 98 GiB on disk). The rows are generated, so every byte can be checked after a read.
- **Decode:** each step reads 3,072 random rows (128 sessions, 24 rows each). A new step starts every 30 ms. The time runs from the scheduled start until all rows are copied out in host memory.
- **Deadline:** 9.35 ms, the layer-14 figure measured by [SlackTier](https://arxiv.org/abs/2611.13413) on 4x H200 with 128 sessions. This repo does not measure it.
- **Prefill:** in some runs, extra threads read rows for 8,192-token chunks nonstop from the same drive.

## Results

AWS `i7i.4xlarge`, one local NVMe drive, 23 December 2026. Each number is the median of 3 runs of 1,000 steps.

| Reader | p50 | p99 | Page cache used |
| :--- | :--- | :--- | :--- |
| Mooncake `UringFile`, 16 threads | 5.4 ms | 5.8 ms | 0 |
| Mooncake `UringFile`, 4 threads | 8.5 ms | 9.6 ms | 0 |
| `mmap`, 128 threads, no memory limit | 5.3 ms | 6.6 ms | 22.7 GiB |
| `mmap`, 128 threads, 8 GiB memory limit | 8.1 ms | 13.7 ms | 7.5 GiB |

With prefill on the same drive, `UringFile` with 16 decode threads, and 33% of each chunk's rows read:

| Prefill reads in flight | Decode p99 | Prefill reads/s |
| :--- | :--- | :--- |
| 0 | 5.8 ms | 0 |
| 64 | 6.3 ms | 257K |
| 128 | 6.9 ms | 377K |
| 256 | 8.3 ms | 496K |
| 512 | 12.4 ms | 524K |

All 379,939,047 rows checked were correct. That is every measured decode row and a 2% sample of prefill rows.

`UringFile` is Mooncake's own code at commit `f5990e4f`, with its queue depth of 32. The build also makes copies with only the queue depth changed (64, 128 and 255). Those are labelled `mc64`, `mc128` and `mc255` in the results, and the original is `mc32`. Two small headers in `benchmarks/mooncake_shim/` stand in for Mooncake's `types.h` and `mutex.h`, so the reader builds without the rest of Mooncake.

## Not tested

- GPU copy time or a full model
- Several processes sharing one drive
- Time to first token
- Other drives or machines

## Files

- `benchmarks/engram_rows_bench.cpp`: the benchmark
- `benchmarks/fetch_mooncake.sh`: downloads the Mooncake reader and verifies checksums
- `benchmarks/run_rfc.sh`: runs the full set of tests
- `benchmarks/summarize_rfc.py`: prints the result tables
- `results/2026-12-23-i7i.4xlarge/results.jsonl`: one line per run, 124 benchmark runs and 3 `fio` runs
- `results/2026-12-23-i7i.4xlarge/fio-block-size/`: separate `fio` runs with 512-byte, 1 KiB and 4 KiB reads

Print the full tables:

```bash
python3 benchmarks/summarize_rfc.py results/2026-12-23-i7i.4xlarge/results.jsonl
```

## Run it

You need Linux, a C++20 compiler, `pkg-config`, `liburing-dev`, `libgoogle-glog-dev`, `fio`, `curl`, `python3`, and `sudo` without a password. The script uses `sudo` to clear the page cache, raise the locked-memory limit and set the `mmap` memory limit.

```bash
make -C benchmarks all mooncake

# Quick check with a small table
bash benchmarks/run_rfc.sh /mnt/nvme/small.bin out-smoke --smoke

# Full run: writes a table of about 98 GiB and takes about 80 minutes
bash benchmarks/run_rfc.sh /mnt/nvme/table.bin out-full
```

The full run expects an AWS instance-store drive. Add `--allow-any-disk` to use another drive.

## Notes

AI tools were used to write this benchmark and README.

The Mooncake source is downloaded at build time and is not included here. It has its own Apache 2.0 license. This repo is also under Apache 2.0.
