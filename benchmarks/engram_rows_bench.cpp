// NVMe row-read benchmark for the DeepSeek-V4.1 layer-14 Engram table.
// Rows are 264 bytes, packed 15 per 4096-byte block. Decode batches are
// scheduled on a fixed interval and timed from the scheduled start.
//
// Readers: mooncake (UringFile::batch_read, Linux), refill (own io_uring,
// Linux), pread (O_DIRECT / F_NOCACHE), mmap (MADV_RANDOM).

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(HAVE_LIBURING)
#include <liburing.h>
#endif
#if defined(HAVE_MOONCAKE)
#include "file_interface.h"
#endif

namespace {

constexpr size_t kBlockBytes = 4096;
constexpr size_t kRowBytes = 264;
constexpr uint64_t kRowsPerBlock = 15;
constexpr size_t kRowWords = kRowBytes / sizeof(uint64_t);
constexpr uint64_t kPrefillCheckMod = 50;  // check rows where row % 50 == 0 (2%)

uint8_t* g_decode_mc_region = nullptr;
size_t g_decode_mc_stride = 0;

using Clock = std::chrono::steady_clock;

#ifndef MOONCAKE_DEPTH
#define MOONCAKE_DEPTH 32
#endif
// Prefill shares are too big for one call, so each call holds whole groups of the
// ring depth; a partial group would add a wait that Mooncake's code does not need.
constexpr size_t kMcPrefillSliceBlocks = 512 / MOONCAKE_DEPTH * MOONCAKE_DEPTH;
#ifndef MOONCAKE_PATCHED
#define MOONCAKE_PATCHED 0
#endif
#ifndef MOONCAKE_COMMIT
#define MOONCAKE_COMMIT "unknown"
#endif

enum class ReaderKind { kMooncake, kRefill, kPread, kMmap };

struct Options {
    std::string file = "data/engram_table.bin";
    uint64_t rows = 0;
    bool create = false;
    unsigned create_threads = 0;
    ReaderKind reader = ReaderKind::kPread;
    std::string reader_name = "pread";
    uint64_t batch_rows = 1536;
    unsigned threads = 4;
    uint64_t batches = 100;
    uint64_t warmup_batches = 5;
    uint64_t seed = 42;
    unsigned depth = 64;
    double interval_ms = 30.0;
    double deadline_ms = 9.35;
    unsigned prefill_threads = 0;
    uint64_t prefill_chunk_rows = 196608;
    double prefill_unique = 1.0;
    unsigned prefill_depth = 64;
    bool no_register = false;
};

[[noreturn]] void die(const std::string& what) {
    std::fprintf(stderr, "error: %s: %s\n", what.c_str(), std::strerror(errno));
    std::exit(1);
}

[[noreturn]] void fail(const std::string& msg) {
    std::fprintf(stderr, "error: %s\n", msg.c_str());
    std::exit(2);
}

[[noreturn]] void usage(const char* argv0, int code) {
    std::fprintf(code == 0 ? stdout : stderr,
                 "usage: %s --file PATH --rows N [options]\n"
                 "  --create                 write a new table file, then exit\n"
                 "  --create-threads N       threads used by --create (default: hardware)\n"
                 "  --reader NAME            mooncake|refill|pread|mmap (default: pread)\n"
                 "  --batch-rows N           rows per decode batch (default: 1536)\n"
                 "  --threads N              decode worker threads (default: 4)\n"
                 "  --batches N              measured decode batches (default: 100)\n"
                 "  --warmup-batches N       warm-up batches before timing (default: 5)\n"
                 "  --seed N                 row-id RNG seed (default: 42)\n"
                 "  --depth N                refill: reads in flight per thread (default: 64);\n"
                 "                           prefill: reads in flight per prefill refill thread\n"
                 "  --interval-ms F          scheduled batch spacing; 0 = back to back (default: 30)\n"
                 "  --deadline-ms F          late-batch threshold in ms (default: 9.35)\n"
                 "  --prefill-threads N      concurrent prefill threads, 0 = off (default: 0)\n"
                 "  --prefill-chunk-rows N   rows per prefill chunk (default: 196608)\n"
                 "  --prefill-unique F       fraction of chunk rows read (default: 1.0)\n"
                 "  --prefill-depth N        prefill reads in flight per thread (default: 64)\n"
                 "  --no-register            mooncake: skip register_global_buffer\n"
                 "\n"
                 "The file must be created with --create and match --rows (size = ceil(rows/15)*4096).\n"
                 "Prefill rows are checked for row mod %" PRIu64 " == 0 (2%% of rows).\n",
                 argv0, kPrefillCheckMod);
    std::exit(code);
}

// --- row content -----------------------------------------------------------

uint64_t splitmix_next(uint64_t& s) {
    uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

uint64_t row_seed(uint64_t row) { return row * 0xD1B54A32D192ED03ULL ^ 0x94D049BB133111EBULL; }

void fill_row(uint64_t row, uint8_t* dst) {
    uint64_t s = row_seed(row);
    for (size_t i = 0; i < kRowWords; ++i) {
        const uint64_t w = splitmix_next(s);
        for (size_t b = 0; b < 8; ++b) dst[i * 8 + b] = static_cast<uint8_t>(w >> (8 * b));
    }
}

bool row_matches(uint64_t row, const uint8_t* src) {
    uint64_t s = row_seed(row);
    for (size_t i = 0; i < kRowWords; ++i) {
        const uint64_t w = splitmix_next(s);
        for (size_t b = 0; b < 8; ++b) {
            if (src[i * 8 + b] != static_cast<uint8_t>(w >> (8 * b))) return false;
        }
    }
    return true;
}

uint64_t file_bytes_for_rows(uint64_t rows) {
    return ((rows + kRowsPerBlock - 1) / kRowsPerBlock) * kBlockBytes;
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

int64_t thread_cpu_ns() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

Clock::time_point tp_from_ns(int64_t ns) {
    return Clock::time_point(std::chrono::nanoseconds(ns));
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('"');
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out += buf;
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

void create_table(const Options& opt) {
    const uint64_t blocks_total = (opt.rows + kRowsPerBlock - 1) / kRowsPerBlock;
    const uint64_t bytes = blocks_total * kBlockBytes;
    std::fprintf(stderr, "creating %s: %" PRIu64 " rows, %" PRIu64 " bytes (%" PRIu64 " MiB)\n",
                 opt.file.c_str(), opt.rows, bytes, bytes >> 20);
    if (bytes == 0) fail("table size is zero");

    const unsigned nthreads = opt.create_threads ? opt.create_threads
                                                 : std::max(1u, std::thread::hardware_concurrency());
    const size_t slash = opt.file.find_last_of('/');
    if (slash != std::string::npos) mkdir(opt.file.substr(0, slash).c_str(), 0755);
    int fd = open(opt.file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) die("open " + opt.file + " for create");
    if (ftruncate(fd, static_cast<off_t>(bytes)) != 0) die("ftruncate");

    const uint64_t blocks_per_thread = (blocks_total + nthreads - 1) / nthreads;
    std::atomic<int> error{0};

    auto worker = [&](unsigned t) {
        const uint64_t lo = static_cast<uint64_t>(t) * blocks_per_thread;
        const uint64_t hi = std::min(blocks_total, lo + blocks_per_thread);
        if (lo >= hi) return;
        constexpr uint64_t kChunkBlocks = 256;  // 1 MiB per write
        std::vector<uint8_t> buf(kChunkBlocks * kBlockBytes, 0);
        uint8_t row[kRowBytes];
        for (uint64_t b = lo; b < hi; b += kChunkBlocks) {
            const uint64_t n = std::min(kChunkBlocks, hi - b);
            std::fill(buf.begin(), buf.begin() + n * kBlockBytes, 0);
            for (uint64_t i = 0; i < n; ++i) {
                const uint64_t row0 = (b + i) * kRowsPerBlock;
                for (uint64_t r = 0; r < kRowsPerBlock; ++r) {
                    if (row0 + r >= opt.rows) break;
                    fill_row(row0 + r, row);
                    std::memcpy(buf.data() + i * kBlockBytes + r * kRowBytes, row, kRowBytes);
                }
            }
            const size_t len = static_cast<size_t>(n * kBlockBytes);
            const off_t off = static_cast<off_t>(b * kBlockBytes);
            if (pwrite(fd, buf.data(), len, off) != static_cast<ssize_t>(len)) {
                std::perror("pwrite");
                error.store(1);
                return;
            }
        }
    };

    std::vector<std::thread> pool;
    for (unsigned t = 1; t < nthreads; ++t) pool.emplace_back(worker, t);
    worker(0);
    for (auto& th : pool) th.join();
    if (error.load() != 0) {
        close(fd);
        fail("create failed");
    }
    if (fsync(fd) != 0) die("fsync");
    close(fd);
}

void check_table_size(const Options& opt) {
    if (opt.rows == 0) fail("--rows is required");
    struct stat st{};
    if (stat(opt.file.c_str(), &st) != 0) die("stat " + opt.file);
    const uint64_t expected = file_bytes_for_rows(opt.rows);
    if (static_cast<uint64_t>(st.st_size) != expected) {
        char msg[256];
        std::snprintf(msg, sizeof(msg),
                      "%s has %lld bytes but --rows %" PRIu64 " needs %" PRIu64 " bytes",
                      opt.file.c_str(), static_cast<long long>(st.st_size), opt.rows, expected);
        fail(msg);
    }
}

double parse_double(const std::string& s, const std::string& name) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (!end || *end != '\0') fail("bad number for " + name + ": " + s);
    return v;
}

Options parse(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") usage(argv[0], 0);
        if (arg == "--create") {
            opt.create = true;
            continue;
        }
        if (arg == "--no-register") {
            opt.no_register = true;
            continue;
        }
        if (i + 1 >= argc) usage(argv[0], 2);
        std::string val = argv[++i];
        if (arg == "--file") opt.file = val;
        else if (arg == "--rows") opt.rows = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--create-threads") opt.create_threads = static_cast<unsigned>(std::strtoul(val.c_str(), nullptr, 10));
        else if (arg == "--reader") {
            opt.reader_name = val;
            if (val == "mooncake") opt.reader = ReaderKind::kMooncake;
            else if (val == "refill") opt.reader = ReaderKind::kRefill;
            else if (val == "pread") opt.reader = ReaderKind::kPread;
            else if (val == "mmap") opt.reader = ReaderKind::kMmap;
            else fail("unknown reader: " + val);
        }
        else if (arg == "--batch-rows") opt.batch_rows = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--threads") opt.threads = static_cast<unsigned>(std::strtoul(val.c_str(), nullptr, 10));
        else if (arg == "--batches") opt.batches = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--warmup-batches") opt.warmup_batches = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--seed") opt.seed = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--depth") opt.depth = static_cast<unsigned>(std::strtoul(val.c_str(), nullptr, 10));
        else if (arg == "--interval-ms") opt.interval_ms = parse_double(val, arg);
        else if (arg == "--deadline-ms") opt.deadline_ms = parse_double(val, arg);
        else if (arg == "--prefill-threads") opt.prefill_threads = static_cast<unsigned>(std::strtoul(val.c_str(), nullptr, 10));
        else if (arg == "--prefill-chunk-rows") opt.prefill_chunk_rows = std::strtoull(val.c_str(), nullptr, 10);
        else if (arg == "--prefill-unique") opt.prefill_unique = parse_double(val, arg);
        else if (arg == "--prefill-depth") opt.prefill_depth = static_cast<unsigned>(std::strtoul(val.c_str(), nullptr, 10));
        else usage(argv[0], 2);
    }
    if (!opt.create) {
        if (opt.rows == 0 || opt.batch_rows == 0 || opt.threads == 0 || opt.batches == 0 || opt.depth == 0)
            usage(argv[0], 2);
        if (opt.prefill_threads > 0 &&
            (opt.prefill_chunk_rows == 0 || opt.prefill_unique <= 0 || opt.prefill_unique > 1.0 ||
             opt.prefill_depth == 0))
            usage(argv[0], 2);
    }
    return opt;
}

// --- slice plans -----------------------------------------------------------

struct RowRef {
    uint32_t out_index;
    uint32_t row_in_block;
    uint64_t row;
};

struct BlockGroup {
    uint64_t block;
    uint32_t ref_begin;
    uint32_t ref_count;
};

struct SlicePlan {
    std::vector<BlockGroup> groups;
    std::vector<RowRef> refs;
    uint64_t rows = 0;

