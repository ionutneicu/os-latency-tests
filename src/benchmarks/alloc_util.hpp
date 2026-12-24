// Shared core of the allocation benchmarks: allocator adapters with one interface,
// memory kept outside the malloc heap, fork helpers, and pair timing with the engine's
// batch calibration.
//
// A pair is allocate(size) followed at once by deallocate() of the same block. Each
// adapter is the cheapest form of its allocator for that pattern:
//   malloc     glibc malloc()/free()
//   new        operator new / std::allocator<char>
//   null_pool  returns a fixed address and frees nothing: the cost of the harness itself
//   stack      LIFO bump pointer; deallocate rewinds it
//   slab       one block size; blocks on a free list, popped and pushed
//   size_class one LIFO free list per power-of-two class: the fastest allocator that frees
//   bump       pointer += size, no header, no frees: the optimistic ideal
//   bump_header the same with one header word per block, as real allocators write
//   pmr_monotonic std::pmr::monotonic_buffer_resource over a fixed region
// The references are not allocators to ship: a real allocator should not beat the reference
// for its pattern by more than noise, or the timing is wrong.
#pragma once

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <memory_resource>
#include <new>
#include <string>
#include <vector>

#include "olt/benchmark.hpp"
#include "olt/hal/os.h"

namespace olt::alloc {

// Writes len bytes to fd, retrying on EINTR. False on error.
inline bool write_all(int fd, const void* data, size_t len)
{
    const char* c = static_cast<const char*>(data);
    while (len) {
        const ssize_t w = write(fd, c, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w;
        len -= static_cast<size_t>(w);
    }
    return true;
}

// Runs fn(fd) in a forked child, so the allocator state it builds starts from the parent's
// state and nothing it does leaks back (heap, malloc options). The child writes its results
// to fd; the parent returns the bytes it received, empty if the child failed. The child ends
// with _exit, so no parent stdio buffer is flushed twice.
template <class Fn>
std::vector<char> run_forked(Fn&& fn)
{
    int fds[2];
    if (pipe(fds) != 0) return {};
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return {};
    }
    if (pid == 0) {
        close(fds[0]);
        fn(fds[1]);
        close(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    std::vector<char> out;
    char chunk[1 << 16];
    for (;;) {
        const ssize_t got = read(fds[0], chunk, sizeof chunk);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        out.insert(out.end(), chunk, chunk + got);
    }
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return {};
    return out;
}

// "16", "4K", "1M": the size labels the report reads back with parse_size_label.
inline std::string size_label(size_t bytes)
{
    if (bytes >= (1u << 20)) return std::to_string(bytes >> 20) + "M";
    if (bytes >= (1u << 10)) return std::to_string(bytes >> 10) + "K";
    return std::to_string(bytes);
}

constexpr size_t kAlign = 16;  // malloc, new and every adapter below return blocks aligned to this

inline size_t round_up(size_t n, size_t to = kAlign) { return (n + to - 1) / to * to; }

// Memory from the HAL (mmap), released on destruction. ok() is false when the mapping
// failed; the adapters then return null and the self-check reports it.
// touch = true: every page is written by the HAL (pre-faulted). touch = false: untouched,
// so the first write to each page takes a fault, as fresh heap memory does.
class Region {
public:
    explicit Region(size_t bytes, bool touch = true)
        : size_(bytes),
          p_(static_cast<char*>(touch ? olt_os_alloc_buffer(bytes, 0) : olt_os_reserve_buffer(bytes)))
    {}
    ~Region() { if (p_) olt_os_free_buffer(p_, size_); }
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;

    bool ok() const { return p_ != nullptr; }
    char* data() const { return p_; }
    size_t size() const { return size_; }

private:
    size_t size_;
    char* p_;
};

class Malloc {
public:
    static const char* name() { return "malloc"; }
    void* allocate(size_t n) { return std::malloc(n); }
    void deallocate(void* p, size_t) { std::free(p); }
    void reset() {}
};

class New {
public:
    static const char* name() { return "new"; }
    void* allocate(size_t n) { return alloc_.allocate(n); }
    void deallocate(void* p, size_t n) { alloc_.deallocate(static_cast<char*>(p), n); }
    void reset() {}

private:
    std::allocator<char> alloc_;
};

// Reference: the cost of the harness with no allocator. Never a real allocation.
class NullPool {
public:
    static const char* name() { return "null_pool"; }
    void* allocate(size_t) { return &slot_; }
    void deallocate(void*, size_t) {}
    void reset() {}

private:
    alignas(kAlign) char slot_[kAlign] = {};
};

// Reference: LIFO bump pointer. Deallocating a block rewinds the top to its start,
// so a pair always reuses the same bytes.
class Stack {
public:
    explicit Stack(size_t max_block) : region_(round_up(max_block) + kAlign), top_(region_.data()) {}
    static const char* name() { return "stack"; }

    void* allocate(size_t n)
    {
        if (!region_.ok() || top_ + round_up(n) > region_.data() + region_.size()) return nullptr;
        char* p = top_;
        top_ += round_up(n);
        return p;
    }
    void deallocate(void* p, size_t) { top_ = static_cast<char*>(p); }
    void reset() { top_ = region_.data(); }

private:
    Region region_;
    char* top_;
};

// Reference: fixed block size. Free blocks are linked through their first word, so a
// pair pops and pushes the same block and touches its first cache line.
class Slab {
public:
    Slab(size_t block, size_t blocks)
        : block_(round_up(std::max(block, sizeof(void*)))), region_(block_ * blocks), head_(nullptr)
    {
        if (!region_.ok()) return;
        for (size_t i = blocks; i-- > 0;) deallocate(region_.data() + i * block_, block_);  // fill before timing
    }
    static const char* name() { return "slab"; }

    void* allocate(size_t)
    {
        void* p = head_;
        if (p) head_ = *static_cast<void**>(p);
        return p;
    }
    void deallocate(void* p, size_t)
    {
        *static_cast<void**>(p) = head_;
        head_ = p;
    }
    void reset() {}

private:
    size_t block_;
    Region region_;
    void* head_;
};

// Reference with frees: one LIFO free list per power-of-two class (16 B ... 16 MiB), memory
// reserved up front and carved on first use. No merging, no return to the OS: the cheapest
// allocator that supports arbitrary frees. It uses more memory than the request (rounded up
// to a power of two), and the report shows that cost next to its speed.
class SizeClass {
public:
    static constexpr size_t kClasses = 21;

    explicit SizeClass(size_t reserve_bytes) : region_(reserve_bytes), top_(region_.data()) {}
    static const char* name() { return "size_class"; }

    static size_t class_of(size_t n)
    {
        size_t k = 0;
        while ((size_t(kAlign) << k) < n) ++k;
        return k;
    }

    void* allocate(size_t n)
    {
        if (!region_.ok()) return nullptr;
        const size_t k = class_of(n);
        if (void* p = head_[k]) {
            head_[k] = *static_cast<void**>(p);
            return p;
        }
        const size_t bytes = size_t(kAlign) << k;
        if (top_ + bytes > region_.data() + region_.size()) return nullptr;
        void* p = top_;
        top_ += bytes;
        return p;
    }
    void deallocate(void* p, size_t n)
    {
        const size_t k = class_of(n);
        *static_cast<void**>(p) = head_[k];
        head_[k] = p;
    }

    // Address space carved so far, for the memory-overhead figure.
    size_t used_bytes() const { return static_cast<size_t>(top_ - region_.data()); }
    void reset()
    {
        top_ = region_.data();
        std::fill(std::begin(head_), std::end(head_), nullptr);
    }

private:
    Region region_;
    char* top_;
    void* head_[kClasses] = {};
};

// Reference for allocation only (no frees): inline bump pointer. A block costs an align and an
// add, and nothing is written, so on fresh memory it skips the first-touch faults that every
// real allocator pays. reset() releases everything at once.
class Bump {
public:
    explicit Bump(size_t capacity, bool touch = true)
        : region_(capacity, touch), top_(region_.data()), end_(region_.data() + (region_.ok() ? region_.size() : 0))
    {}
    static const char* name() { return "bump"; }

    // Mask arithmetic and a cached end pointer: the ideal must not cost more than the allocators it bounds.
    void* allocate(size_t n)
    {
        char* next = top_ + ((n + (kAlign - 1)) & ~(kAlign - 1));
        if (next > end_) return nullptr;
        void* p = top_;
        top_ = next;
        return p;
    }
    void deallocate(void*, size_t) {}
    void reset() { top_ = region_.data(); }

private:
    Region region_;
    char* top_;
    char* end_;
};

// The bump pointer with one header word per block (the block size), written on every
// allocation, as real allocators write their metadata. This is the fair bound: it pays the
// same first-touch faults as malloc on fresh memory.
class BumpHeader {
public:
    explicit BumpHeader(size_t capacity, bool touch = true)
        : region_(capacity, touch), top_(region_.data()), end_(region_.data() + (region_.ok() ? region_.size() : 0))
    {}
    static const char* name() { return "bump_header"; }

    void* allocate(size_t n)
    {
        char* next = top_ + ((n + kAlign + (kAlign - 1)) & ~(kAlign - 1));
        if (next > end_) return nullptr;
        char* block = top_;
        *reinterpret_cast<size_t*>(block) = n;  // the header word
        top_ = next;
        return block + kAlign;
    }
    void deallocate(void*, size_t) {}
    void reset() { top_ = region_.data(); }

private:
    Region region_;
    char* top_;
    char* end_;
};

// std::pmr::monotonic_buffer_resource over a fixed region, with no upstream: it never falls
// back to the heap, so the region is the only memory it uses. reset() is release().
class PmrMonotonic {
public:
    explicit PmrMonotonic(size_t capacity, bool touch = true)
        : region_(capacity, touch),
          resource_(region_.data(), region_.size(), std::pmr::null_memory_resource())
    {}
    static const char* name() { return "pmr_monotonic"; }

    void* allocate(size_t n)
    {
        if (!region_.ok()) return nullptr;
        try {
            return resource_.allocate(n, kAlign);
        } catch (const std::bad_alloc&) {
            return nullptr;
        }
    }
    void deallocate(void*, size_t) {}
    void reset() { resource_.release(); }

private:
    Region region_;
    std::pmr::monotonic_buffer_resource resource_;
};

// Keeps the adapter's state in memory across a batch: the adapter's address escapes to an asm
// with a memory clobber, so the compiler stores and reloads it on every call. (Passing the
// adapter itself to do_not_optimize does not compile for every adapter type.)
template <class A>
inline void keep_state(A& a)
{
    A* p = &a;
    olt::do_not_optimize(p);
}

// Self-check before timing: the adapter returns an aligned, non-null block and takes it back.
template <class Adapter>
bool allocates_correctly(Adapter& a, size_t size)
{
    void* p = a.allocate(size);
    if (!p || reinterpret_cast<uintptr_t>(p) % kAlign != 0) return false;
    a.deallocate(p, size);
    return true;
}

// Median of samples (copy: the caller keeps its own order).
inline double median_of(std::vector<double> v)
{
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Times one pair per call of the batch, records the per-pair samples as one result named
// `name` with params {allocator, size}. Returns the median per-pair time (0 if the self-check
// failed or nothing was measured). Samples are written to a region outside the heap while
// timing, so result storage does not change the heap between sizes.
//
// reference_ns: median of the reference allocator for the same pattern (0 = none). A real
// allocator cannot pair faster than its reference by more than noise; if it does, the result
// says so in its note.
template <class Adapter>
double add_pair_result(olt::Context& ctx, Adapter& a, const std::string& name, size_t size, std::string note = {},
                       double reference_ns = 0)
{
    const olt::Params params{{"allocator", Adapter::name()}, {"size", size_label(size)}};
    if (!allocates_correctly(a, size)) {
        ctx.add_result(name, params, {}, "self-check failed: allocate() returned null or a misaligned block");
        return 0;
    }

    const olt::Config& cfg = ctx.config();
    // The adapter's state (top pointer, free-list head) must live in memory across the
    // batch: otherwise the compiler keeps it in a register and folds a pair into nothing.
    auto op = [&a, size]() {
        void* p = a.allocate(size);
        olt::do_not_optimize(p);
        a.deallocate(p, size);
        keep_state(a);
    };

    Region out(cfg.samples * sizeof(double));
    if (!out.ok()) {
        ctx.add_result(name, params, {}, "sample buffer allocation failed, lower --samples");
        return 0;
    }

    const uint64_t n = olt::batch_size(ctx, op);
    for (size_t i = 0; i < cfg.warmup; ++i) olt::batch_run_ns(op, n);
    double* s = reinterpret_cast<double*>(out.data());
    for (size_t i = 0; i < cfg.samples; ++i) s[i] = static_cast<double>(olt::batch_run_ns(op, n)) / static_cast<double>(n);

    olt::Timed t;
    t.ops_per_sample = n;
    t.samples.assign(s, s + cfg.samples);
    const double med = median_of(t.samples);
    if (reference_ns > 0 && med > 0 && med < reference_ns) {
        if (!note.empty()) note += "; ";
        note += "self-check failed: faster than its reference for the same pattern, timing suspect";
    }
    ctx.add_timed_result(name, params, std::move(t), std::move(note));
    return med;
}

}  // namespace olt::alloc
