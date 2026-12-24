// Allocation-only cost of the real allocators against the fastest implementable one (alloc.vs_fastest):
// an inline bump pointer, with and without the header word a real allocator writes. Allocation only:
// nothing is freed inside a round, and every round ends by releasing everything at once. That is an
// upper bound on what a custom allocator could save, valid for allocate-then-release-all patterns
// (per request, per frame), not for long-lived objects (see alloc.churn for those).
//
// Two conditions, both reported:
//   fresh      each round in its own process, untouched memory: the first write to each page takes
//              a page fault, as heap growth does.
//   prefault   one discarded round first, glibc trimming off, memory already touched: this isolates
//              the allocator's own logic.
//
// Each round allocates n blocks and times the loop as one batch (per allocation = batch / n). Frees and
// the reset happen outside the timed loop.

#include <malloc.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "alloc_util.hpp"
#include "olt/benchmark.hpp"

using olt::alloc::Region;

namespace {

constexpr size_t kRoundBytes = size_t(512) << 20;  // address space per round, at most
constexpr double kMinIdealNs = 5.0;  // below this the ideal is within sample noise: no self-check
constexpr size_t kSizes[] = {16, 64, 256, 1u << 10, 4u << 10, 16u << 10, 64u << 10, 256u << 10, 1u << 20, 4u << 20, 16u << 20};

size_t round_count(size_t size)
{
    return std::clamp<size_t>(kRoundBytes / size, 32, 4096);
}

// One timed round: n allocations, batch timed, then released (untimed). Returns ns per allocation.
template <class A>
double timed_round(A& a, size_t size, size_t n, void** ptrs, uint64_t& fails)
{
    const uint64_t t0 = olt::now_ns();
    for (size_t i = 0; i < n; ++i) {
        void* p = a.allocate(size);
        olt::do_not_optimize(p);
        if (!p) ++fails;
        ptrs[i] = p;
    }
    const uint64_t t1 = olt::now_ns();
    olt::alloc::keep_state(a);
    for (size_t i = 0; i < n; ++i) a.deallocate(ptrs[i], size);  // untimed
    a.reset();
    return static_cast<double>(t1 - t0) / static_cast<double>(n);
}

// Bytes an allocator needs for one round (bump regions; malloc and new take none).
size_t capacity_for(size_t size, size_t n, bool header)
{
    const size_t per = olt::alloc::round_up(size + (header ? olt::alloc::kAlign : 0));
    return n * per + 4096;
}

template <class A, class... Args>
void run_fresh_child(int fd, size_t size, size_t n, Args... args)
{
    A a(args...);
    Region ptr_mem(n * sizeof(void*));
    if (!ptr_mem.ok()) return;
    uint64_t fails = 0;
    const double ns = timed_round(a, size, n, reinterpret_cast<void**>(ptr_mem.data()), fails);
    olt::alloc::write_all(fd, &ns, sizeof ns);
}

template <class A, class... Args>
void run_prefault_child(int fd, size_t size, size_t n, size_t rounds, bool keep_memory, Args... args)
{
    if (keep_memory) {
        // Trimming and the mmap threshold off: freed memory stays mapped and touched in this process.
        mallopt(M_MMAP_THRESHOLD, 32 << 20);
        mallopt(M_TRIM_THRESHOLD, 1 << 30);
    }
    A a(args...);
    Region ptr_mem(n * sizeof(void*));
    if (!ptr_mem.ok()) return;
    void** ptrs = reinterpret_cast<void**>(ptr_mem.data());
    uint64_t fails = 0;
    timed_round(a, size, n, ptrs, fails);  // discarded: faults the memory in
    std::vector<double> out;
    out.reserve(rounds);
    for (size_t r = 0; r < rounds; ++r) out.push_back(timed_round(a, size, n, ptrs, fails));
    olt::alloc::write_all(fd, out.data(), out.size() * sizeof(double));
}

std::vector<double> parse(const std::vector<char>& buf)
{
    std::vector<double> v(buf.size() / sizeof(double));
    if (!v.empty()) std::memcpy(v.data(), buf.data(), v.size() * sizeof(double));
    return v;
}

// Samples for one (condition, allocator, size): one process per round when fresh, one process for
// all rounds when prefaulted.
template <class A, class... Args>
std::vector<double> collect(bool fresh, size_t size, size_t n, size_t rounds, bool keep_memory, Args... args)
{
    if (!fresh) {
        const std::vector<char> buf = olt::alloc::run_forked([&](int fd) {
            run_prefault_child<A>(fd, size, n, rounds, keep_memory, args...);
        });
        return parse(buf);
    }
    std::vector<double> out;
    out.reserve(rounds);
    for (size_t r = 0; r < rounds; ++r) {
        const std::vector<char> buf = olt::alloc::run_forked([&](int fd) {
            run_fresh_child<A>(fd, size, n, args...);
        });
        const std::vector<double> one = parse(buf);
        if (one.size() == 1) out.push_back(one[0]);
    }
    return out;
}

std::vector<double> sorted_copy(std::vector<double> v)
{
    std::sort(v.begin(), v.end());
    return v;
}

double median_sorted(const std::vector<double>& v) { return v.empty() ? 0 : v[v.size() / 2]; }

}  // namespace