    uint64_t blocks() const { return groups.size(); }
};

SlicePlan build_plan(const uint64_t* rows, size_t n, uint32_t out_base) {
    SlicePlan plan;
    plan.rows = n;
    std::vector<RowRef> refs;
    refs.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const uint64_t r = rows[i];
        refs.push_back({static_cast<uint32_t>(out_base + i), static_cast<uint32_t>(r % kRowsPerBlock), r});
    }
    std::sort(refs.begin(), refs.end(), [](const RowRef& a, const RowRef& b) {
        const uint64_t ba = a.row / kRowsPerBlock;
        const uint64_t bb = b.row / kRowsPerBlock;
        if (ba != bb) return ba < bb;
        return a.out_index < b.out_index;
    });
    plan.refs = std::move(refs);
    for (size_t i = 0; i < plan.refs.size();) {
        const uint64_t block = plan.refs[i].row / kRowsPerBlock;
        size_t j = i + 1;
        while (j < plan.refs.size() && plan.refs[j].row / kRowsPerBlock == block) ++j;
        plan.groups.push_back({block, static_cast<uint32_t>(i), static_cast<uint32_t>(j - i)});
        i = j;
    }
    return plan;
}

void copy_group(const SlicePlan& plan, uint32_t gi, const uint8_t* block, uint8_t* out) {
    const BlockGroup& g = plan.groups[gi];
    for (uint32_t k = g.ref_begin; k < g.ref_begin + g.ref_count; ++k) {
        const RowRef& ref = plan.refs[k];
        std::memcpy(out + static_cast<size_t>(ref.out_index) * kRowBytes,
                    block + static_cast<size_t>(ref.row_in_block) * kRowBytes, kRowBytes);
    }
}

