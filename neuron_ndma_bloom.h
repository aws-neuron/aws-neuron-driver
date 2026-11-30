// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * neuron_ndma_bloom.h - rolling bloom filter for DMA RAW hazard detection
 *
 * =============================================================================
 * PURPOSE
 * =============================================================================
 *
 * The async zerocopy h2t DMA path submits writes without waiting for them to
 * land. A subsequent read of the same memory is a read-after-write (RAW) hazard
 * that the hardware does not order for us. To detect the hazard we need a
 * cheap, bounded-memory "has anything in flight touched this range?" test.
 *
 * A rolling (generational) bloom filter gives us that: writes are inserted,
 * reads are checked, and the filter self-cleans by rotating through a small
 * ring of sub-filters instead of ever needing per-entry deletion.
 *
 * Two independent instances are used, because buffered DMA is asymmetric:
 *
 *   HBM / non-buffered  A write is logically done once the DMA descriptor
 *                       completes. Short tenure, few outstanding granules.
 *
 *   Host w/ buffering   A write is NOT done when the DMA to the bounce buffer
 *                       completes - it is done when the memcpy out of the
 *                       bounce buffer into the user buffer runs, which happens
 *                       when the completion context is retired. Much longer
 *                       tenure, many more outstanding granules.
 *
 * Hence one parameterizable implementation, two very different parameter sets.
 *
 * =============================================================================
 * DESIGN
 * =============================================================================
 *
 * Granules
 *   Addresses are quantized to power-of-two granules (granule_shift). A
 *   [addr, addr+len) range covers 1..N granules; each granule is a separate
 *   bloom key. Coarser granules mean fewer insertions (cheaper, lower load)
 *   at the cost of more *coarse* false positives (adjacent-but-disjoint
 *   buffers colliding). That is a correctness-safe trade: a false positive
 *   costs a barrier, never a wrong answer.
 *
 * Rolling sub-filters
 *   num_filters sub-filters of m bits each. insertion_cnt selects the filter
 *   currently accepting inserts:
 *
 *       cur_idx = (insertion_cnt / insertions_per_filter) % num_filters
 *
 *   When insertion_cnt rolls the index forward, the newly-entered sub-filter is
 *   zeroed. That is the only cleanup mechanism - there is no delete.
 *
 *   *** SIZING INVARIANT ***
 *   Zeroing a sub-filter forgets everything in it. So:
 *
 *       num_filters * insertions_per_filter  >  max outstanding granules
 *
 *   must hold, or a still-in-flight write can be forgotten and a real hazard
 *   missed (a false NEGATIVE, which is a correctness bug, unlike a false
 *   positive). Both parameter sets below are provisioned with headroom, and
 *   ndma_bf_insert() counts violations in stats.capacity_exceeded so the
 *   invariant is observable in the field rather than assumed.
 *
 * Bounded scan depth
 *   A check does not have to scan all num_filters. We keep two independent
 *   monotonic counters, granules_inserted and granules_removed (removed is
 *   bumped when a completion context retires). Their difference bounds how far
 *   back live data can be, so we only scan the sub-filters that cover that many
 *   insertions. When the queue is shallow, a check touches one sub-filter.
 *
 *   Two counters rather than one signed level: insert and retire happen on
 *   different code paths, and each only ever increments its own counter, so
 *   neither has to read the other's value.
 *
 *   *** IN-ORDER RETIRE PRECONDITION ***
 *   The differential bounds how far back live data is only if retire is FIFO:
 *   it says "N granules are live", and we turn that into "the oldest live
 *   insertion is at most N insertions back", which is only true if nothing
 *   newer retired ahead of something older. That holds for the intended caller
 *   - ndma_ctx_queue_pop_head() (neuron_dma.c) only ever pops head, so contexts
 *   retire strictly in order. The harness sweeps a reorder window to show what
 *   breaking it costs; at a window of 16+ ops it produces real false negatives.
 *   A caller that cannot guarantee in-order retire must force a full scan by
 *   passing max_ops large enough that the bound reaches capacity (no separate
 *   API needed for it).
 *
 * DMB reset (the interesting bit)
 *   When an HBM RAW overlap is found the driver inserts a barrier (a
 *   read/write of a scratch HBM location tied to the DMA engine) ahead of the
 *   overlapping descriptor. Once that barrier is placed, *every* write inserted
 *   before it is ordered - so the entire filter contents are now irrelevant and
 *   can be thrown away. ndma_bf_reset() does exactly that, which drops
 *   subsequent scan depth back to one sub-filter and drops the false positive
 *   rate back to zero.
 *
 *   The barrier does NOT retire the remainder of the request that triggered it:
 *   ops after the barrier within the same request are still in flight, so the
 *   caller keeps checking with max_ops set to the remaining op count (see
 *   ndma_bf_check()). Reset-on-barrier plus bounded re-check of the request
 *   remainder is what keeps this cheap.
 *
 * Hash
 *   XXH3-64 over the 8-byte granule index, then Kirsch-Mitzenmacher to derive
 *   up to k=4 indices from the one hash (h1 + i*h2, h2 forced odd, m a power of
 *   two). One multiply-chain per granule, no per-k rehash.
 *
 *   NOTE: the kernel's lib/xxhash only provides xxh32/xxh64, not XXH3. Since
 *   our key is always exactly 8 bytes we only need XXH3's 4-to-8 byte path,
 *   which is short enough to vendor verbatim (see ndma_bf_xxh3_u64()).
 *
 * Locking
 *   None. The filter is expected to live inside struct ndma_h2t_dma_ioq and be
 *   called under the lock that already serializes that queue. Bit ops are
 *   deliberately non-atomic.
 *
 */