OLT_BENCHMARK("alloc.vs_fastest",
              "allocation-only cost per block (16 B to 16 MiB) of malloc, new and pmr against the fastest "
              "implementable allocator, an inline bump pointer (bump, bump_header), on fresh and pre-faulted "
              "memory (alloc.vs_fastest)")
{
    const olt::Config& cfg = ctx.config();
    const size_t rounds = std::clamp<size_t>(cfg.samples, 31, 101);

    for (size_t size : kSizes) {
        const size_t n = round_count(size);
        const std::string label = olt::alloc::size_label(size);
        for (const bool fresh : {true, false}) {
            const char* condition = fresh ? "fresh" : "prefault";
            const std::string cond_note =
                fresh ? "fresh memory: one round per process, untouched pages (first touch costs a fault)"
                      : "pre-faulted: one discarded round, glibc trimming off, memory already touched";

            // The ideal for malloc and new is bump_header (the same header write); for pmr it is bump.
            const size_t cap_plain = capacity_for(size, n, false);
            const size_t cap_header = capacity_for(size, n, true);

            auto add = [&](const char* alloc_name, std::vector<double> samples, double ideal_ns, std::string note) {
                const olt::Params params{{"condition", condition}, {"allocator", alloc_name}, {"size", label}};
                const std::vector<double> sorted = sorted_copy(samples);
                const double med = median_sorted(sorted);
                if (samples.empty()) {
                    ctx.add_result("alloc.vs_fastest", params, {}, "no valid round (child process failed)");
                    return 0.0;
                }
                // The check flags a real allocator more than 20% under its ideal. Smaller margins are
                // within run-to-run noise (single repeats); #47 will measure that spread. Below 5 ns the
                // ideal itself is within the noise of a batched sample (about 0.5 ns here), so no check.
                if (ideal_ns >= kMinIdealNs && med > 0 && med < 0.8 * ideal_ns) {
                    if (!note.empty()) note += "; ";
                    note += "self-check failed: faster than its ideal, timing suspect";
                }
                // A round shorter than the engine's batch rule (100 clock reads) carries the clock read in
                // every sample; the address-space cap makes this unavoidable at the largest sizes.
                if (med * static_cast<double>(n) < olt::kBatchFloorMultiple * ctx.clock_floor_ns()) {
                    if (!note.empty()) note += "; ";
                    note += "round of " + std::to_string(n) + " allocations is shorter than 100 clock reads: the clock read is part of each sample";
                }
                ctx.add_timed_result("alloc.vs_fastest", params, olt::Timed{std::move(samples), n}, note);
                return med;
            };

            const std::string bump_note = "ideal: pointer += size, no header; skips the first-touch faults that every real allocator pays";
            const double bump_ns = add("bump", collect<olt::alloc::Bump>(fresh, size, n, rounds, false, cap_plain, !fresh),
                                       0, cond_note + "; " + bump_note);
            const double header_ns = add("bump_header", collect<olt::alloc::BumpHeader>(fresh, size, n, rounds, false, cap_header, !fresh),
                                         0, cond_note + "; the fair ideal: one header word per block, as real allocators write");
            add("pmr_monotonic", collect<olt::alloc::PmrMonotonic>(fresh, size, n, rounds, false, cap_plain, !fresh),
                bump_ns, cond_note + "; std::pmr::monotonic_buffer_resource over a fixed region, no upstream");
            add("malloc", collect<olt::alloc::Malloc>(fresh, size, n, rounds, !fresh), header_ns, cond_note);
            add("new", collect<olt::alloc::New>(fresh, size, n, rounds, !fresh), header_ns, cond_note);
        }
    }
}