struct ReadStats {
    uint64_t short_reads = 0;
    uint64_t errors = 0;
};

// --- readers ---------------------------------------------------------------

struct ReaderConfig {
    std::string path;
    ReaderKind kind = ReaderKind::kPread;
    unsigned depth = 64;
    uint8_t* mc_slots = nullptr;   // 4096-aligned, mc_slot_count blocks
    size_t mc_slot_count = 0;
    size_t mc_slice_blocks = 1024;  // blocks per batch_read call
    const uint8_t* map_base = nullptr;
};

class BlockReader {
public:
    virtual ~BlockReader() = default;
    // Reads plan.groups[gbegin, gend) once each and copies every referenced row
    // into out[ref.out_index * 264].
    virtual void run(const SlicePlan& plan, uint32_t gbegin, uint32_t gend, uint8_t* out,
                     ReadStats& st) = 0;
};

void* alloc_aligned(size_t bytes) {
    void* p = nullptr;
    if (posix_memalign(&p, kBlockBytes, bytes) != 0) fail("posix_memalign");
    return p;
}

int open_bypass(const std::string& path) {
    int flags = O_RDONLY;
#if defined(O_DIRECT)
    flags |= O_DIRECT;
#endif
    int fd = open(path.c_str(), flags);
    if (fd < 0) {
        if (errno == EINVAL) {
            std::fprintf(stderr, "error: %s does not support O_DIRECT\n", path.c_str());
            std::exit(1);
        }
        die("open " + path);
    }
#if defined(__APPLE__)
    if (fcntl(fd, F_NOCACHE, 1) != 0) die("fcntl(F_NOCACHE)");
#endif
    return fd;
}

class PreadReader : public BlockReader {
public:
    explicit PreadReader(const ReaderConfig& cfg) : fd_(open_bypass(cfg.path)), buf_(static_cast<uint8_t*>(alloc_aligned(kBlockBytes))) {}
    ~PreadReader() override {
        free(buf_);
        if (fd_ >= 0) close(fd_);
    }
    PreadReader(const PreadReader&) = delete;
    PreadReader& operator=(const PreadReader&) = delete;

    void run(const SlicePlan& plan, uint32_t gbegin, uint32_t gend, uint8_t* out, ReadStats& st) override {
        for (uint32_t gi = gbegin; gi < gend; ++gi) {
            const BlockGroup& g = plan.groups[gi];
            const ssize_t n = pread(fd_, buf_, kBlockBytes, static_cast<off_t>(g.block * kBlockBytes));
            if (n != static_cast<ssize_t>(kBlockBytes)) {
                ++st.short_reads;
                continue;
            }
            copy_group(plan, gi, buf_, out);
        }
    }

private:
    int fd_;
    uint8_t* buf_;
};

class MmapReader : public BlockReader {
public:
    explicit MmapReader(const ReaderConfig& cfg) : base_(cfg.map_base) {}
    void run(const SlicePlan& plan, uint32_t gbegin, uint32_t gend, uint8_t* out, ReadStats& st) override {
        (void)st;
        for (uint32_t gi = gbegin; gi < gend; ++gi) {
            const BlockGroup& g = plan.groups[gi];
            copy_group(plan, gi, base_ + g.block * kBlockBytes, out);
        }
    }

private:
    const uint8_t* base_;
};

