// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

/* Memory pool for allocating device memory and host memory.
 *
 *  1. mem_chunk/mc         - Is a chunk of memory in device/host DRAM.
 *  2. mempool/mp           - Is a pool of memory backed either device DRAM or host DRAM.
 *                            For device memory it uses gen_pool allocator to allocate memory.
 *                            For host memory it directly uses kmalloc().
 *  3. neuron_mempool_set/mpset    - Is collection for mp for given neuron device.
 */

#ifndef NEURON_MEMPOOL_H
#define NEURON_MEMPOOL_H

#include <linux/types.h>
#include <linux/bug.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>

#include "share/neuron_driver_shared.h"
#include "neuron_ioctl.h"
#include "neuron_mc_handle.h"

struct neuron_device;

extern int mempool_min_alloc_size;

enum mem_location {
	MEM_LOC_INVALID = 0, // Invalid type
	MEM_LOC_HOST = 1, // Memory chunk is from Host DRAM
	MEM_LOC_DEVICE = 2, // Memory chunk is from Device DRAM
	MEM_LOC_COUNT = MEM_LOC_DEVICE
};

/** Memory pool to manage Device memory.
 *
 * Device is memory is split in to chunks and allocated.
 * Uses genpool allocator in the backend.
 */
struct neuron_mempool {
	char name[32]; // friendly name
	bool initialized; // True if initialized.

	struct neuron_mempool_set *mpset; // parent mpset

	enum mem_location mem_location; // location of the memory
	u32 hbm_index; // HBM index valid only if location is device

	struct gen_pool *gen_pool; // main gen pool
	struct gen_pool *gen_pool_small; // small gen pool for small allocations to avoid fragmentation, may be NULL
	u64 main_pool_end_addr; // also the start addr of small genpool when enabled
	size_t small_pool_size;

	size_t region_size; // size of the initial region
	size_t allocated_size; // total allocated memory size in bytes

	u32 page_size; // size of the host page backing this pool
	u32 page_requested_count; // number pages requested during pool creation
	u32 page_count; // number pages allocated successfully
	void **page_va_array; // array of allocated page's kva
	dma_addr_t *page_pa_array; // array of allocated page's pa

	// Neuron reserved host region: when neuron_rsvd_host_region_slice_va is set, this
	// host pool is backed by this device's memremap()'d slice of the reserved host
	// region rather than many dma_alloc_coherent() backed pages.
	void *neuron_rsvd_host_region_slice_va; // kva of this device's reserved host region slice
	phys_addr_t neuron_rsvd_host_region_slice_pa; // physical base of this device's reserved host region slice

	u64 scratchpad_size; // only used for allocations of type NEURON_MEMALLOC_TYPE_CONTIGUOUS_SCRATCHPAD_DEVICE
};

#define MAX_NUM_HBMS 4 // max supported number of HBMs per device, VX_NUM_HBMS macros define it per specific chip

// First 16MB of every HBM is used internally by the firmware, don't use it in the allocation pool
#define MEMPOOL_CARVEOUT_SIZE 0x1000000 // 16MB

// start page size for host MP
#define MP_HOST_PAGE_SIZE_MIN (256UL * 1024)
// Number for MPs for host allocation
#define MP_HOST_RESERVE_MEMORY_POOL_COUNT 4

struct neuron_mempool_set {
	struct mutex lock;

	struct neuron_device *nd; // backponter to neuron_device

	u32 num_hbms; // number of HBMs in the device pool
	struct neuron_mempool mp_device[MAX_NUM_HBMS]; // device memory pools

	struct neuron_mempool mp_hrm[MP_HOST_RESERVE_MEMORY_POOL_COUNT]; // host reserve memory pools

	// Single host pool backed by this device's slice of the reserved host region.
	// Used instead of mp_hrm[] when the reserved host region is present;
	// see mpset_has_neuron_rsvd_host_region().
	struct neuron_mempool mp_neuron_rsvd_host_region;

	// linked list head to store mem_chunk of different lifespan
	struct list_head mc_lifespan_local_head;
	struct list_head mc_lifespan_cur_process_head[NEURON_MAX_PROCESS_PER_DEVICE];
	struct list_head mc_lifespan_all_process_head;
	struct list_head mc_lifespan_device_head;

	// for stats and debugging
	u64 host_mem_size; // host memory used
	u64 device_mem_size; // device memory used