#ifndef NEURON_NDMA_BLOOM_H
#define NEURON_NDMA_BLOOM_H

#include <linux/kernel.h>
//#include <linux/slab.h>
//#include <linux/mm.h>
//#include <linux/bitops.h>
//#include <linux/string.h>

#define NDMA_BF_MAX_K 4

/**
 * struct ndma_bloom_filter - rolling bloom filter for DMA RAW hazard detection
 *
 * Embedded by value in the owning object (e.g. struct ndma_h2t_dma_ioq); only
 * the bit array is separately allocated. 100% self contained: it holds no
 * pointers to, and makes no assumptions about, the caller's request or context
 * tracking.
 *
 * @num_filters:           number of rolling sub-filters (power of two)
 * @k:                     hashes per key, 1..NDMA_BF_MAX_K
 * @m:                     bits per sub-filter (power of two, >= BITS_PER_LONG)
 * @insertion_cnt:         running count of granule insertions; selects the
 *                         sub-filter currently accepting inserts. Zeroed by
 *                         ndma_bf_reset() (DMB optimization).
 * @insertions_per_filter: insertions before rolling to the next sub-filter
 *                         (power of two)
 * @granule_shift:         addr >> granule_shift == granule index
 * @granules_inserted:     monotonic count of granules inserted (wraps)
 * @granules_removed:      monotonic count of granules retired (wraps); bumped
 *                         by the caller when a completion context retires
 * @granules_reset_mark:   value of @granules_inserted at the last reset. Lets
 *                         outstanding drop to zero on reset while still
 *                         tolerating removes that arrive for pre-reset
 *                         contexts, without either counter going backwards.
 * @max_observed_gpo:      largest granule span seen for a single op; used to
 *                         convert a caller-supplied op count into a granule
 *                         bound in ndma_bf_check(). Zeroed by reset.
 */
struct ndma_bloom_filter {
	u32 num_filters;
	u32 k;
	u32 m;
	u32 insertion_cnt;
	u32 insertions_per_filter;
	u32 granule_shift;
	u32 granules_inserted;
	u32 granules_removed;
	u32 granules_reset_mark;
	u32 max_observed_gpo;

