// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * neuron_ndma_bloom.c - rolling bloom filter for DMA RAW hazard detection
 *
 */
#define pr_fmt(fmt) "%s:%s: " fmt, KBUILD_MODNAME, __func__

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/bitops.h>
#include <linux/string.h>
#include "neuron_ndma_bloom.h"

/*
 * -----------------------------------------------------------------------------
 * hash
 * -----------------------------------------------------------------------------
 */

/*
 * XXH3-64 constants, from xxHash 3.6.0 xxhash.h:
 *   PRIME_MX2                    = 0x9FB21C651E98DF25
 *   XXH_readLE64(XXH3_kSecret+8)  = 0x1CAD21F72C81017C
 *   XXH_readLE64(XXH3_kSecret+16) = 0xDB979083E96DD4DE
 */
#define NDMA_BF_XXH_PRIME_MX2  0x9FB21C651E98DF25ULL
#define NDMA_BF_XXH_SECRET_08  0x1CAD21F72C81017CULL
#define NDMA_BF_XXH_SECRET_16  0xDB979083E96DD4DEULL

/**
 * ndma_bf_xxh3_u64() - XXH3_64bits() of an 8-byte little-endian key, seed 0
 *
 * This is upstream XXH3_len_4to8_64b() specialized to len == 8 and seed == 0,
 * with the 32-bit loads folded into shifts of the u64 key:
 *
 *   input1 = LE32(key[0..3]) = (u32)key         -> input1 << 32 == key << 32
 *   input2 = LE32(key[4..7]) = (u32)(key >> 32) -> input2       == key >> 32
 *
 * Little-endian only, which every platform this driver builds for is.
 * Vendored because the kernel's lib/xxhash has xxh32/xxh64 but no XXH3.
 */
static inline u64 ndma_bf_xxh3_u64(u64 key)
{
	u64 h = ((key >> 32) + (key << 32)) ^
		(NDMA_BF_XXH_SECRET_08 ^ NDMA_BF_XXH_SECRET_16);

	/* XXH3_rrmxmx(keyed, 8) */
	h ^= rol64(h, 49) ^ rol64(h, 24);
	h *= NDMA_BF_XXH_PRIME_MX2;
	h ^= (h >> 35) + 8;
	h *= NDMA_BF_XXH_PRIME_MX2;
	return h ^ (h >> 28);
}

/**
 * ndma_bf_hash_idx() - derive k bit indices for a granule
 * @bf: filter
 * @granule: granule index (the bloom key)
 * @idx: out, at least @bf->k entries
 *
 * Kirsch-Mitzenmacher double hashing: one XXH3 call, k indices as
 * (h1 + i*h2) mod m. h2 is forced odd so it generates all residues mod a
 * power-of-two m.
 */
static inline void ndma_bf_hash_idx(const struct ndma_bloom_filter *bf,
				    u64 granule, u32 *idx)
{
	u64 h = ndma_bf_xxh3_u64(granule);
	u32 h1 = (u32)h;
	u32 h2 = (u32)(h >> 32) | 1u;
	u32 i;

	for (i = 0; i < bf->k; i++) {
		idx[i] = h1 & bf->m_mask;
		h1 += h2;
	}
}

/*
 * -----------------------------------------------------------------------------
 * bit array helpers - non-atomic by design, caller serializes
 * -----------------------------------------------------------------------------
 */

static inline unsigned long *ndma_bf_filter_words(const struct ndma_bloom_filter *bf,
						  u32 filter_idx)
{
	return bf->bits + (size_t)filter_idx * bf->words_per_filter;
}

static inline void ndma_bf_set(unsigned long *w, u32 bit)
{
	w[bit / BITS_PER_LONG] |= 1UL << (bit % BITS_PER_LONG);
}

static inline bool ndma_bf_test(const unsigned long *w, u32 bit)
{
	return (w[bit / BITS_PER_LONG] >> (bit % BITS_PER_LONG)) & 1UL;
}

static inline void ndma_bf_zero_filter(struct ndma_bloom_filter *bf, u32 filter_idx)
{
	memset(ndma_bf_filter_words(bf, filter_idx), 0,
	       (size_t)bf->words_per_filter * sizeof(unsigned long));
}

/*
 * -----------------------------------------------------------------------------
 * range -> granule span
 * -----------------------------------------------------------------------------
 */

/**
 * ndma_bf_span() - granules covered by [addr, addr+len)
 * @first_granule: out, index of the first granule
 *
 * Return: number of granules, 0 for a zero-length range.
 */