	void *pdev; // pci_dev->dev pointer
	struct rb_root root; //rbtree that has all mem chunks allocated
	rwlock_t rblock; //protect the rbtree access

	struct rb_root mmap_root[NEURON_MAX_PROCESS_PER_DEVICE]; //rbtree that tracks all mmap'd device mem va
	rwlock_t rbmmaplock; //protect the dmm root tree access
};

enum mc_lifespan {
	MC_LIFESPAN_LOCAL = 1,  	// MC is freed when current IOCTL/syscall ends
	MC_LIFESPAN_CUR_PROCESS,	// MC is freed when the current process exits
	MC_LIFESPAN_ALL_PROCESS,	// MC is freed when all the processes associated with ND exits
	MC_LIFESPAN_DEVICE,		// MC is freed when the device is detached
};

#define MEMCHUNK_MAGIC 0xE1C2D3F4

struct model_start_tracker {
	bool has_pe_iram_inst; // whether this memchunk is used for copying PE instructions. used to detect/record model start
	u32 nc_id; // the NC on which the model is started
};

/*
 * Driver internal flag OR'd into mem_alloc_category_t to mark a user allocation (memory the
 * user allocated and may free by handle). Allocations without it are owned by the driver.
 * Bit 30 keeps the value positive and well clear of the enum values. Not part of the user
 * ABI - strip it before using the value as an enum/index or returning it to userspace.
 */
#define NEURON_MEMALLOC_FLAG_USER	(1u << 30)

#define NEURON_MEMALLOC_TYPE(t)		((mem_alloc_category_t)((u32)(t) & ~NEURON_MEMALLOC_FLAG_USER))
#define NEURON_MEMALLOC_IS_USER(t)	(((u32)(t) & NEURON_MEMALLOC_FLAG_USER) != 0)

struct mem_chunk {
	u32 magic; // magic pattern to validate the structure is actually mem_chunk.

	struct rb_node node; // valid when this chunk is added to the rbtree
	phys_addr_t pa; // physical address of the chunk
	void *va; // virtual address of the chunk

	u64 size; // chunk size

	struct neuron_mempool *mp; // backpointer to mp
	struct neuron_mempool_set *mpset; // back pointer to mpset
	struct gen_pool *gen_pool; // pointer to genpool

	u32 hbm_index; // HBM index within the device
	u32 nc_id; //neuron core index
	neuron_mc_handle_t mc_handle; // memchunk handle
	mem_alloc_category_t alloc_type; // memory allocation category

	enum mem_location mem_location; // location of memory - Host or Device

	pid_t pid; // process which allocated the memory

	u32 ref_count; // packed reference counts, see MC_REF_* below. MC is freed only when 0

	enum mc_lifespan lifespan; // how long this mc should live.
	struct list_head lifespan_list; // link for the lifespan list

	void *caller_pc; // the function allocated this MC.

	struct model_start_tracker model_start_tracker;
};

/*
 * mem_chunk ref_count layout - three independent counts packed into one u32.
 * The MC (and its backing memory) is released only when the whole ref_count is 0.
 *
 *   bits  0:7   ALLOC    - alloc/free references (clamped, a double free is a no-op)
 *   bits  8:15  MMAP     - user mmap references (clamped)
 *   bits 16:31  INTERNAL - driver internal get/put, keeps the MC alive while in use (DMA etc.)
 *
 * Counts saturate at 0 and their field max so one count can never borrow from or carry
 * into its neighbor. The helpers are not atomic, caller must hold mc->mpset->lock.
 */
enum mc_ref_type {
	MC_REF_TYPE_ALLOC = 0,	// alloc/free
	MC_REF_TYPE_MMAP,	// mmap/munmap
	MC_REF_TYPE_INTERNAL,	// driver internal get/put
	MC_REF_TYPE_MAX,
};

#define MC_REF_ALLOC_SHIFT	0
#define MC_REF_ALLOC_MAX	0xFFu
#define MC_REF_MMAP_SHIFT	8
#define MC_REF_MMAP_MAX		0xFFu
#define MC_REF_INTERNAL_SHIFT	16
#define MC_REF_INTERNAL_MAX	0xFFFFu

// initial ref_count value for a freshly allocated MC
#define MC_REF_INIT		(1u << MC_REF_ALLOC_SHIFT)