	/* derived at init - masks/shifts so the hot path has no divides */
	u32 m_mask;                /* m - 1 */
	u32 nf_mask;               /* num_filters - 1 */
	u32 ipf_mask;              /* insertions_per_filter - 1 */
	u32 ipf_shift;             /* log2(insertions_per_filter) */
	u32 words_per_filter;      /* m / BITS_PER_LONG */
	u32 cur_idx;               /* sub-filter currently accepting inserts */

	unsigned long *bits;       /* num_filters * m bits, sub-filters contiguous */

	/* observability - cheap, and the only way to know the filter is sized right */
	struct ndma_bloom_stats {
		u64 inserts;             /* ndma_bf_insert() calls */
		u64 granules_in;         /* granules inserted */
		u64 checks;              /* ndma_bf_check() calls */
		u64 positives;           /* checks that reported a possible overlap */
		u64 filters_scanned;     /* sub-filters examined across all checks */
		u64 resets;              /* ndma_bf_reset() calls */
		u64 capacity_exceeded;   /* SIZING INVARIANT violations - must stay 0 */
	} stats;
};


/**
 * ndma_bf_init() - initialize a filter and allocate its bit array
 *
 * @bf: filter, embedded by value in the owner
 * @num_filters: rolling sub-filter count, power of two
 * @m: bits per sub-filter, power of two, >= BITS_PER_LONG
 * @k: hashes per key, 1..NDMA_BF_MAX_K
 * @insertions_per_filter: insertions before rolling, power of two
 * @granule_shift: log2 of the granule size in bytes
 *
 * Powers of two are required, not merely preferred: it keeps the hot path free
 * of divides and, more importantly, makes the rolling index exact across the
 * u32 wrap of @insertion_cnt.
 *
 * Return: 0 on success, -errno on failure.
 */
int ndma_bf_init(struct ndma_bloom_filter *bf, u32 num_filters, u32 m,
			u32 k, u32 insertions_per_filter, u32 granule_shift);

/**
 * ndma_bf_term() - release the filter's bit array
 * @bf: filter, embedded by value in the owner
 */
void ndma_bf_term(struct ndma_bloom_filter *bf);

/**
 * ndma_bf_insert() - record a write to [addr, addr+len)
 *
 * @bf:      filter
 * @address: target address of the DMA transfer
 * @len:     length of the DMA transfer
 * Inserts every granule the range touches into the sub-filter currently
 * accepting inserts, rolling (and zeroing) into the next sub-filter as
 * @insertion_cnt crosses @insertions_per_filter.
 *
 * Return: number of granules inserted, so the caller can hand it straight back
 *         to ndma_bf_remove_granules() at retire time instead of re-deriving
 *         the span (and without the filter needing to remember anything about
 *         the caller's contexts).
 */
u32 ndma_bf_insert(struct ndma_bloom_filter *bf, u64 addr, u64 len);

/**
 * ndma_bf_check() - does [addr, addr+len) possibly overlap an in-flight write?
 *
 * @bf: filter,
 * @address: target address of the DMA transfer
 * @len:     length of the DMA transfer
 * @max_ops: -1 to bound the scan by the inserted/removed granule differential;
 *           otherwise the number of ops that could still be in flight, which is
 *           converted to a granule bound via @max_observed_gpo.
 *
 * The @max_ops >= 0 form is what the post-barrier path uses: after a DMB the
 * filter has been reset, but the ops remaining in the request that triggered
 * the barrier are still in flight, so the caller bounds the scan by that
 * remainder rather than by the (now meaningless) global differential.
 *
 * Return: false means definitely no overlap. true means possible overlap -
 *         false positives are expected and are safe (they cost a barrier on
 *         HBM, or a block on buffered host writes). False negatives are a
 *         correctness bug and are not possible as long as the sizing invariant
 *         and the in-order retire precondition both hold (see file header).
 */
bool ndma_bf_check(struct ndma_bloom_filter *bf, u64 addr, u64 len,
			  s32 max_ops);

