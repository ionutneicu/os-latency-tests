// Allocation cost on an aged heap (alloc.churn), in two phases, black box: the harness never
// reads or writes a block it allocates.
//
// Phase 1, churn: a fixed live set (256 MiB). Each step frees a random live block and
// allocates a new one of a seeded random size from a profile. Unmatched frees and mixed sizes
// change the allocator's path, which alloc.malloc_free cannot show.
//
// Phase 2, holes: an arena with every second 4 KiB block freed. Bursts of requests that fit a
// hole and requests that do not are timed, to show what fragmentation costs.
//
// Each (profile, allocator) and each hole request runs in a forked child, so every result
// starts from the same process state and not from the order of the tests. The child regenerates
// the same seeded operation sequence, times epochs in batches (typical cost), then times single
// malloc and free calls (tails, with the clock read inside, so they are at floor when small).
// The child sends its samples back through a pipe; the parent records them.
//
// Not yet here: duration tiers (#34), repeat runs (#47).

#include <malloc.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <type_traits>
#include <vector>

#include "alloc_util.hpp"
#include "olt/benchmark.hpp"

using olt::alloc::Region;

namespace {

struct Profile {
    const char* name;
    size_t lo, hi;  // request sizes, uniform in [lo, hi] and rounded to 16 B
    uint64_t seed;  // same seed for every allocator: the same operation sequence
};

constexpr Profile kProfiles[] = {
    {"same", 64, 64, 0x6f6c7401},
    {"small", 16, 1024, 0x6f6c7402},
    {"medium", 1024, 64 * 1024, 0x6f6c7403},
    {"wide", 16, 1u << 20, 0x6f6c7404},
};

constexpr size_t kLiveBytes = size_t(256) << 20;  // live set, capped (never the process maximum)
constexpr size_t kEpochs = 8;
constexpr size_t kOpsPerEpoch = 200000;

struct Slot {
    void* p;
    uint64_t size;
};

struct Op {
    uint32_t victim;  // index into the live set
    uint32_t size;    // size of the new block
};

// Header of what a child sends back. Plain data; the tail samples follow it on the pipe.
struct Header {
    uint64_t ok;
    uint64_t live_count;
    uint64_t live_bytes;
    uint64_t space_bytes;  // address space the allocator holds (malloc: arena + mmapped; pool: carved)
    uint64_t fails;        // allocate() returned null during the run
    uint64_t tail_n;
    double epoch_ns[kEpochs];
};

// What the parent records for one (profile, allocator).
struct Run {
    bool ok = false;
    Header head{};
    std::vector<double> tail_malloc, tail_free;
};

size_t pick_size(std::mt19937_64& rng, const Profile& p)
{
    std::uniform_int_distribution<size_t> d(p.lo / 16, p.hi / 16);
    return d(rng) * 16;
}

// Address space held by malloc: the main arena plus blocks mapped directly (large requests).
size_t malloc_space()
{
    const struct mallinfo2 mi = mallinfo2();
    return mi.arena + mi.hblkhd;
}

template <class A>
size_t space_of(const A& a)
{
    if constexpr (std::is_same<A, olt::alloc::SizeClass>::value) return a.used_bytes();
    else return malloc_space();
}

// Child side: fill the live set (untimed), run the epochs (batch timed), then the tail calls
// (per call timed), and send the header and tail samples to fd while the buffers still exist.
template <class A>
bool run_churn(A& a, const Profile& prof, size_t tail_n, int fd)
{
    std::mt19937_64 rng(prof.seed);
    const size_t avg = (prof.lo + prof.hi) / 2;
    const size_t cap = kLiveBytes / avg + kLiveBytes / (4 * avg) + 16;  // slots for the average size, +25%

    Region slot_mem(cap * sizeof(Slot));
    Region op_mem(kOpsPerEpoch * sizeof(Op));
    Region tail_op_mem(tail_n * sizeof(Op));
    Region tail_m_mem(tail_n * sizeof(double));
    Region tail_f_mem(tail_n * sizeof(double));
    if (!slot_mem.ok() || !op_mem.ok() || !tail_op_mem.ok() || !tail_m_mem.ok() || !tail_f_mem.ok()) return false;

    Slot* slots = reinterpret_cast<Slot*>(slot_mem.data());
    Op* ops = reinterpret_cast<Op*>(op_mem.data());
    Op* tail_ops = reinterpret_cast<Op*>(tail_op_mem.data());
    double* tail_m = reinterpret_cast<double*>(tail_m_mem.data());
    double* tail_f = reinterpret_cast<double*>(tail_f_mem.data());

    // Fill (untimed): sizes from the profile until the live set reaches its target.
    size_t n = 0, bytes = 0;
    while (n < cap && bytes < kLiveBytes) {
        const size_t sz = pick_size(rng, prof);
        void* p = a.allocate(sz);
        if (!p) break;
        slots[n++] = Slot{p, sz};
        bytes += sz;
    }
    if (n == 0) return false;

    auto gen = [&](Op* dst, size_t count) {
        std::uniform_int_distribution<uint32_t> pick_victim(0, static_cast<uint32_t>(n - 1));
        for (size_t i = 0; i < count; ++i) {
            dst[i].victim = pick_victim(rng);
            dst[i].size = static_cast<uint32_t>(pick_size(rng, prof));
        }
    };

    Header head{};
    head.live_count = n;
    uint64_t fails = 0;

    // Epochs: each operation sequence is generated before its epoch is timed. The timed
    // loop runs the allocator only; a null allocation leaves a hole that the next free skips.
    for (size_t e = 0; e < kEpochs; ++e) {
        gen(ops, kOpsPerEpoch);
        const uint64_t t0 = olt::now_ns();
        for (size_t i = 0; i < kOpsPerEpoch; ++i) {
            const Op op = ops[i];
            Slot& s = slots[op.victim];
            if (s.p) a.deallocate(s.p, s.size);
            void* p = a.allocate(op.size);
            olt::do_not_optimize(p);
            if (!p) ++fails;
            s = Slot{p, op.size};
        }
        const uint64_t t1 = olt::now_ns();
        olt::alloc::keep_state(a);
        head.epoch_ns[e] = static_cast<double>(t1 - t0) / static_cast<double>(kOpsPerEpoch);
    }

    // Tails: each call timed on its own, the clock read included.
    gen(tail_ops, tail_n);
    for (size_t i = 0; i < tail_n; ++i) {
        Slot& s = slots[tail_ops[i].victim];
        const uint64_t t0 = olt::now_ns();
        if (s.p) a.deallocate(s.p, s.size);
        const uint64_t t1 = olt::now_ns();
        void* p = a.allocate(tail_ops[i].size);
        olt::do_not_optimize(p);
        const uint64_t t2 = olt::now_ns();
        if (!p) ++fails;
        s = Slot{p, tail_ops[i].size};
        tail_f[i] = static_cast<double>(t1 - t0);
        tail_m[i] = static_cast<double>(t2 - t1);
    }
    olt::alloc::keep_state(a);

    uint64_t live = 0;
    for (size_t i = 0; i < n; ++i) live += slots[i].p ? slots[i].size : 0;
    head.live_bytes = live;
    head.space_bytes = space_of(a);
    head.fails = fails;
    head.tail_n = tail_n;
    head.ok = 1;

    return olt::alloc::write_all(fd, &head, sizeof head) &&
           olt::alloc::write_all(fd, tail_m, tail_n * sizeof(double)) &&
           olt::alloc::write_all(fd, tail_f, tail_n * sizeof(double));
}

// Parent side: a child builds the allocator (so a pool gets fresh memory), runs the churn and
// reports through a pipe. Returns ok = false if the child failed.
template <class A, class... Args>
Run run_in_child(const Profile& prof, size_t tail_n, Args... args)
{
    Run r;
    const std::vector<char> buf = olt::alloc::run_forked([&](int fd) {
        A a(args...);
        run_churn(a, prof, tail_n, fd);
    });
    const size_t need = sizeof(Header) + 2 * tail_n * sizeof(double);
    if (buf.size() != need) return r;
    std::memcpy(&r.head, buf.data(), sizeof(Header));
    r.tail_malloc.resize(tail_n);
    r.tail_free.resize(tail_n);
    std::memcpy(r.tail_malloc.data(), buf.data() + sizeof(Header), tail_n * sizeof(double));
    std::memcpy(r.tail_free.data(), buf.data() + sizeof(Header) + tail_n * sizeof(double), tail_n * sizeof(double));
    r.ok = r.head.ok != 0;
    return r;
}

std::string mib(uint64_t bytes) { return std::to_string(bytes >> 20) + " MiB"; }

void record(olt::Context& ctx, const Profile& prof, const char* allocator, const Run& r)
{
    const olt::Params params{{"profile", prof.name}, {"allocator", allocator}};
    if (!r.ok) {
        ctx.add_result("alloc.churn.epoch", params, {}, "child process failed: no result");
        return;
    }
    const Header& h = r.head;
    const double overhead = h.live_bytes ? static_cast<double>(h.space_bytes) / static_cast<double>(h.live_bytes) : 0;
    std::string note = "live set " + std::to_string(h.live_count) + " blocks, " + mib(h.live_bytes) +
                       "; address space / live " + std::to_string(overhead).substr(0, 4) + "x";
    if (h.fails) note += "; allocate() returned null " + std::to_string(h.fails) + " times (pool exhausted)";

    // Epochs: one sample per epoch, each the average over kOpsPerEpoch steps (a batch).
    std::vector<double> epochs(h.epoch_ns, h.epoch_ns + kEpochs);
    ctx.add_timed_result("alloc.churn.epoch", params, olt::Timed{std::move(epochs), kOpsPerEpoch}, note);

    // Tails: one sample per call (the clock read included, so small values are at floor).
    const olt::Params mparams{{"profile", prof.name}, {"allocator", allocator}, {"call", "malloc"}};
    const olt::Params fparams{{"profile", prof.name}, {"allocator", allocator}, {"call", "free"}};
    ctx.add_timed_result("alloc.churn", mparams, olt::Timed{r.tail_malloc, 1}, "");
    ctx.add_timed_result("alloc.churn", fparams, olt::Timed{r.tail_free, 1}, "");
}

// Phase 2, holes: fill an arena with 4 KiB blocks, free every second one, then time bursts of
// requests that fit the holes (4 KiB) and requests that do not (8 KiB, from the top of the heap).
// Each request kind runs in its own process, from the same hole layout.
constexpr size_t kHoleBlock = 4096;
constexpr size_t kHoleArena = 16384;  // 64 MiB of 4 KiB blocks
constexpr size_t kHoleBurst = 1024;   // requests per timed round
constexpr size_t kHoleKeepBytes = size_t(512) << 20;  // address space the kept (no_fit) rounds may take

// keep = false (fit): each round frees its burst at the end, so the next round reuses the same holes.
// keep = true (no_fit): the burst is kept until every round is done. A freed 8 KiB block would
// coalesce back into the top of the heap and the next round would reuse touched memory; keeping
// it makes every round take new memory from the top, first-touch faults included.
std::vector<double> holes_child_samples(size_t req, size_t rounds, bool keep)
{
    std::vector<double> out;
    Region arena_mem(kHoleArena * sizeof(void*));
    Region burst_mem(rounds * kHoleBurst * sizeof(void*));
    if (!arena_mem.ok() || !burst_mem.ok()) return out;
    void** arena = reinterpret_cast<void**>(arena_mem.data());
    void** all = reinterpret_cast<void**>(burst_mem.data());
    for (size_t i = 0; i < kHoleArena; ++i) arena[i] = std::malloc(kHoleBlock);  // untimed fill
    for (size_t i = 1; i < kHoleArena; i += 2) {                                 // untimed: punch holes
        std::free(arena[i]);
        arena[i] = nullptr;
    }
    out.reserve(rounds);
    for (size_t r = 0; r < rounds; ++r) {
        void** burst = all + (keep ? r * kHoleBurst : 0);
        const uint64_t t0 = olt::now_ns();
        for (size_t i = 0; i < kHoleBurst; ++i) {
            burst[i] = std::malloc(req);
            olt::do_not_optimize(burst[i]);
        }
        const uint64_t t1 = olt::now_ns();
        out.push_back(static_cast<double>(t1 - t0) / static_cast<double>(kHoleBurst));
        if (!keep) for (size_t i = 0; i < kHoleBurst; ++i) std::free(burst[i]);  // untimed
    }
    if (keep) for (size_t i = 0; i < rounds * kHoleBurst; ++i) std::free(all[i]);  // untimed
    return out;
}

void run_holes(olt::Context& ctx)
{
    struct Kind { const char* request; size_t bytes; const char* size; bool keep; const char* note; };
    const Kind kinds[] = {
        {"fit", 4096, "4K", false, "the request fits the holes: bursts reuse the same holes round after round"},
        {"no_fit", 8192, "8K", true, "the request does not fit any hole: every round takes new memory from the top "
                                     "of the heap (blocks kept until all rounds are done, so first-touch faults are included)"},
    };
    for (const Kind& k : kinds) {
        // Kept rounds are capped by kHoleKeepBytes; fit rounds are not kept, so they take the full count.
        const size_t want = std::clamp<size_t>(ctx.config().samples, 31, 101);
        const size_t rounds = k.keep ? std::min(want, kHoleKeepBytes / (kHoleBurst * k.bytes)) : want;
        const std::vector<char> buf = olt::alloc::run_forked([&](int fd) {
            const std::vector<double> v = holes_child_samples(k.bytes, rounds, k.keep);
            olt::alloc::write_all(fd, v.data(), v.size() * sizeof(double));
        });
        std::vector<double> samples(buf.size() / sizeof(double));
        if (!samples.empty()) std::memcpy(samples.data(), buf.data(), samples.size() * sizeof(double));
        const olt::Params params{{"request", k.request}, {"size", k.size}};
        if (samples.empty()) {
            ctx.add_result("alloc.churn.holes", params, {}, "child process failed: no result");
            continue;
        }
        ctx.add_timed_result("alloc.churn.holes", params, olt::Timed{std::move(samples), kHoleBurst}, k.note);
    }
}

}  // namespace

OLT_BENCHMARK("alloc.churn",
              "allocation cost on an aged heap: a fixed 256 MiB live set where each step frees a random live "
              "block and allocates one of a seeded random size, per profile (same, small, medium, wide) and "
              "allocator (malloc, new; size_class reference), each in a fresh process; then holes: fitting and "
              "non-fitting requests into a holed arena (alloc.churn.epoch, alloc.churn per call, alloc.churn.holes)")
{
    const size_t tail_n = ctx.config().samples;
    for (const Profile& prof : kProfiles) {
        record(ctx, prof, "malloc", run_in_child<olt::alloc::Malloc>(prof, tail_n));
        record(ctx, prof, "new", run_in_child<olt::alloc::New>(prof, tail_n));
        // The size_class reserve covers the live set at its power-of-two rounding, with headroom.
        record(ctx, prof, "size_class", run_in_child<olt::alloc::SizeClass>(prof, tail_n, 3 * kLiveBytes));
    }
    run_holes(ctx);
}