static inline unsigned int mc_ref_shift(enum mc_ref_type type)
{
	switch (type) {
	case MC_REF_TYPE_ALLOC:		return MC_REF_ALLOC_SHIFT;
	case MC_REF_TYPE_MMAP:		return MC_REF_MMAP_SHIFT;
	case MC_REF_TYPE_INTERNAL:	return MC_REF_INTERNAL_SHIFT;
	default:			BUG();
	}
}

static inline u32 mc_ref_max(enum mc_ref_type type)
{
	switch (type) {
	case MC_REF_TYPE_ALLOC:		return MC_REF_ALLOC_MAX;
	case MC_REF_TYPE_MMAP:		return MC_REF_MMAP_MAX;
	case MC_REF_TYPE_INTERNAL:	return MC_REF_INTERNAL_MAX;
	default:			BUG();
	}
}

// current value of one count
static inline u32 mc_ref_count(const struct mem_chunk *mc, enum mc_ref_type type)
{
	return (mc->ref_count >> mc_ref_shift(type)) & mc_ref_max(type);
}

/**
 * mc_ref_inc() / mc_ref_dec() - saturating inc/dec of one count.
 *
 * An imbalance on MC_REF_TYPE_INTERNAL is a driver bug, so it warns (still clamped).
 *
 * Return: true if the count changed, false if it was clamped (already at max / 0).
 */
static inline bool mc_ref_inc(struct mem_chunk *mc, enum mc_ref_type type)
{
	if (mc_ref_count(mc, type) == mc_ref_max(type)) {
		WARN_ON_ONCE(type == MC_REF_TYPE_INTERNAL);
		return false;
	}
	mc->ref_count += 1u << mc_ref_shift(type);
	return true;
}

static inline bool mc_ref_dec(struct mem_chunk *mc, enum mc_ref_type type)
{
	if (mc_ref_count(mc, type) == 0) {
		WARN_ON_ONCE(type == MC_REF_TYPE_INTERNAL);
		return false;
	}
	mc->ref_count -= 1u << mc_ref_shift(type);
	return true;
}

// true when no references of any kind remain and the MC can be released
static inline bool mc_ref_is_zero(const struct mem_chunk *mc) { return mc->ref_count == 0; }

/**
 * mpset_constructor() - Construct mpset for given device.
 *
 * @mpset: Pointer to mpset which need to be initialized
 * @pdev: Pointer to device structure.
 * @nd: Neuron device to initialize
 *
 * Return: 0 if initialization succeeds, a negative error code otherwise.
 */
int mpset_constructor(struct neuron_mempool_set *mpset, void *pdev, struct neuron_device *nd);

/**
 * mpset_module_init() - Look up the reserved host region; called once at module init.
 *
 * The Neuron reserved host region is a boot-time "reserve_mem=<size>:<align>:neuron"
 * reservation (kernel >= 6.11).
 *
 * Return: 0 on success (including when there is no reservation), -EINVAL if the
 * reservation is malformed.
 */
int mpset_module_init(void);

/**
 * mpset_has_neuron_rsvd_host_region() - Report whether the reserved host region is present.
 *
 * The Neuron reserved host region is a boot-time "reserve_mem=<size>:<align>:neuron"
 * reservation (kernel >= 6.11). When present, all host (MEM_LOC_HOST) memory is
 * allocated from it, split evenly across devices. It is a prerequisite for
 * Secure Mode.
 *
 * Return: true if the reserved host region is present, false otherwise.
 */
bool mpset_has_neuron_rsvd_host_region(void);

/**
 * mpset_get_neuron_rsvd_host_region() - Get the whole reserved host region.
 *
 * The region is shared by all devices; each device's host pool is backed by
 * its own slice of it.
 *
 * @base: set to the physical base of the region
 * @size: set to the size in bytes of the region
 *
 * Return: true if the reserved host region is present, false otherwise.
 */
bool mpset_get_neuron_rsvd_host_region(phys_addr_t *base, u64 *size);

/**
 * mpset_destructor() - Free all mp in the set.
 *
 * @mpset: Pointer to mpset which need to be destroyed.
 */
void mpset_destructor(struct neuron_mempool_set *mpset);

/** mpset_search_mc() - Find memory chunk which maps given physical address
 *
 * @mpset: Pointer to mpset
 * @pa: physical address to search
 *
 * Return: mem chunk that has pa on success, NULL on failure
 */
struct mem_chunk *mpset_search_mc(struct neuron_mempool_set *mp, phys_addr_t pa);

