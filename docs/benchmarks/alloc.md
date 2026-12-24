# Heap allocator: allocate and free

**Benchmark:** `alloc.malloc_free` → results `alloc.malloc_free` per `allocator` and block `size` ·
source: [src/benchmarks/alloc.cpp](../../src/benchmarks/alloc.cpp), shared core
[src/benchmarks/alloc_util.hpp](../../src/benchmarks/alloc_util.hpp)

## Goal

Know what one allocate-and-free pair costs per block size, for `malloc()` and `operator new`,
and how far that is from the cheapest allocator the pattern allows, before putting either on the hot path.

## What is measured

One allocation immediately followed by freeing that same block, for sizes 16 B to 16 MiB:

```cpp
void* p = std::malloc(size);   // allocate
olt::do_not_optimize(p);
std::free(p);                  // free: the same block comes back next pair
```

Each pair is timed in a batch: one clock read around n pairs, divided by n, with n set by the
engine so a batch lasts at least 100 clock reads. A single pair is often shorter than the clock
read itself, so per-call timing would only measure the clock.

Five allocators run at every size:

| `allocator` | What it is | Role |
|---|---|---|
| `malloc` | glibc `malloc()` / `free()` | real allocator |
| `new` | `operator new` / `operator delete` (through `std::allocator<char>`) | real allocator |
| `slab` | fixed block size, free list of two blocks | reference: one size, reused |
| `stack` | LIFO bump pointer, free rewinds it | reference: no free list |
| `null_pool` | returns a fixed address, frees nothing | reference: the harness cost |

The references are the floor for this pattern: a real allocator cannot pair faster than the slab
reference by more than noise. If it does, its note says `self-check failed` and the timing is suspect.

Memory for the references and for the sample buffer comes from `mmap`, outside the malloc heap,
so one size's results do not change the heap state of the next.

The best case is the point of this benchmark: the same block comes back on every pair and its
bytes are never written, so first-touch page faults are excluded.

## Reading the result

Measured on a cloud VM (Xeon 2.1 GHz, 4 vCPU, kernel 6.18); the laptop numbers will differ.

* Small blocks: about 9 ns for `malloc` and 13 ns for `new` at 16 B to 1 KiB. glibc's per-thread cache
  serves them; `new` goes through the same allocator with more calls on the way.
* At 4 KiB and above the cost steps up to about 42–45 ns for both: above the tcache size limit, glibc
  takes its slower path.
* The references are one to two orders of magnitude cheaper: `slab` about 1.5 ns, `stack` about 1 to
  2 ns. A free-list pop and push that reuses the same block stays in the store buffer, so the CPU
  forwards it with almost no delay. The gap is what a pool gains over `malloc` when the pattern allows one.
* Real programs are worse than this best case: fragmented heaps, other threads allocating, and first
  use of fresh pages (see [Aged heap: churn](alloc-churn.md)).
* `null_pool` shows the harness loop itself. Its p50 is below the clock read, so the result is a floor,
  not a cost of an allocator.

## Using it in C++

Allocate up front; reuse on the hot path:

```cpp
// Before: one heap allocation per message.
void on_message(const Msg& m) {
    auto buf = std::make_unique<char[]>(m.size);   // malloc on every call
    decode(m, buf.get());
}

// After: a buffer kept for the life of the handler.
class Handler {
    std::vector<char> buf_;                        // grows once, then reused
public:
    explicit Handler(size_t max) { buf_.reserve(max); }
    void on_message(const Msg& m) {
        buf_.resize(m.size);                       // no allocation once warmed up
        decode(m, buf_.data());
    }
};
```

* For many small short-lived objects, use an arena or pool (see [Container memory](pattern-alloc.md)).
* Touch (pre-fault) buffers at start-up and consider `mlockall` so the first hot-path use does not page-fault.
* Allocator replacements (jemalloc, tcmalloc, mimalloc) change these numbers: run the benchmark with
  `LD_PRELOAD` to compare.