#if defined(HAVE_LIBURING)
class RefillReader : public BlockReader {
public:
    explicit RefillReader(const ReaderConfig& cfg) : fd_(open_bypass(cfg.path)), depth_(cfg.depth) {
        bufs_ = static_cast<uint8_t*>(alloc_aligned(static_cast<size_t>(depth_) * kBlockBytes));
        const int rc = io_uring_queue_init(depth_, &ring_, 0);
        if (rc < 0) {
            errno = -rc;
            die("io_uring_queue_init (blocked by seccomp?)");
        }
        slot_group_.assign(depth_, 0);
    }
    ~RefillReader() override {
        io_uring_queue_exit(&ring_);
        free(bufs_);
        if (fd_ >= 0) close(fd_);
    }
    RefillReader(const RefillReader&) = delete;
    RefillReader& operator=(const RefillReader&) = delete;

    void run(const SlicePlan& plan, uint32_t gbegin, uint32_t gend, uint8_t* out, ReadStats& st) override {
        const size_t total = gend - gbegin;
        if (total == 0) return;
        std::vector<unsigned> free_slots;
        free_slots.reserve(depth_);
        for (unsigned s = 0; s < depth_; ++s) free_slots.push_back(depth_ - 1 - s);
        size_t next = 0, done = 0;
        while (done < total) {
            while (next < total && !free_slots.empty()) {
                io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
                if (!sqe) break;
                const unsigned s = free_slots.back();
                free_slots.pop_back();
                const uint32_t gi = gbegin + static_cast<uint32_t>(next);
                io_uring_prep_read(sqe, fd_, bufs_ + static_cast<size_t>(s) * kBlockBytes, kBlockBytes,
                                   static_cast<uint64_t>(plan.groups[gi].block * kBlockBytes));
                io_uring_sqe_set_data64(sqe, s);
                slot_group_[s] = gi;
                ++next;
            }
            const int rc = io_uring_submit_and_wait(&ring_, 1);
            if (rc < 0) {
                errno = -rc;
                die("io_uring_submit_and_wait");
            }
            unsigned head = 0, seen = 0;
            io_uring_cqe* cqe = nullptr;
            io_uring_for_each_cqe(&ring_, head, cqe) {
                const unsigned s = static_cast<unsigned>(cqe->user_data);
                if (cqe->res != static_cast<int>(kBlockBytes)) {
                    ++st.short_reads;
                } else {
                    copy_group(plan, slot_group_[s], bufs_ + static_cast<size_t>(s) * kBlockBytes, out);
                }
                free_slots.push_back(s);
                ++done;
                ++seen;
            }
            io_uring_cq_advance(&ring_, seen);
        }
    }

private:
    int fd_;
    unsigned depth_;
    io_uring ring_{};
    uint8_t* bufs_ = nullptr;
    std::vector<uint32_t> slot_group_;
};
#endif

#if defined(HAVE_MOONCAKE)
class MooncakeReader : public BlockReader {
public:
    explicit MooncakeReader(const ReaderConfig& cfg)
        : fd_(open_bypass(cfg.path)), slots_(cfg.mc_slots), slot_count_(cfg.mc_slot_count),
          slice_blocks_(cfg.mc_slice_blocks) {
        file_ = std::make_unique<mooncake::UringFile>(cfg.path, fd_, MOONCAKE_DEPTH, true);
    }
    ~MooncakeReader() override { file_.reset(); }

    void run(const SlicePlan& plan, uint32_t gbegin, uint32_t gend, uint8_t* out, ReadStats& st) override {
        const size_t total = gend - gbegin;
        if (total == 0) return;
        const size_t slice = std::min(slice_blocks_, slot_count_);
        if (slice == 0) fail("mooncake buffer region is empty");
        for (size_t at = 0; at < total; at += slice) {
            const size_t m = std::min(slice, total - at);
            descs_.assign(m, mooncake::UringFile::ReadDesc{});
            for (size_t i = 0; i < m; ++i) {
                mooncake::UringFile::ReadDesc& d = descs_[i];
                d.buf = slots_ + i * kBlockBytes;
                d.len = kBlockBytes;
                d.off = static_cast<off_t>(plan.groups[gbegin + at + i].block * kBlockBytes);
            }
            auto res = file_->batch_read(descs_.data(), static_cast<int>(m));
            if (!res) ++st.errors;
            for (size_t i = 0; i < m; ++i) {
                if (descs_[i].bytes_read != kBlockBytes) {
                    if (res) ++st.short_reads;
                    continue;
                }
                copy_group(plan, static_cast<uint32_t>(gbegin + at + i), slots_ + i * kBlockBytes, out);
            }
        }
    }

private:
    int fd_;
    uint8_t* slots_;
    size_t slot_count_;
    size_t slice_blocks_;
    std::unique_ptr<mooncake::UringFile> file_;
    std::vector<mooncake::UringFile::ReadDesc> descs_;
};
#endif

std::unique_ptr<BlockReader> make_reader(const ReaderConfig& cfg) {
    switch (cfg.kind) {
        case ReaderKind::kPread:
            return std::make_unique<PreadReader>(cfg);
        case ReaderKind::kMmap:
            return std::make_unique<MmapReader>(cfg);
        case ReaderKind::kRefill:
#if defined(HAVE_LIBURING)
            return std::make_unique<RefillReader>(cfg);
#else
            fail("reader 'refill' needs Linux and liburing");
#endif
        case ReaderKind::kMooncake:
#if defined(HAVE_MOONCAKE)
            return std::make_unique<MooncakeReader>(cfg);
#else
            fail("reader 'mooncake' needs Linux, liburing and a mooncake build");
#endif
    }
    fail("unknown reader");
}

