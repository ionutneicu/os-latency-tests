# Allocation on an aged heap: churn and holes

**Benchmark:** `alloc.churn` → results `alloc.churn.epoch` (per profile and allocator), `alloc.churn` (per
call: `call` = `malloc` or `free`) and `alloc.churn.holes` (per request) ·
source: [src/benchmarks/alloc_churn.cpp](../../src/benchmarks/alloc_churn.cpp), shared core
[src/benchmarks/alloc_util.hpp](../../src/benchmarks/alloc_util.hpp)

## Goal

Know what a `malloc()`/`free()` pair costs in a long-running program, where the heap is full of holes
and the sizes are mixed. The best case ([Heap allocator](alloc.md)) cannot show this: there the same
block comes straight back.

## Phase 1: churn

A fixed live set of 256 MiB. Each step frees a random live block and allocates a new one of a random
size from a profile:

| profile | request sizes |
|---|---|
| `same` | 64 B |
| `small` | 16 B to 1 KiB |
| `medium` | 1 to 64 KiB |
| `wide` | 16 B to 1 MiB |

Each (profile, allocator) runs in its own forked process, so the result does not depend on the order
of the tests. All allocators see the same seeded operation sequence.

* **Epochs:** 8 epochs of 200 000 steps. Each epoch is timed as one batch, so its value is the average
  cost of one step (free + allocate). Repeated epochs show drift.
* **Calls:** single `free` and `malloc` calls, one sample each, with the clock read inside. Small values
  sit at the clock floor and are flagged as such.
* **Memory:** address space held by the allocator, divided by the live bytes. For glibc it is the arena
  plus directly mapped blocks (`mallinfo2`); for `size_class` it is the bytes carved from its reserve.
  Untouched blocks are not resident, so RSS is not used.

Allocators: `malloc`, `new`, and `size_class`, the reference that frees: one LIFO free list per
power-of-two size, memory reserved up front, no merging, no return. It is the fastest allocator that
supports arbitrary frees, and it pays for that in memory.

Harness memory (the slot table of live blocks and the sample buffers) lives outside the allocator heap.
The slot table is still a cache-missing structure, so the absolute numbers include those misses, and
only the ratios between allocators are meaningful. The `alloc.malloc_free` best case is about 7 ns for
`malloc` at 64 B; the churn figure is about 145 ns for the same size because each random free and
allocation touches a random block in a 256 MiB heap.

## Phase 2: holes

An arena of 16 384 blocks of 4 KiB is filled, then every second block is freed. Bursts of 1024
`malloc()` calls are timed, each burst in its own process:

* `fit` (4 KiB): reuses a hole, the free-list path. Each round frees its burst, so the next round
  reuses the same holes.
* `no_fit` (8 KiB): no hole is big enough, so every round takes new memory from the top of the heap.
  The blocks are kept until all rounds are done; if they were freed each round, they would coalesce
  back into the top and the next round would reuse memory that is already touched. This case is capped
  at 512 MiB of kept blocks (64 rounds at 8 KiB).

The issue measured 92 ns against 1158 ns on a laptop. On the cloud VM the fit path was 26 to 33 ns and
the no-fit path 1.7 to 1.8 µs, a gap of about 50 to 70 times: the cost of a heap whose holes are the
wrong size. A program that frees blocks of one size and allocates another sees this cost.

## Reading the result

Measured on a cloud VM (Xeon 2.1 GHz, kernel 6.18); the laptop numbers will differ.

* `same`: flat across epochs means no degradation. Epoch 1 is slightly higher (warm-up of the heap).
* Averages per operation, over the runs made so far: `same` malloc 130 to 210 ns and `size_class` 55 ns;
  `small` malloc 260 to 270 ns and `size_class` 60 ns; `medium` malloc 540 to 570 ns and `size_class` 35 to
  41 ns; `wide` malloc 420 to 530 ns and `size_class` 35 to 44 ns. The gap to the reference grows with the
  spread of sizes, from about 2 times in `same` to about 12 to 15 times in `medium` and `wide`.
* **The run-to-run spread is large.** Two runs of the same benchmark on the same VM gave `same` malloc at
  130 and 210 ns. Until repeats ([#47](https://github.com/ionutneicu/os-latency-tests/issues/47)) show which
  part is stable, read the figures as ranges, not as values.
* The per-call tails are where the averages hide the cost: `malloc` p99 is about 1 to 1.3 µs for a call in
  `small` and `medium`, against a median of about 50 to 430 ns.
* `wide`: sizes above the mmap threshold go to `mmap`/`munmap`; the epoch values vary a lot between
  epochs, so repeat the run before reading a single number.
* `size_class`: 1.0 to 1.6 times the address space of the live data, against 1.0 to 1.3 for malloc.
  The speed is bought with that memory.

## Not in this version

* Duration tiers ([#34](https://github.com/ionutneicu/os-latency-tests/issues/34)): the epochs and bursts are fixed.
* Repeated runs and the spread between them ([#47](https://github.com/ionutneicu/os-latency-tests/issues/47)).
  Medium and wide need at least three repeats before their ratios are trusted.

## Using it in C++

If the hot path frees blocks in an order you do not control, measure your actual mix before choosing an
allocator. A fixed-size pool fits `same`; a size-class pool trades memory for speed on `small` to `wide`.