/** mpset_search_mc_get() - Find memory chunk which maps given physical address and take a reference on it.
 *
 * Search and increment are done under mpset->lock, so the mc can't be freed
 * between finding it and taking the reference. Must be balanced with mc_put().
 *
 * @mpset: Pointer to mpset
 * @pa: physical address to search
 * @ref_type: Reference type to take
 *
 * Return: mem chunk that has pa on success, NULL if not found or the count is saturated.
 */
struct mem_chunk *mpset_search_mc_get(struct neuron_mempool_set *mpset, phys_addr_t pa, enum mc_ref_type ref_type);

/**
 * mc_alloc_align() - Allocate a memory chunk of size from given mpset, with alignment
 *
 * @nd: neuron_device to which the mc should be associated
 * @lifespan: When the MC needs to be automatically freed(if not freed already).
 * @size: Allocation size
 * @align: alignment requirement
 * @location: Backing DRAM location(host/device)
 * @hbm_index: Backing HBM
 * @mem_type: category of memory allocation (used for sysfs memory counters)
 * @result: Buffer to store the allocated memory chunk pointer
 *
 * Return: 0 if allocation succeeds, a negative error code otherwise.
 */
int mc_alloc_align(struct neuron_device *nd, enum mc_lifespan lifespan, u64 size, u64 align,
		   enum mem_location location, u32 hbm_index, u32 nc_id, mem_alloc_category_t mem_type,
		   struct mem_chunk **result);

/**
 * mc_free() - Request to free memory chunk and associated backing memory.
 *  This drops the caller's ALLOC reference.  If no references of any type
 *  remain, the backing memory for the MC along with the MC structure are
 *  released. *mcp is always set to NULL to remove the callers reference
 *  to the MC struct.
 *
 * @mcp: Pointer-pointer to memory chunk to be freed
 *
 */
void mc_free(struct mem_chunk **mcp);

/**
 * mc_free_by_handle() - Free memory chunk and associated backing memory.
 *
 * Handle lookup and free are done under a single hold of nd->mpset.lock so a
 * concurrent free of the same handle can't use a released mc. Only the allocating
 * process may free.
 *
 * @nd: Neuron device
 * @mc_handle: memchunk handle
 *
 * Return: 0 on success, -ENOENT if the handle is invalid, -EPERM if the caller doesn't own the mc.
 */
int mc_free_by_handle(struct neuron_device *nd, neuron_mc_handle_t mc_handle);

/**
 * mpset_free_expired_mc() - Frees all MCs with given lifespan.
 *
 * @mpset: Pointer to mpset
 * @lifespan: Lifespan list to use
 */
void mpset_free_expired_mc(struct neuron_mempool_set *mpset, enum mc_lifespan lifespan);

/**
 * mc_get() - Look up the mc for a handle and take a reference on it.
 *
 * Lookup and increment are done under nd->mpset.lock, so the mc can't be freed
 * between finding it and taking the reference. Must be balanced with mc_put().
 *
 * @nd: Neuron device
 * @mc_handle: memchunk handle
 * @ref_type: Reference type to take
 *
 * Return: mc on success, NULL if the handle is invalid or the count is saturated.
 */
struct mem_chunk *mc_get(struct neuron_device *nd, neuron_mc_handle_t mc_handle, enum mc_ref_type ref_type);

/**
 * mc_put() - Drop an internal reference taken by mc_get().
 *
 * Frees the mc if this was the last reference of any type.  *mcp is always set to NULL
 * to remove the caller's reference.
 *
 * @mcp: Pointer-pointer to memory chunk
 */
void mc_put(struct mem_chunk **mcp, enum mc_ref_type ref_type);

int mc_dump_all_chunks(struct neuron_device *nd, u32 hbm_index, u32 num_entries_in, struct neuron_ioctl_mem_chunk_info *data, u32 *num_entries_out);

static inline bool mc_access_is_within_bounds(const struct mem_chunk *mc, u64 access_offset, u64 access_size)
{
	u64 allowed_range = 0;
	if (NEURON_MEMALLOC_TYPE(mc->alloc_type) == NEURON_MEMALLOC_TYPE_CONTIGUOUS_SCRATCHPAD_DEVICE) {
		allowed_range = mc->mp->main_pool_end_addr - mc->pa;
	} else {
		allowed_range = mc->size;
	}

	// Do NOT refactor to access_offset + access_size <= allowed_range, as the addition
	// can overflow and wraparound to be less than allowed_range
	return (access_size <= allowed_range && access_offset <= allowed_range - access_size);
}

#endif