// --- plans and execution ---------------------------------------------------

struct PrefillStats {
    uint64_t chunks = 0;
    uint64_t rows = 0;
    uint64_t blocks = 0;
    uint64_t saved = 0;
    uint64_t checked = 0;
    uint64_t mismatches = 0;
    double chunk_ms_sum = 0.0;
};

std::atomic<uint64_t> g_prefill_stop{0};
std::atomic<uint64_t> g_prefill_chunks{0};
std::atomic<uint64_t> g_prefill_rows{0};
std::atomic<uint64_t> g_prefill_blocks{0};
std::atomic<uint64_t> g_prefill_saved{0};
std::atomic<uint64_t> g_prefill_checked{0};
std::atomic<uint64_t> g_prefill_mismatch{0};
std::atomic<uint64_t> g_prefill_ns{0};

void prefill_worker(const Options& opt, uint64_t seed, unsigned tid, const ReaderConfig& base_cfg) {
    ReaderConfig cfg = base_cfg;
    std::unique_ptr<BlockReader> reader = make_reader(cfg);
    const uint64_t unique_rows = std::max<uint64_t>(
        1, static_cast<uint64_t>(std::ceil(static_cast<double>(opt.prefill_chunk_rows) * opt.prefill_unique)));
    std::vector<uint8_t> output(static_cast<size_t>(unique_rows) * kRowBytes);
    std::vector<uint64_t> ids(static_cast<size_t>(unique_rows));
    std::mt19937_64 rng(seed ^ (static_cast<uint64_t>(tid) << 32));
    std::uniform_int_distribution<uint64_t> pick(0, opt.rows - 1);
    ReadStats st;
    while (g_prefill_stop.load(std::memory_order_relaxed) == 0) {
        for (auto& id : ids) id = pick(rng);
        const int64_t t0 = now_ns();
        SlicePlan plan = build_plan(ids.data(), ids.size(), 0);
        st = ReadStats{};
        reader->run(plan, 0, static_cast<uint32_t>(plan.groups.size()), output.data(), st);
        const int64_t t1 = now_ns();
        g_prefill_ns.fetch_add(static_cast<uint64_t>(t1 - t0), std::memory_order_relaxed);
        // Prefill checks a deterministic sample: row % kPrefillCheckMod == 0.
        uint64_t checked = 0, bad = 0;
        for (const auto& ref : plan.refs) {
            if (ref.row % kPrefillCheckMod == 0) {
                ++checked;
                if (!row_matches(ref.row, output.data() + static_cast<size_t>(ref.out_index) * kRowBytes))
                    ++bad;
            }
        }
        g_prefill_chunks.fetch_add(1, std::memory_order_relaxed);
        g_prefill_rows.fetch_add(ids.size(), std::memory_order_relaxed);
        g_prefill_blocks.fetch_add(plan.blocks(), std::memory_order_relaxed);
        g_prefill_saved.fetch_add(ids.size() - plan.blocks(), std::memory_order_relaxed);
        g_prefill_checked.fetch_add(checked, std::memory_order_relaxed);
        g_prefill_mismatch.fetch_add(bad + st.short_reads + st.errors, std::memory_order_relaxed);
    }
}

struct Schedule {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<uint32_t> finished;  // workers done per batch
    std::vector<int64_t> end_ns;     // last worker's completion time per batch
    std::vector<int64_t> start_ns;   // scheduled (or previous end) start per batch
    std::vector<int64_t> lag_ns;     // latest worker's actual start minus start_ns
    double interval_ns = 0.0;
    int64_t t0 = 0;
    unsigned threads = 0;

    Schedule(uint64_t total_batches, double interval_ms, unsigned nthreads)
        : finished(static_cast<size_t>(total_batches), 0),
          end_ns(static_cast<size_t>(total_batches), 0),
          start_ns(static_cast<size_t>(total_batches), 0),
          lag_ns(static_cast<size_t>(total_batches), 0),
          interval_ns(interval_ms * 1e6),
          threads(nthreads) {}

    // Returns batch b's scheduled start (previous end when back-to-back) and
    // sleeps until then. Worker 0 records start_ns.
    int64_t begin(int64_t b, unsigned t) {
        const size_t i = static_cast<size_t>(b);
        if (interval_ns <= 0.0) {
            int64_t start = t0;
            if (b > 0) {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return finished[static_cast<size_t>(b - 1)] == threads; });
                start = end_ns[static_cast<size_t>(b - 1)];
            }
            if (t == 0) start_ns[i] = start;
            return start;
        }
        const int64_t sch = t0 + static_cast<int64_t>(b * interval_ns);
        if (t == 0) start_ns[i] = sch;
        const int64_t now = now_ns();
        if (now < sch) std::this_thread::sleep_until(tp_from_ns(sch));
        return sch;
    }

    void end(int64_t b, int64_t ns, int64_t lag) {
        const size_t i = static_cast<size_t>(b);
        std::lock_guard<std::mutex> lk(mu);
        if (ns > end_ns[i]) end_ns[i] = ns;
        if (lag > lag_ns[i]) lag_ns[i] = lag;
        if (++finished[i] == threads) cv.notify_all();
    }
};

struct WindowSample {
    int64_t wall_ns = 0;
    rusage ru{};
};

WindowSample g_win_start;
WindowSample g_win_end;

void take_sample(WindowSample& s) {
    s.wall_ns = now_ns();
    getrusage(RUSAGE_SELF, &s.ru);
}


struct DecodeResult {
    std::vector<double> lat_ms;
    std::vector<double> lag_ms;
    uint64_t blocks = 0;
    uint64_t rows = 0;
    uint64_t short_reads = 0;
    uint64_t errors = 0;
    uint64_t mismatches = 0;
    uint64_t checked = 0;
    uint64_t saved_reads = 0;
    double read_cpu_ms = 0.0;  // per batch, all workers, without row checking
};