/** NDMA_BF_MAX_OPS_ALL - @max_ops value selecting the inserted/removed differential */
#define NDMA_BF_MAX_OPS_ALL (-1)

/**
 * ndma_bf_remove() - retire the granules covered by [addr, addr+len)
 *
 * @bf: filter
 * @address: target address of the DMA transfer
 * @len:     length of the DMA transfer
 *
 * Convenience form for callers that would rather re-derive the span than carry
 * the count from insert time.
 *
 * Return: number of granules retired.
 */
u32 ndma_bf_remove(struct ndma_bloom_filter *bf, u64 addr, u64 len);

/**
 * ndma_bf_reset() - drop all filter state (post-barrier optimization)
 *
 * @bf: filter
 *
 * Valid only when the caller has established that every previously inserted
 * write is now ordered ahead of all future reads - i.e. a barrier/DMB has been
 * placed. Clears the bits, restarts the rolling sequence at sub-filter 0, and
 * marks outstanding as zero.
 *
 * The memset is over the whole bit array (2KB for the HBM parameter set). The
 * cheaper alternative - zero only sub-filter 0 and clamp scan depth to
 * insertions-since-reset - was rejected for the prototype: it saves ~100ns on a
 * path that just paid for a barrier, and it costs an invariant that has to hold
 * across the u32 wrap of insertion_cnt.
 */
void ndma_bf_reset(struct ndma_bloom_filter *bf);

/*
 * -----------------------------------------------------------------------------
 * parameter sets
 * -----------------------------------------------------------------------------
 *
 * HBM / non-buffered host
 *   Short tenure - a write is done when its DMA descriptor completes, so at
 *   most ~256 granules outstanding (DMA can have a max of 256 transactions in 
 *   flight). 4 x 128 = 512 slots is 1.5x headroom.
 *   Only actual DMA descriptors are inserted.
 *   Footprint: 4 * 4096 bits = 2 KB.
 *
 * Buffered host writes
 *   Long tenure - a write is not done until the bounce-buffer memcpy runs at
 *   context retire, so every outstanding context counts. 1024 contexts x
 *   256 KB (64 x 4K pages) is 5 granules per context worst case at a 64K
 *   granule => 5120 granules outstanding. 16 x 512 = 8192 slots.
 *   Non-buffered host writes can share this filter with a tighter outstanding
 *   count; they just make the scan shallower.
 *   Footprint: 16 * 32768 bits = 64 KB.
 */

#define NDMA_BF_HBM_NUM_FILTERS    4
#define NDMA_BF_HBM_M              4096
#define NDMA_BF_HBM_K              3
#define NDMA_BF_HBM_IPF            128
#define NDMA_BF_HBM_GRANULE_SHIFT  16      /* 64K; 14 == the original 16K */
#define NDMA_BF_HBM_MAX_GRANULES   256

#define NDMA_BF_HOST_NUM_FILTERS   16
#define NDMA_BF_HOST_M             32768
#define NDMA_BF_HOST_K             4
#define NDMA_BF_HOST_IPF           512
#define NDMA_BF_HOST_GRANULE_SHIFT 16      /* 64K */
#define NDMA_BF_HOST_MAX_GRANULES  5120

static inline int ndma_bf_init_hbm(struct ndma_bloom_filter *bf)
{
	return ndma_bf_init(bf, NDMA_BF_HBM_NUM_FILTERS, NDMA_BF_HBM_M,
			    NDMA_BF_HBM_K, NDMA_BF_HBM_IPF,
			    NDMA_BF_HBM_GRANULE_SHIFT);
}

static inline int ndma_bf_init_host(struct ndma_bloom_filter *bf)
{
	return ndma_bf_init(bf, NDMA_BF_HOST_NUM_FILTERS, NDMA_BF_HOST_M,
			    NDMA_BF_HOST_K, NDMA_BF_HOST_IPF,
			    NDMA_BF_HOST_GRANULE_SHIFT);
}

#endif