static inline u32 ndma_bf_span(const struct ndma_bloom_filter *bf,
			       u64 addr, u64 len, u64 *first_granule)
{
	u64 first, last;

	if (!len)
		return 0;

	first = addr >> bf->granule_shift;
	last  = (addr + len - 1) >> bf->granule_shift;
	*first_granule = first;
	return (u32)(last - first + 1);
}

/*
 * -----------------------------------------------------------------------------
 * public API
 * -----------------------------------------------------------------------------
 */

/**
 * ndma_bf_init() - initialize a filter and allocate its bit array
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
			u32 k, u32 insertions_per_filter, u32 granule_shift)
{
	u32 shift;

	memset(bf, 0, sizeof(*bf));

	if (!num_filters || (num_filters & (num_filters - 1)))
		return -EINVAL;
	if (m < (u32)BITS_PER_LONG || (m & (m - 1)))
		return -EINVAL;
	if (!k || k > NDMA_BF_MAX_K)
		return -EINVAL;
	if (!insertions_per_filter ||
	    (insertions_per_filter & (insertions_per_filter - 1)))
		return -EINVAL;
	if (granule_shift >= 64)
		return -EINVAL;

	bf->num_filters           = num_filters;
	bf->m                     = m;
	bf->k                     = k;
	bf->insertions_per_filter = insertions_per_filter;
	bf->granule_shift         = granule_shift;

	bf->m_mask           = m - 1;
	bf->nf_mask           = num_filters - 1;
	bf->ipf_mask          = insertions_per_filter - 1;
	bf->words_per_filter = m / BITS_PER_LONG;

	for (shift = 0; (1u << shift) != insertions_per_filter; shift++)
		;
	bf->ipf_shift = shift;

	bf->bits = kvzalloc((size_t)num_filters * bf->words_per_filter *
			    sizeof(unsigned long), GFP_KERNEL);
	if (!bf->bits)
		return -ENOMEM;

	return 0;
}

/**
 * ndma_bf_term() - release the filter's bit array
 */
void ndma_bf_term(struct ndma_bloom_filter *bf)
{
	if (bf->bits) {
		kvfree(bf->bits);
	}
	bf->bits = NULL;
}

/**
 * ndma_bf_outstanding() - granules believed to still be in flight
 *
 * granules_inserted - max(granules_removed, granules_reset_mark). The reset mark
 * lets ndma_bf_reset() drop outstanding to zero (the barrier ordered everything)
 * while removes for pre-reset contexts still arrive harmlessly afterwards.
 *
 * Written as min() over the two distances rather than max() over the two counters
 * so that every subtraction is modular and wrap-correct on its own, leaving only
 * an unsigned compare of two distances. The max() form needs signed serial-number
 * arithmetic ((s32)(a - b) > 0), which holds only while the gap stays under 2^31.
 *
 * Neither distance can wrap: @since_remove is bounded by real in-flight granules,
 * and ndma_bf_insert() drags granules_reset_mark forward so @since_reset never
 * exceeds num_filters * insertions_per_filter. Without that clamp, a filter that
 * ran 2^32 granules without a reset would see @since_reset wrap to a small value,
 * min() would pick it, and the scan would be too shallow (a false negative).
 */
static inline u32 ndma_bf_outstanding(const struct ndma_bloom_filter *bf)
{
	u32 removed = READ_ONCE(bf->granules_removed);
	u32 since_remove = bf->granules_inserted - removed;
	u32 since_reset  = bf->granules_inserted - bf->granules_reset_mark;

	return min(since_remove, since_reset);
}

/**
 * ndma_bf_scan_depth() - how many sub-filters a check has to examine
 * @bound: granules that could still be live
 *
 * The current sub-filter already holds (insertion_cnt % insertions_per_filter)
 * insertions; anything older than that lives in previous sub-filters. Walk back
 * only far enough to cover @bound insertions.
 */
static inline u32 ndma_bf_scan_depth(const struct ndma_bloom_filter *bf, u32 bound)
{
	u32 cur_fill, depth;

	if (!bound)
		return 0;

	cur_fill = bf->insertion_cnt & bf->ipf_mask;
	if (bound <= cur_fill)
		return 1;

	depth = 1 + ((bound - cur_fill + bf->ipf_mask) >> bf->ipf_shift);
	return depth > bf->num_filters ? bf->num_filters : depth;
}

/**
 * ndma_bf_insert() - record a write to [addr, addr+len)
 *
 * Inserts every granule the range touches into the sub-filter currently
 * accepting inserts, rolling (and zeroing) into the next sub-filter as
 * @insertion_cnt crosses @insertions_per_filter.
 *
 * Return: number of granules inserted, so the caller can hand it straight back
 *         to ndma_bf_remove_granules() at retire time instead of re-deriving
 *         the span (and without the filter needing to remember anything about
 *         the caller's contexts).
 */
