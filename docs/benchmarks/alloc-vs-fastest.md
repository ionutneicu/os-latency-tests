# Allocation only: real allocators against the fastest implementable one

**Benchmark:** `alloc.vs_fastest` → results `alloc.vs_fastest` per `condition`, `allocator` and block `size` ·
source: [src/benchmarks/alloc_vs_fastest.cpp](../../src/benchmarks/alloc_vs_fastest.cpp), shared core
[src/benchmarks/alloc_util.hpp](../../src/benchmarks/alloc_util.hpp)

## Goal

Know how far `malloc()` and `operator new` are from the cheapest allocator a program could actually
implement, per block size, and in which conditions a custom allocator pays off. The report says where
the gain is large and where it is marginal.

## Limit: nothing is freed

A bump pointer can only release everything at once. The result is an upper bound on what a custom
allocator could save, and it is valid for allocate-then-release-all patterns: per request, per frame,
per phase. For individually freed, long-lived objects it overstates the gain.
[Aged heap: churn](alloc-churn.md) is the honest comparison for those.

## What is measured

Each round allocates `n` blocks of one size inside a timed loop, then releases all of them outside it.
Round length is at most 512 MiB of address space, and at least 32 allocations. A sample is one round
divided by `n`.

| `allocator` | What it is | Role |
|---|---|---|
| `bump` | pointer += size, nothing written | ideal, optimistic: no header |
| `bump_header` | pointer += size, one header word per block | ideal, the fair one |
| `pmr_monotonic` | `std::pmr::monotonic_buffer_resource` over a fixed region, no upstream | standard, no free |
| `malloc` | glibc `malloc()` | real |
| `new` | `operator new` | real |

Conditions, both reported:

* **`fresh`**: each round in its own process, on untouched memory. The first write to each page takes
  a page fault. That is the cost of heap growth.
* **`prefault`**: one discarded round first, glibc trimming and the mmap threshold raised so freed
  memory stays mapped, and bump regions already touched. This isolates the allocator's logic.

## Reading the result

Measured on a cloud VM (Xeon 2.1 GHz, kernel 6.18); the laptop numbers will differ.

* **Fresh memory is dominated by page faults.** From 4 KiB up, `bump_header` costs about 0.8 to 1 times
  `malloc`: both write a header into each new block, so both pay the fault. A bump allocator without
  the header write looks about 1000 times faster only because it skips the fault. That is not a gain
  a real allocator can keep.
* **Pre-faulted memory isolates the logic.** `malloc` and `new` cost about 20 to 50 ns per block here,
  against 2 to 6 ns for the bump references and `pmr_monotonic`. That gap is the gain of a custom arena
  when its memory is already in use.
* **`pmr_monotonic` is close to the hand-written bump pointer**, about 2 to 3 ns at every size but the
  largest, so the standard library gives nearly the speed of the custom code when frees are not needed.
* **Rounds at 1 MiB and above are short.** A round of 32 allocations there takes less than 100 clock
  reads; the note says so. Those samples carry the clock read and should be read as bounds, not values.
* **The self-check** flags a real allocator more than 20 % below its ideal, when the ideal is at least
  5 ns. Below that the ideal is within the noise of a batched sample (about 0.5 ns here), so the check
  does not apply. Single repeats are noisy by about 5 to 10 %; [#47](https://github.com/ionutneicu/os-latency-tests/issues/47)
  will measure the spread and tighten the band.
* **Fresh memory depends on the kernel's page policy.** On the kernel measured, anonymous memory gets
  16 KiB folios (multi-size THP, `hugepages-16kB: always`), so glibc's heap takes about a quarter of the
  faults per byte of a base-page mapping. The reserved regions use the same default policy, so the
  comparison is fair here. `results.json` does not yet record that setting; a run on a kernel with
  other settings can move the fresh rows.

## Using it in C++

Allocate once per request, frame or phase, and release it all at once:

```cpp
// Before: one heap allocation per object, freed one by one.
void handle(const Request& r) {
    auto* parts = new Part[r.count];      // malloc on every request
    process(parts, r.count);
    delete[] parts;
}

// After: one arena for the request, reset at the end.
class RequestArena {
    std::pmr::monotonic_buffer_resource res_{64 * 1024};  // grows once, then reused
public:
    std::pmr::memory_resource* resource() { return &res_; }
    void reset() { res_.release(); }
};
```

Keep the arena's memory touched before the hot path (run one request at start-up) so the first request
does not pay the page faults shown in the `fresh` condition.