double percentile(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    size_t idx = static_cast<size_t>(std::floor(p * static_cast<double>(sorted.size())));
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
}

// Each worker reads its own slice into its own output buffer. RowRef.out_index
// is the row's position in the whole batch; the worker's slice starts at
// batch_row_lo, so its local output offset is out_index - batch_row_lo.
struct WorkerStep {
    std::unique_ptr<BlockReader> reader;
};

DecodeResult run_decode(const Options& opt, const std::vector<std::vector<uint64_t>>& batch_rows,
                        const ReaderConfig& base_cfg) {
    const uint64_t total_batches = batch_rows.size();
    DecodeResult res;
    res.lat_ms.assign(static_cast<size_t>(opt.batches), 0.0);
    res.lag_ms.assign(static_cast<size_t>(opt.batches), 0.0);
    res.rows = opt.batch_rows * opt.batches;

    std::atomic<uint64_t> short_reads{0}, errors{0}, mismatches{0}, checked{0}, blocks_done{0};
    std::atomic<int64_t> cpu_ns{0};
    Schedule sched(total_batches, opt.interval_ms, opt.threads);
    sched.t0 = now_ns() + 1000000;  // let all workers reach their first sleep

    std::vector<WorkerStep> workers(opt.threads);
    std::vector<uint8_t> output(static_cast<size_t>(opt.batch_rows) * kRowBytes);
    for (unsigned t = 0; t < opt.threads; ++t) {
        ReaderConfig cfg = base_cfg;
        cfg.depth = opt.depth;
        if (cfg.kind == ReaderKind::kMooncake && g_decode_mc_region) {
            cfg.mc_slots = g_decode_mc_region + static_cast<size_t>(t) * g_decode_mc_stride;
            cfg.mc_slot_count = g_decode_mc_stride / kBlockBytes;
            cfg.mc_slice_blocks = cfg.mc_slot_count;
        }
        workers[t].reader = make_reader(cfg);
    }

    auto work = [&](unsigned t) {
        WorkerStep& w = workers[t];
        for (uint64_t b = 0; b < total_batches; ++b) {
            const std::vector<uint64_t>& rows = batch_rows[static_cast<size_t>(b)];
            const size_t lo = rows.size() * t / opt.threads;
            const size_t hi = rows.size() * (t + 1) / opt.threads;
            const int64_t scheduled = sched.begin(static_cast<int64_t>(b), t);
            const int64_t lag = now_ns() - scheduled;
            if (t == 0 && b == opt.warmup_batches) take_sample(g_win_start);
            ReadStats st;
            const int64_t cpu0 = thread_cpu_ns();
            const SlicePlan sp = build_plan(rows.data() + lo, hi - lo, static_cast<uint32_t>(lo));
            w.reader->run(sp, 0, static_cast<uint32_t>(sp.groups.size()), output.data(), st);
            const int64_t done = now_ns();
            const int64_t cpu1 = thread_cpu_ns();
            sched.end(static_cast<int64_t>(b), done, lag);
            // Checking happens after the batch is marked complete, so it is
            // outside the timed window. It still costs worker time before the
            // next sleep; with a fixed schedule the worker catches up by
            // sleeping less, which matches how a real step behaves.
            if (b >= opt.warmup_batches) {
                cpu_ns.fetch_add(cpu1 - cpu0, std::memory_order_relaxed);
                blocks_done.fetch_add(sp.groups.size(), std::memory_order_relaxed);
                uint64_t bad = 0, cnt = 0;
                for (const auto& ref : sp.refs) {
                    ++cnt;
                    const uint8_t* row = output.data() + static_cast<size_t>(ref.out_index) * kRowBytes;
                    if (!row_matches(ref.row, row)) ++bad;
                }
                checked.fetch_add(cnt, std::memory_order_relaxed);
                mismatches.fetch_add(bad, std::memory_order_relaxed);
            }
            if (st.short_reads) short_reads.fetch_add(st.short_reads, std::memory_order_relaxed);
            if (st.errors) errors.fetch_add(st.errors, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> pool;
    for (unsigned t = 1; t < opt.threads; ++t) pool.emplace_back(work, t);
    work(0);
    for (auto& th : pool) th.join();

    for (uint64_t b = opt.warmup_batches; b < total_batches; ++b) {
        const size_t mi = static_cast<size_t>(b - opt.warmup_batches);
        res.lat_ms[mi] = static_cast<double>(sched.end_ns[static_cast<size_t>(b)] -
                                            sched.start_ns[static_cast<size_t>(b)]) / 1e6;
    }
    for (uint64_t b = opt.warmup_batches; b < total_batches; ++b)
        res.lag_ms[static_cast<size_t>(b - opt.warmup_batches)] =
            static_cast<double>(sched.lag_ns[static_cast<size_t>(b)]) / 1e6;
    std::sort(res.lag_ms.begin(), res.lag_ms.end());
    res.blocks = blocks_done.load();
    res.short_reads = short_reads.load();
    res.errors = errors.load();
    res.mismatches = mismatches.load();
    res.checked = checked.load();
    res.read_cpu_ms = static_cast<double>(cpu_ns.load()) / 1e6 / static_cast<double>(opt.batches);
    res.saved_reads = res.rows - res.blocks;
    return res;
}

}  // namespace


namespace {

double tv_seconds(const timeval& t) {
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6;
}

uint64_t resident_file_bytes(const std::string& path, uint64_t bytes) {
    if (bytes == 0) return 0;
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return 0;
    void* base = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (base == MAP_FAILED) return 0;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t pages = (bytes + page - 1) / page;
#if defined(__APPLE__)
    std::vector<char> vec(pages);
#else
    std::vector<unsigned char> vec(pages);
#endif
    uint64_t resident = 0;
    if (mincore(base, bytes, vec.data()) == 0) {
        for (auto v : vec) resident += (v & 1);
    }
    munmap(base, bytes);
    return resident * page;
}

uint64_t rss_bytes() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    return static_cast<uint64_t>(ru.ru_maxrss);
#else
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024ull;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    const Options opt = parse(argc, argv);
    if (opt.create) {
        create_table(opt);
        return 0;
    }
    check_table_size(opt);
    const uint64_t file_bytes = file_bytes_for_rows(opt.rows);

    if (opt.reader == ReaderKind::kMooncake && opt.no_register == false) {
#if defined(HAVE_MOONCAKE)
        if (!mooncake::UringFile::is_supported()) fail("io_uring is not available in this environment");
#endif
    }

    // Every decode worker and prefill thread gets its own block slot region.
    const size_t mc_decode_stride =
        static_cast<size_t>((opt.batch_rows + opt.threads - 1) / opt.threads) * kBlockBytes;
    const size_t mc_prefill_stride = kMcPrefillSliceBlocks * kBlockBytes;
    [[maybe_unused]] const size_t mc_region_bytes =
        opt.threads * mc_decode_stride + opt.prefill_threads * mc_prefill_stride;
    uint8_t* mc_region = nullptr;
    [[maybe_unused]] bool registered = false;
    if (opt.reader == ReaderKind::kMooncake) {
#if defined(HAVE_MOONCAKE)
        mc_region = static_cast<uint8_t*>(alloc_aligned(mc_region_bytes));
        if (!opt.no_register) {
            registered = mooncake::UringFile::register_global_buffer(mc_region, mc_region_bytes);
            if (!registered) std::fprintf(stderr, "warning: register_global_buffer failed\n");
        }
#else
        fail("reader 'mooncake' needs a mooncake build");
#endif
    }

    const uint64_t total_batches = opt.warmup_batches + opt.batches;
    std::mt19937_64 rng(opt.seed);
    std::uniform_int_distribution<uint64_t> pick(0, opt.rows - 1);
    std::vector<std::vector<uint64_t>> batch_rows(static_cast<size_t>(total_batches));
    for (uint64_t b = 0; b < total_batches; ++b) {
        batch_rows[static_cast<size_t>(b)].resize(static_cast<size_t>(opt.batch_rows));
        for (auto& id : batch_rows[static_cast<size_t>(b)]) id = pick(rng);
    }

    ReaderConfig base_cfg;
    base_cfg.path = opt.file;
    base_cfg.kind = opt.reader;
    base_cfg.depth = opt.depth;

    char* map_base = nullptr;
    int map_fd = -1;
    if (opt.reader == ReaderKind::kMmap) {
        map_fd = open(opt.file.c_str(), O_RDONLY);
        if (map_fd < 0) die("open " + opt.file);
        map_base = static_cast<char*>(mmap(nullptr, file_bytes, PROT_READ, MAP_SHARED, map_fd, 0));
        if (map_base == MAP_FAILED) die("mmap");
        if (madvise(map_base, file_bytes, MADV_RANDOM) != 0) die("madvise");
        base_cfg.map_base = reinterpret_cast<const uint8_t*>(map_base);
    }

    std::vector<std::thread> prefill_pool;
    int64_t prefill_t0 = 0;
    int64_t prefill_t1 = 0;

    // Start prefill threads first, then decode workers.
    g_prefill_stop.store(0);
    if (opt.prefill_threads > 0) {
        prefill_t0 = now_ns();
        for (unsigned t = 0; t < opt.prefill_threads; ++t) {
            ReaderConfig cfg = base_cfg;
            cfg.depth = opt.prefill_depth;
            if (opt.reader == ReaderKind::kMooncake) {
                cfg.mc_slots = mc_region + opt.threads * mc_decode_stride + t * mc_prefill_stride;
                cfg.mc_slot_count = kMcPrefillSliceBlocks;
                cfg.mc_slice_blocks = kMcPrefillSliceBlocks;
            }
            prefill_pool.emplace_back(prefill_worker, std::cref(opt), opt.seed, opt.threads + t, cfg);
        }
    }

    g_decode_mc_region = mc_region;
    g_decode_mc_stride = mc_decode_stride;
    DecodeResult res = run_decode(opt, batch_rows, base_cfg);

    take_sample(g_win_end);
    if (opt.prefill_threads > 0) {
        g_prefill_stop.store(1, std::memory_order_relaxed);
        for (auto& th : prefill_pool) th.join();
        prefill_t1 = now_ns();
    }

#if defined(HAVE_MOONCAKE)
    if (opt.reader == ReaderKind::kMooncake && registered) {
        mooncake::UringFile::unregister_global_buffer();
    }
#endif
    if (map_base) munmap(map_base, file_bytes);
    if (map_fd >= 0) close(map_fd);

    const double measured_s = static_cast<double>(g_win_end.wall_ns - g_win_start.wall_ns) / 1e9;
    const double user_s = tv_seconds(g_win_end.ru.ru_utime) - tv_seconds(g_win_start.ru.ru_utime);
    const double sys_s = tv_seconds(g_win_end.ru.ru_stime) - tv_seconds(g_win_start.ru.ru_stime);
    const double cores = measured_s > 0 ? (user_s + sys_s) / measured_s : 0.0;
    const uint64_t major_faults = static_cast<uint64_t>(std::max<long>(0, g_win_end.ru.ru_majflt - g_win_start.ru.ru_majflt));

    std::vector<double> sorted = res.lat_ms;
    std::sort(sorted.begin(), sorted.end());
    uint64_t late = 0;
    for (double v : res.lat_ms) if (v > opt.deadline_ms) ++late;
    const double late_share = res.lat_ms.empty() ? 0.0 : static_cast<double>(late) / static_cast<double>(res.lat_ms.size());

    const uint64_t pf_chunks = g_prefill_chunks.load();
    const uint64_t pf_rows = g_prefill_rows.load();
    const uint64_t pf_blocks = g_prefill_blocks.load();
    const uint64_t pf_saved = g_prefill_saved.load();
    const uint64_t pf_checked = g_prefill_checked.load();
    const uint64_t pf_mismatch = g_prefill_mismatch.load();
    const double pf_s = prefill_t1 > prefill_t0 ? static_cast<double>(prefill_t1 - prefill_t0) / 1e9 : 0.0;
    const double pf_reads_per_s = pf_s > 0 ? static_cast<double>(pf_blocks) / pf_s : 0.0;
    const double pf_chunk_ms = pf_chunks > 0 ? (static_cast<double>(g_prefill_ns.load()) / 1e6) / static_cast<double>(pf_chunks) : 0.0;

    const uint64_t mismatches = res.mismatches + pf_mismatch;
    const uint64_t short_reads = res.short_reads;
    const uint64_t errors = res.errors;

    const auto used_depth = [&](unsigned requested) -> unsigned {
        if (opt.reader == ReaderKind::kMooncake) return MOONCAKE_DEPTH;
        return opt.reader == ReaderKind::kRefill ? requested : 1;
    };
    std::printf("{");
    std::printf("\"reader\":%s", json_escape(opt.reader_name).c_str());
#if defined(HAVE_MOONCAKE)
    if (opt.reader == ReaderKind::kMooncake) {
        std::printf(",\"mooncake_commit\":%s,\"mooncake_depth\":%u,\"mooncake_patched\":%s,\"registered\":%s",
                    json_escape(MOONCAKE_COMMIT).c_str(), static_cast<unsigned>(MOONCAKE_DEPTH),
                    MOONCAKE_PATCHED ? "true" : "false", registered ? "true" : "false");
    }
#endif
    std::printf(",\"file\":%s,\"rows\":%" PRIu64 ",\"batch_rows\":%" PRIu64 ",\"threads\":%u"
                ",\"batches\":%" PRIu64 ",\"warmup_batches\":%" PRIu64 ",\"seed\":%" PRIu64
                ",\"depth\":%u,\"interval_ms\":%.6f,\"deadline_ms\":%.6f"
                ",\"prefill_threads\":%u,\"prefill_chunk_rows\":%" PRIu64 ",\"prefill_unique\":%.6f"
                ",\"prefill_depth\":%u",
                json_escape(opt.file).c_str(), opt.rows, opt.batch_rows, opt.threads, opt.batches,
                opt.warmup_batches, opt.seed, used_depth(opt.depth), opt.interval_ms, opt.deadline_ms,
                opt.prefill_threads, opt.prefill_chunk_rows, opt.prefill_unique, used_depth(opt.prefill_depth));
    std::printf(",\"p50_ms\":%.6f", percentile(sorted, 0.50));
    std::printf(",\"p90_ms\":%.6f", percentile(sorted, 0.90));
    if (res.lat_ms.size() >= 1000) std::printf(",\"p99_ms\":%.6f", percentile(sorted, 0.99));
    if (res.lat_ms.size() >= 10000) std::printf(",\"p999_ms\":%.6f", percentile(sorted, 0.999));
    std::printf(",\"max_ms\":%.6f", sorted.empty() ? 0.0 : sorted.back());
    std::printf(",\"start_lag_p50_ms\":%.6f,\"start_lag_p99_ms\":%.6f", percentile(res.lag_ms, 0.50),
                percentile(res.lag_ms, 0.99));
    std::printf(",\"late_batches\":%" PRIu64 ",\"late_share\":%.6f", late, late_share);
    std::printf(",\"measured_s\":%.6f", measured_s);
    std::printf(",\"decode_reads\":%" PRIu64 ",\"decode_blocks\":%" PRIu64 ",\"decode_reads_per_s\":%.3f",
                res.rows, res.blocks, measured_s > 0 ? static_cast<double>(res.blocks) / measured_s : 0.0);
    std::printf(",\"reads_saved\":%" PRIu64 ",\"rows_checked\":%" PRIu64, res.saved_reads, res.checked);
    std::printf(",\"user_s\":%.6f,\"sys_s\":%.6f,\"cores_avg\":%.6f", user_s, sys_s, cores);
    std::printf(",\"read_cpu_ms_per_batch\":%.6f", res.read_cpu_ms);
    std::printf(",\"rss_bytes\":%" PRIu64, rss_bytes());
    std::printf(",\"page_cache_bytes\":%" PRIu64, resident_file_bytes(opt.file, file_bytes));
    std::printf(",\"major_faults\":%" PRIu64, major_faults);
    std::printf(",\"prefill\":{\"active_s\":%.6f,\"chunks\":%" PRIu64 ",\"rows\":%" PRIu64
                ",\"blocks\":%" PRIu64 ",\"reads_saved\":%" PRIu64 ",\"reads_per_s\":%.3f"
                ",\"chunk_ms\":%.6f,\"rows_checked\":%" PRIu64 ",\"mismatches\":%" PRIu64 "}",
                pf_s, pf_chunks, pf_rows, pf_blocks, pf_saved, pf_reads_per_s, pf_chunk_ms, pf_checked, pf_mismatch);
    std::printf(",\"mismatches\":%" PRIu64 ",\"short_reads\":%" PRIu64 ",\"errors\":%" PRIu64, mismatches,
                short_reads, errors);
    std::printf("}\n");
    std::fflush(stdout);

    if (mismatches != 0 || short_reads != 0 || errors != 0) {
        std::fprintf(stderr, "error: mismatches=%" PRIu64 " short_reads=%" PRIu64 " errors=%" PRIu64 "\n",
                     mismatches, short_reads, errors);
        return 1;
    }
    return 0;
}
