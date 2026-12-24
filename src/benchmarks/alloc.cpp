// Allocator pair latency: allocate one block and free it at once, per block size, for the
// real allocators (malloc, new) and the reference allocators (null_pool, stack, slab) that
// set the floor for that pattern. Each pair is batch timed (see alloc_util.hpp), so the
// clock read is negligible even for the cheapest references.
//
// Only the reuse case is measured here: the same block comes back on every pair and its
// bytes are never written. First-touch cost, fragmentation and mixed sizes are in
// alloc.churn; the allocation-only comparison is in alloc.vs_fastest.

#include "alloc_util.hpp"
#include "olt/benchmark.hpp"

using olt::alloc::add_pair_result;

OLT_BENCHMARK("alloc.malloc_free",
              "allocate and free one block at once, per allocator (malloc, new; references null_pool, stack, "
              "slab), for block sizes from 16 B to 16 MiB (alloc.malloc_free)")
{
    for (size_t size = 16; size <= (16u << 20); size *= 4) {
        olt::alloc::NullPool null_alloc;
        add_pair_result(ctx, null_alloc, "alloc.malloc_free", size,
                        "reference: the harness cost with no allocator, the floor");

        olt::alloc::Stack stack_alloc(size);
        add_pair_result(ctx, stack_alloc, "alloc.malloc_free", size, "reference: LIFO bump pointer");

        // The slab is the reference for malloc and new: one block, reused, same pattern.
        olt::alloc::Slab slab_alloc(size, 2);
        const double slab_ns = add_pair_result(ctx, slab_alloc, "alloc.malloc_free", size,
                                               "reference: one block size on a free list");

        olt::alloc::Malloc malloc_alloc;
        add_pair_result(ctx, malloc_alloc, "alloc.malloc_free", size,
                        size == 16 ? "best case: the same block is reused on every pair and its bytes are never written" : "",
                        slab_ns);

        olt::alloc::New new_alloc;
        add_pair_result(ctx, new_alloc, "alloc.malloc_free", size, "", slab_ns);
    }
}