u32 ndma_bf_insert(struct ndma_bloom_filter *bf, u64 addr, u64 len)
{
	u32 idx[NDMA_BF_MAX_K];
	u64 first = 0;
	u32 n, i, j, cap;

	n = ndma_bf_span(bf, addr, len, &first);
	if (!n)
		return 0;

	for (i = 0; i < n; i++) {
		u32 f = (bf->insertion_cnt >> bf->ipf_shift) & bf->nf_mask;
		unsigned long *w;

		if (f != bf->cur_idx) {
			/*
			 * Rolling into a sub-filter that still holds data from
			 * num_filters generations ago. Zeroing is the cleanup
			 * mechanism; anything in there that is somehow still in
			 * flight is about to be forgotten, which is what the
			 * sizing invariant exists to prevent.
			 */
			ndma_bf_zero_filter(bf, f);
			bf->cur_idx = f;
		}

		w = ndma_bf_filter_words(bf, f);
		ndma_bf_hash_idx(bf, first + i, idx);
		for (j = 0; j < bf->k; j++)
			ndma_bf_set(w, idx[j]);

		bf->insertion_cnt++;
	}

	bf->granules_inserted += n;
	/*
	 * Keep the reset mark within capacity of granules_inserted so since_reset
	 * can never wrap. Nothing older than capacity is scannable anyway
	 * (ndma_bf_scan_depth() caps at num_filters).
	 */
	cap = bf->num_filters * bf->insertions_per_filter;
	if (bf->granules_inserted - bf->granules_reset_mark > cap)
		bf->granules_reset_mark = bf->granules_inserted - cap;

	if (n > bf->max_observed_gpo)
		bf->max_observed_gpo = n;

	bf->stats.inserts++;
	bf->stats.granules_in += n;
	if (ndma_bf_outstanding(bf) >= cap)
		bf->stats.capacity_exceeded++;

	return n;
}

/**
 * ndma_bf_check() - does [addr, addr+len) possibly overlap an in-flight write?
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
			  s32 max_ops)
{
	u32 idx[NDMA_BF_MAX_K];
	u64 first = 0;
	u32 n, bound, depth, i, j, g;

	bf->stats.checks++;

	n = ndma_bf_span(bf, addr, len, &first);
	if (!n)
		return false;

	if (max_ops < 0)
		bound = ndma_bf_outstanding(bf);
	else
		bound = (u32)max_ops * bf->max_observed_gpo;

	depth = ndma_bf_scan_depth(bf, bound);
	if (!depth)
		return false;

	/* newest sub-filter first: most likely to hit, and hits exit early */
	for (i = 0; i < depth; i++) {
		u32 f = (bf->cur_idx - i) & bf->nf_mask;
		const unsigned long *w = ndma_bf_filter_words(bf, f);

		bf->stats.filters_scanned++;

		for (g = 0; g < n; g++) {
			ndma_bf_hash_idx(bf, first + g, idx);
			for (j = 0; j < bf->k; j++)
				if (!ndma_bf_test(w, idx[j]))
					break;
			if (j == bf->k) {
				bf->stats.positives++;
				return true;
			}
		}
	}

	return false;
}

/**
 * ndma_bf_remove_granules() - retire granules by count
 *
 * Called when a completion context retires, with the count ndma_bf_insert()
 * returned. Only bumps a counter - the bits stay set until their sub-filter is
 * recycled, which is why this is safe to call in any order and why the filter
 * needs no per-entry state.
 */
static inline void ndma_bf_remove_granules(struct ndma_bloom_filter *bf, u32 n)
{
	WRITE_ONCE(bf->granules_removed, bf->granules_removed + n);
}

/**
 * ndma_bf_remove() - retire the granules covered by [addr, addr+len)
 *
 * Convenience form for callers that would rather re-derive the span than carry
 * the count from insert time.
 *
 * Return: number of granules retired.
 */
u32 ndma_bf_remove(struct ndma_bloom_filter *bf, u64 addr, u64 len)
{
	u64 first = 0;
	u32 n = ndma_bf_span(bf, addr, len, &first);

	ndma_bf_remove_granules(bf, n);
	return n;
}

/**
 * ndma_bf_reset() - drop all filter state (post-barrier optimization)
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
void ndma_bf_reset(struct ndma_bloom_filter *bf)
{
	memset(bf->bits, 0, (size_t)bf->num_filters * bf->words_per_filter *
			    sizeof(unsigned long));
	bf->insertion_cnt       = 0;
	bf->cur_idx             = 0;
	bf->max_observed_gpo    = 0;
	bf->granules_reset_mark = bf->granules_inserted;
	bf->stats.resets++;
}

