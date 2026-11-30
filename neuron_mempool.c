// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

#define pr_fmt(fmt) "%s:%s: " fmt, KBUILD_MODNAME, __func__

#include <asm/io.h>
#include <linux/io.h>
#include <linux/errno.h>
#include <linux/genalloc.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/dma-mapping.h>
#include <linux/dma-map-ops.h>
#include <linux/fault-inject.h>
#include <linux/mm.h>
#include <linux/version.h>

#include "neuron_mempool.h"
#include "neuron_device.h"
#include "neuron_reg_access.h"
#include "neuron_dhal.h"
#include "neuron_arch.h"
#include "neuron_trace.h"

// Temp def on 64 bit max signed int for overflow check
#define       INT64_MAX  (9223372036854775807LL)

/*
 *  genalloc.h mempool we use doesn't support VA=0; since we set it up such that va==pa for device memory
 *  allocations, it doesn't work for PA=0. Therefore, we amend address in all interactions with device
 *  memory pools to set the upper most bit as a workaround.
 */
#define GENPOOL_DEVMEM_BASE (0x1ull << 63)

// Update this map when changing order in mem_alloc_category_t
static u32 mem_alloc_type_to_sysfs_counter[] = {
	NON_NDS_ND_COUNTER_MEM_USAGE_UNCATEGORIZED_HOST,    // NEURON_MEMALLOC_TYPE_UNKNOWN_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_CODE_HOST,    // NEURON_MEMALLOC_TYPE_CODE_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_TENSORS_HOST,    // NEURON_MEMALLOC_TYPE_TENSORS_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_CONSTANTS_HOST,    // NEURON_MEMALLOC_TYPE_CONSTANTS_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_MISC_HOST,    // NEURON_MEMALLOC_TYPE_MISC_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_NCDEV_HOST,    // NEURON_MEMALLOC_TYPE_NCDEV_HOST
	NON_NDS_ND_COUNTER_MEM_USAGE_NOTIFICATION_HOST,	// NEURON_MEMALLOC_TYPE_NOTIFICATION_HOST

	NON_NDS_NC_COUNTER_MEM_USAGE_UNCATEGORIZED_DEVICE, // NEURON_MEMALLOC_TYPE_UNKNOWN_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_CODE_DEVICE,    // NEURON_MEMALLOC_TYPE_CODE_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_TENSORS_DEVICE,    // NEURON_MEMALLOC_TYPE_TENSORS_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_CONSTANTS_DEVICE,    // NEURON_MEMALLOC_TYPE_CONSTANTS_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_SCRATCHPAD_DEVICE,    // NEURON_MEMALLOC_TYPE_SCRATCHPAD_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_MISC_DEVICE,    // NEURON_MEMALLOC_TYPE_MISC_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_NCDEV_DEVICE,    // NEURON_MEMALLOC_TYPE_NCDEV_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_COLLECTIVES_DEVICE,    // NEURON_MEMALLOC_TYPE_COLLECTIVES_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_SCRATCHPAD_NONSHARED_DEVICE,    // NEURON_MEMALLOC_TYPE_SCRATCHPAD_NONSHARED_DEVICE
	NON_NDS_NC_COUNTER_MEM_USAGE_NOTIFICATION_DEVICE,    // NEURON_MEMALLOC_TYPE_NOTIFICATION_DEVICE

	NON_NDS_ND_COUNTER_MEM_USAGE_DMA_RINGS_HOST,  // NEURON_MEMALLOC_TYPE_DMA_RINGS_HOST
	NON_NDS_NC_COUNTER_MEM_USAGE_DMA_RINGS_DEVICE, // NEURON_MEMALLOC_TYPE_DMA_RINGS_DEVICE

	NON_NDS_NC_COUNTER_MEM_USAGE_SCRATCHPAD_DEVICE // NEURON_MEMALLOC_TYPE_CONTIGUOUS_SCRATCHPAD_DEVICE
};

int mempool_min_alloc_size = PAGE_SIZE; // always allocate on mmap() boundary
int mempool_host_memory_size = 32 * 1024 * 1024;

ulong mempool_small_pool_size = 1ull << 30; // 1 GB
ulong mempool_small_alloc_max = 512 * 1024; // device allocations less than this size should be allocated in gen_pool_small, or gen_pool only if gen_pool_small has no memory

module_param(mempool_min_alloc_size, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(mempool_min_alloc_size, "Minimum size for memory allocation");

module_param(mempool_host_memory_size, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(mempool_host_memory_size, "Host memory to reserve(in bytes)");

module_param(mempool_small_pool_size, ulong, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(mempool_small_pool_size, "Size of genpool for small allocations (in bytes)");

module_param(mempool_small_alloc_max, ulong, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(mempool_small_alloc_max, "Threshold (in bytes) for deciding if an allocation is small");

//forward declaration
static bool mc_free_(struct mem_chunk **mcp, enum mc_ref_type ref_type, bool locked);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
// Name of the boot-time reservation this driver looks for, made via the kernel
// command line "reserve_mem=<size>:<align>:neuron". When present, all host
// memchunks are allocated from this reservation, split equally per device.
// Secure Mode (if enabled later on via ioctl) requires this reservation to be present.
#define NEURON_RESERVE_MEM_NAME "neuron"
#endif

// Neuron reserved host region: the reserve_mem= reservation shared by all devices, looked
// up once at module init by mpset_module_init(). size is 0 when there is no reservation.
static phys_addr_t neuron_rsvd_host_region_base = 0;
static u64 neuron_rsvd_host_region_size = 0;

int mpset_module_init(void)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 11, 0)
	phys_addr_t start = 0, size = 0;

	if (reserve_mem_find_by_name(NEURON_RESERVE_MEM_NAME, &start, &size) != 1)
		return 0;

	if (start & ~PAGE_MASK) {
		pr_err("reserve_mem=" NEURON_RESERVE_MEM_NAME " base=0x%llx must be page aligned (0x%lx)\n",
		       (u64)start, PAGE_SIZE);
		return -EINVAL;
	}
	if (start + size < start) {
		pr_err("reserve_mem=" NEURON_RESERVE_MEM_NAME " pa=0x%llx size=0x%llx overflows the address space\n",
		       (u64)start, (u64)size);
		return -EINVAL;
	}

	pr_info("using reserve_mem=" NEURON_RESERVE_MEM_NAME " for host memory allocations: pa=0x%llx size=0x%llx\n",
		(u64)start, (u64)size);
	neuron_rsvd_host_region_base = start;
	neuron_rsvd_host_region_size = (u64)size;
#endif
	return 0;
}

bool mpset_has_neuron_rsvd_host_region(void)
{
	return neuron_rsvd_host_region_size != 0;
}

bool mpset_get_neuron_rsvd_host_region(phys_addr_t *base, u64 *size)
{
	if (!mpset_has_neuron_rsvd_host_region())
		return false;
	*base = neuron_rsvd_host_region_base;
	*size = neuron_rsvd_host_region_size;
	return true;
}

/**
 * mpset_get_neuron_rsvd_host_region_slice() - Get a device's slice of the reserved host region.
 *
 * The reserved host region is split evenly across the platform's devices.
 * Only valid when mpset_has_neuron_rsvd_host_region() is true.
 *
 * @device_index: index of the device requesting its slice
 * @base: set to the physical base of the device's slice
 * @size: set to the size in bytes of the device's slice
 *
 * Return: 0 on success, negative errno otherwise.
 */
static int mpset_get_neuron_rsvd_host_region_slice(int device_index, phys_addr_t *base, u64 *size)
{
	u32 dev_count = ndhal->ndhal_arch.platform->device_count;
	u64 per_dev_sz;

	if (dev_count == 0) {
		pr_err("device_count in platform table is 0\n");
		return -EINVAL;
	}
	if (device_index >= dev_count) {
		pr_err("device_index %d exceeds device_count %u from platform table\n",
		       device_index, dev_count);
		return -EINVAL;
	}
	per_dev_sz = round_down(neuron_rsvd_host_region_size / dev_count, PAGE_SIZE);
	if (per_dev_sz == 0) {
		pr_err("reserved host region size=0x%llx too small to split across %u devices\n",
		       neuron_rsvd_host_region_size, dev_count);
		return -EINVAL;
	}
	*base = neuron_rsvd_host_region_base + (phys_addr_t)device_index * (phys_addr_t)per_dev_sz;
	*size = per_dev_sz;
	return 0;
}

#ifdef CONFIG_FAULT_INJECTION
DECLARE_FAULT_ATTR(neuron_fail_mc_alloc);
#endif

/**
 * mc_insert_node() - Insert a mem chunk to the tree
 *
 * @root: binary tree root
 * @mc: memory chunk that needs to be inserted
 */
static void mc_insert_node(struct rb_root *root, struct mem_chunk *mc)
{
	struct rb_node **link = &root->rb_node, *parent = NULL;
	phys_addr_t pa = mc->pa;

	/* Go to the bottom of the tree */
	while (*link) {
		parent = *link;
		struct mem_chunk *mc = rb_entry(parent, struct mem_chunk, node);

		if (mc->pa > pa) {
			link = &(*link)->rb_left;
		} else {
			link = &(*link)->rb_right;
		}
	}

	/* Put the new node there */
	rb_link_node(&mc->node, parent, link);
	rb_insert_color(&mc->node, root);
}

/**
 * mc_remove_node() - Remove a mem chunk from the tree
 *
 * @root: binary tree root
 * @mc: memory chunk that needs to be removed
 */
static void mc_remove_node(struct rb_root *root, struct mem_chunk *mc)
{
	rb_erase(&mc->node, root);
}

/**
 * mp_init_device_mem() Initialize the mempool structure to manage device memory.
 *
 * @mp: pointer to mempool that needs to be initialized
 * @mpset: ponter to mpset to which the given mp blongs.
 * @start_addr: starting address of the pool
 * @pool_size: size of the pool.
 * @mem_location: location of the backing memory.
 * @hbm_index: device hbm index backing this pool.
 *
 * Return: 0 if pool is created, a negative error code otherwise.
 */

static int mp_init_device_mem(struct neuron_mempool *mp, struct neuron_mempool_set *mpset,
			      u64 start_addr, size_t pool_size,	u32 hbm_index)
{
	int ret;
	ulong small_pool_size = mempool_small_pool_size;
	size_t main_pool_size;
	u64 small_pool_start_addr;
	if (mempool_small_pool_size >= pool_size) {
		small_pool_size = 0;
		pr_warn_once("small genpool size %lu is invalid, skipping small genpool\n", mempool_small_pool_size);
	}
	if (mempool_small_pool_size > 0 && (mempool_small_pool_size % mempool_min_alloc_size)) {
		small_pool_size = 0;
		pr_warn_once("small genpool size %lu is not a multiple of mempool_min_alloc_size %u, skipping small genpool\n", mempool_small_pool_size, mempool_min_alloc_size);
	}
	if (!ndhal->ndhal_mpset.small_pool_supported) {
		small_pool_size = 0;
	}
	main_pool_size = pool_size - small_pool_size;
	small_pool_start_addr = start_addr + main_pool_size;

	// refuse to load with invalid memory alloc configuration
	BUG_ON(mempool_min_alloc_size < PAGE_SIZE);
	BUG_ON((mempool_min_alloc_size % PAGE_SIZE) != 0);

	memset(mp, 0, sizeof(*mp));

	mp->mpset = mpset;
	mp->mem_location = MEM_LOC_DEVICE;
	mp->hbm_index = hbm_index;
	mp->main_pool_end_addr = start_addr + main_pool_size;
	mp->small_pool_size = small_pool_size;

	mp->gen_pool = gen_pool_create(ilog2(ndhal->ndhal_mpset.mp_min_alloc_size), -1);
	if (mp->gen_pool == NULL)
		return -ENOMEM;

	ret = gen_pool_add_virt(mp->gen_pool, start_addr | GENPOOL_DEVMEM_BASE, start_addr, main_pool_size, -1);
	if (ret) {
		gen_pool_destroy(mp->gen_pool);
		return ret;
	}

	if (small_pool_size > 0) {
		mp->gen_pool_small = gen_pool_create(ilog2(ndhal->ndhal_mpset.mp_min_alloc_size), -1);
		if (mp->gen_pool_small == NULL) {
			gen_pool_destroy(mp->gen_pool);
			return -ENOMEM;
		}

		ret = gen_pool_add_virt(mp->gen_pool_small, small_pool_start_addr | GENPOOL_DEVMEM_BASE, small_pool_start_addr, small_pool_size, -1);
		if (ret) {
			gen_pool_destroy(mp->gen_pool);
			gen_pool_destroy(mp->gen_pool_small);
			return ret;
		}
	} else {
		mp->gen_pool_small = NULL;
	}

	snprintf(mp->name, sizeof(mp->name), "device mempool [%d]", hbm_index);
	mp->region_size = pool_size;
	mp->initialized = 1;

	return 0;
}

/**
 * Frees all backing pages allocated for reserved host_mem pool.
 * Does opposite work of mp_init_hrm_pool
 */
static void mp_destroy_hrm_pool(struct neuron_mempool *mp)
{
	int i = 0;
	// Reserved host region pool: unmap the slice; the genpool is freed by mp_destroy_gen_pool().
	if (mp->neuron_rsvd_host_region_slice_va) {
		memunmap(mp->neuron_rsvd_host_region_slice_va);
		mp->neuron_rsvd_host_region_slice_va = NULL;
		return;
	}
	if (mp->page_va_array == NULL)
		return;
	if (mp->page_pa_array == NULL)
		return;
	for(i = 0; i < mp->page_count; i++) {
		if (mp->page_va_array[i] == NULL)
			break;
		dma_free_coherent(mp->mpset->pdev, mp->page_size, mp->page_va_array[i],
				  mp->page_pa_array[i]);
		mp->page_va_array[i] = NULL;
		mp->page_pa_array[i] = 0;
	}
	kfree(mp->page_pa_array);
	kfree(mp->page_va_array);
	mp->page_pa_array = NULL;
	mp->page_va_array = NULL;
}

/**
 * mp_init_hrm_pool() Initialize the mempool structure to manage host memory.
 * Create a genpool with backing memory from host.
 * Any page allocation failure is ignored.
 *
 * @mp: pointer to mempool that needs to be initialized
 * @mpset: pointer to parent neuron_mempool_set
 * @page_size: backing host memory's page size
 * @page_count: Max number of pages to allocate
 *
 * Return: 0 if pool is created, a negative error code otherwise.
 */
static int mp_init_hrm_pool(struct neuron_mempool *mp, struct neuron_mempool_set *mpset,
			    u32 page_size, u32 page_count)
{
	int ret;
	int i;

	memset(mp, 0, sizeof(*mp));

	mp->mpset = mpset;
	mp->mem_location = MEM_LOC_HOST;
	mp->gen_pool = gen_pool_create(ilog2(mempool_min_alloc_size), -1);
	mp->gen_pool_small = NULL; // one unified mempool for host
	if (mp->gen_pool == NULL)
		return -ENOMEM;
	mp->page_va_array = kzalloc(sizeof(void *) * page_count, GFP_KERNEL);
	if (mp->page_va_array == NULL)
		goto fail;
	mp->page_pa_array = kzalloc(sizeof(dma_addr_t) * page_count, GFP_KERNEL);
	if (mp->page_pa_array == NULL)
		goto fail;
	mp->page_size = page_size;
	for(i = 0; i < page_count; i++) {
		mp->page_va_array[i] = dma_alloc_coherent(mp->mpset->pdev, page_size,
							  &mp->page_pa_array[i],
							  GFP_KERNEL | GFP_DMA32);
		if (mp->page_va_array[i] == NULL)
			break;
		ret = gen_pool_add_virt(mp->gen_pool, (unsigned long)mp->page_va_array[i],
					mp->page_pa_array[i], mp->page_size, -1);
		if (ret) {
			dma_free_coherent(mpset->pdev, mp->page_size,
					  mp->page_va_array[i],
					  mp->page_pa_array[i]);
			break;
		}
	}
	mp->page_requested_count = page_count;
	mp->page_count = i;

	snprintf(mp->name, sizeof(mp->name), "host mempool [%d]", page_size);
	mp->region_size = mp->page_size * mp->page_count;
	mp->initialized = 1;

	return 0;
fail:
	if (mp->page_pa_array)
		kfree(mp->page_pa_array);
	if (mp->page_va_array)
		kfree(mp->page_va_array);
	if (mp->gen_pool)
		gen_pool_destroy(mp->gen_pool);
	mp->page_pa_array = NULL;
	mp->page_va_array = NULL;
	mp->gen_pool = NULL;

	return -ENOMEM;
}

/**
 * mp_init_pool_from_neuron_rsvd_host_region_slice() - Init the host pool from this device's reserved host region slice.
 *
 * The slice at @phys_addr is memremap()'d and backs a single
 * genpool that satisfies all host allocations.
 *
 * @size is the region size in bytes. Return: 0 on success, negative errno otherwise.
 */
static int mp_init_pool_from_neuron_rsvd_host_region_slice(struct neuron_mempool *mp,
							   struct neuron_mempool_set *mpset,
							   phys_addr_t phys_addr, size_t size)
{
	int ret;
	void *va;

	memset(mp, 0, sizeof(*mp));

	mp->mpset = mpset;
	mp->mem_location = MEM_LOC_HOST;

	mp->gen_pool = gen_pool_create(ilog2(mempool_min_alloc_size), -1);
	mp->gen_pool_small = NULL; // one unified mempool for host
	if (mp->gen_pool == NULL)
		return -ENOMEM;

	// A memremap'd slice is only cache-coherent for DMA if the device
	// itself is DMA-coherent (always true on x86; per-device on arm64).
	if (!dev_is_dma_coherent((struct device *)mpset->pdev)) {
		pr_err_once("reserved host region requires a DMA-coherent device\n");
		ret = -EINVAL;
		goto fail;
	}
	va = memremap(phys_addr, size, MEMREMAP_WB);
	if (va == NULL) {
		pr_err("failed to map reserved host region slice pa=0x%llx size=0x%lx\n",
		       (u64)phys_addr, (ulong)size);
		ret = -ENOMEM;
		goto fail;
	}

	ret = gen_pool_add_virt(mp->gen_pool, (unsigned long)va, phys_addr, size, -1);
	if (ret) {
		pr_err("failed to add reserved host region slice to genpool: %d\n", ret);
		memunmap(va);
		goto fail;
	}

	mp->neuron_rsvd_host_region_slice_va = va;
	mp->neuron_rsvd_host_region_slice_pa = phys_addr;
	mp->page_size = size;
	mp->page_requested_count = 1;
	mp->page_count = 1;

	snprintf(mp->name, sizeof(mp->name), "reserved host region pool");
	mp->region_size = size;
	mp->initialized = 1;

	pr_info("initialized reserved host region pool: slice pa=0x%llx size=0x%lx\n",
		(u64)phys_addr, (ulong)size);
	return 0;
fail:
	gen_pool_destroy(mp->gen_pool);
	mp->gen_pool = NULL;
	return ret;
}

/**
 * Frees all the chunks associated with the mempool and releases the mempool.
 */
static void mp_destroy_gen_pool(struct neuron_mempool *mp)
{
	BUG_ON(mp == NULL);
	if (!mp->initialized)
		return;

	if (mp->gen_pool != NULL) {
		gen_pool_destroy(mp->gen_pool);
		mp->gen_pool = NULL;
	}
	if (mp->gen_pool_small != NULL) {
		gen_pool_destroy(mp->gen_pool_small);
		mp->gen_pool_small = NULL;
	}
}

/**
 * mpset_block_carveout_regions()
 *
 * @param nd: neuron device
 * @param mpset: pointer to mpset
 * @param device_dram_addr: DRAM Channel addresses
 * @param device_dram_size: DRAM Channel sizes
 * @return int: 0 on success, o/w on failure
 */
static int mpset_block_carveout_regions(struct neuron_device *nd, struct neuron_mempool_set *mpset, u64 *device_dram_addr, u64 *device_dram_size)
{
	int ret;
	int hbm_index = 0;

	/*
	*  Block carve out regions: Upper 16 MB is used internally by firmware
	*
	*  Ideally we would carve out by simply changing the start address of the chunk;
	*  however, that breaks aligned allocation in 4.x kernel versions (fixed in 5.x).
	*  Fix here:
	*     commit 52fbf1134d479234d7e64ba9dcbaea23405f229e
	*     Author: Alexey Skidanov <alexey.skidanov@intel.com>
	*     Date:   Thu Jan 3 15:26:44 2019 -0800
	*
	*     lib/genalloc.c: fix allocation of aligned buffer from non-aligned chunk
	*/
	for (hbm_index = 0; hbm_index < mpset->num_hbms; hbm_index++) {
		const dma_addr_t start_addr = device_dram_addr[hbm_index];
		struct mem_chunk *mc = NULL;
		u32 nc_id = hbm_index; // TODO is this right?
		ret = mc_alloc_align(nd, MC_LIFESPAN_DEVICE, MEMPOOL_CARVEOUT_SIZE, 0, MEM_LOC_DEVICE, hbm_index, nc_id, NEURON_MEMALLOC_TYPE_NCDEV_DEVICE, &mc);
		if (ret) {
			pr_err("failed to allocate hbm carveout: ret=%d\n", ret);
			return -ENOMEM;
		}
		if (mc->pa != start_addr) {
			pr_err("carve out mc not offset 0!");
			mc_free(&mc);
			return -EINVAL;
		}
		ndhal->ndhal_mpset.device_dram_effective_base_addr[hbm_index] = device_dram_addr[hbm_index] + MEMPOOL_CARVEOUT_SIZE;
	}

	return 0;
}

/**
 * mpset_init_device_pools() - Prepare device mp in given mpset.
 *
 * @mpset: Pointer to mpset which need to be initialized
 * @nd: Neuron device
 *
 * Return: 0 if initialization succeeds, a negative error code otherwise.
 */
static int mpset_init_device_pools(struct neuron_mempool_set *mpset, struct neuron_device *nd)
{
	int ret;
	int hbm_index = 0;
	u64 device_dram_addr[MAX_NUM_HBMS];
	u64 device_dram_size[MAX_NUM_HBMS];

	ndhal->ndhal_mpset.mpset_set_dram_and_mpset_info(mpset, device_dram_addr, device_dram_size);

	for (hbm_index = 0; hbm_index < mpset->num_hbms; hbm_index++) {
		dma_addr_t addr = device_dram_addr[hbm_index];
		u64 sz = device_dram_size[hbm_index];
		ret = mp_init_device_mem(&mpset->mp_device[hbm_index], mpset, addr, sz, hbm_index);
		if (ret) {
			pr_err("mpset device init failed %d\n", ret);
			goto fail;
		}
	}

	ret = mpset_block_carveout_regions(nd, mpset, device_dram_addr, device_dram_size);
	if (ret) {
		goto fail;
	}

	return 0;

fail:
	for (hbm_index--; hbm_index >= 0; hbm_index--) {
		mp_destroy_gen_pool(&mpset->mp_device[hbm_index]);
	}
	memset(mpset, 0, sizeof(struct neuron_mempool_set));

	return ret;
}

/** Prints all entries in given lifespan list and returns the number of MC.
 */
static int mpset_print_lifespan_list(const char *name, struct list_head *head)
{
	int count = 0;
	struct list_head *this, *next;
	if (list_empty(head->next))
		return 0;

	pr_err("%s has unfreed mcs:\n", name);
	list_for_each_safe (this, next, head) {
		struct mem_chunk *mc = list_entry(this, struct mem_chunk, lifespan_list);
		pr_err("mc:%px ref_count:%#x pid:%d caller:%pf location:%d size:%llu\n", mc, mc->ref_count, mc->pid, mc->caller_pc, mc->mem_location, mc->size);
		count++;
	}
	return count;
}

/** Verifies all MC allocated from the mpset is freed.
 */
static void mpset_verify_all_mc_freed(struct neuron_mempool_set *mpset)
{
	int i, count;
	count = mpset_print_lifespan_list("LOCAL", &mpset->mc_lifespan_local_head);
	for (i = 0; i < NEURON_MAX_PROCESS_PER_DEVICE; i++) {
		count += mpset_print_lifespan_list("PROCESS",
						   &mpset->mc_lifespan_cur_process_head[i]);
	}
	count += mpset_print_lifespan_list("ALL_PROCESS", &mpset->mc_lifespan_all_process_head);
	count += mpset_print_lifespan_list("DEVICE", &mpset->mc_lifespan_device_head);
	BUG_ON(count != 0);
}

int mpset_constructor(struct neuron_mempool_set *mpset, void *pdev, struct neuron_device *nd)
{
	int host_page_index;
	u64 host_allocated_size = 0;
	int i;

	memset(mpset, 0, sizeof(*mpset));

	mutex_init(&mpset->lock);

	INIT_LIST_HEAD(&mpset->mc_lifespan_local_head);
	for(i = 0; i < NEURON_MAX_PROCESS_PER_DEVICE; i++) {
		INIT_LIST_HEAD(&mpset->mc_lifespan_cur_process_head[i]);
		mpset->mmap_root[i] = RB_ROOT;
	}
	INIT_LIST_HEAD(&mpset->mc_lifespan_all_process_head);
	INIT_LIST_HEAD(&mpset->mc_lifespan_device_head);

	mpset->root = RB_ROOT;
	mpset->pdev = pdev;
	mpset->nd = nd;

	// reserve host memory
	if (mpset_has_neuron_rsvd_host_region()) {
		phys_addr_t base;
		u64 per_dev_sz;
		int ret;

		ret = mpset_get_neuron_rsvd_host_region_slice(nd->device_index, &base, &per_dev_sz);
		if (ret)
			return ret;

		ret = mp_init_pool_from_neuron_rsvd_host_region_slice(&mpset->mp_neuron_rsvd_host_region,
								      mpset, base, (size_t)per_dev_sz);
		if (ret) {
			pr_err("reserved host region pool init failed %d\n", ret);
			// nothing to unwind: no host pools were initialized
			return ret;
		}
		host_allocated_size = mpset->mp_neuron_rsvd_host_region.region_size;
	} else {
		for (host_page_index = MP_HOST_RESERVE_MEMORY_POOL_COUNT - 1; host_page_index >= 0; host_page_index--) {
			u32 page_size = MP_HOST_PAGE_SIZE_MIN << host_page_index;
			u32 page_count = mempool_host_memory_size / page_size;
			int ret = 0;
			ret = mp_init_hrm_pool(&mpset->mp_hrm[host_page_index], mpset, page_size,
					       page_count);
			if (ret) {
				pr_err("mpset host init failed %d\n", ret);
				goto fail;
			}
			host_allocated_size += mpset->mp_hrm[host_page_index].region_size;
		}
	}
	pr_info("reserved %llu bytes of host memory\n", host_allocated_size);

	return mpset_init_device_pools(&nd->mpset, nd);
fail:
	for (; host_page_index < MP_HOST_RESERVE_MEMORY_POOL_COUNT; host_page_index++)
		mp_destroy_gen_pool(&mpset->mp_hrm[host_page_index]);

	return -ENOMEM;
}

static void mpset_free_lifespan_list(struct neuron_mempool_set *mpset, struct list_head *head,
				     struct list_head *new_head);
static struct list_head * mpset_get_lifespan_head(struct neuron_mempool_set *mpset, enum mc_lifespan lifespan);

void mpset_destructor(struct neuron_mempool_set *mpset)
{
	int i, hbm_index;
	struct list_head *head;
	struct neuron_device *nd;

	for(i = 0; i < NEURON_MAX_PROCESS_PER_DEVICE; i++) {
		nd = mpset->nd;
		if (nd->attached_processes[i].pid != 0) {
			pr_err("Found a still attached process: %d open_count: %d", nd->attached_processes[i].pid,
			       nd->attached_processes[i].open_count);
			head = &mpset->mc_lifespan_cur_process_head[i];
			mpset_free_lifespan_list(mpset, head, mpset_get_lifespan_head(mpset, MC_LIFESPAN_DEVICE));
		}
	}
	mpset_free_expired_mc(mpset, MC_LIFESPAN_ALL_PROCESS);
	mpset_free_expired_mc(mpset, MC_LIFESPAN_DEVICE);
	mpset_verify_all_mc_freed(mpset);

	mutex_lock(&mpset->lock);
	for (i = 0; i < MP_HOST_RESERVE_MEMORY_POOL_COUNT; i++) {
		mp_destroy_hrm_pool(&mpset->mp_hrm[i]);
		mp_destroy_gen_pool(&mpset->mp_hrm[i]);
	}
	// Reserved host region pool; both helpers no-op when it was never initialized.
	mp_destroy_hrm_pool(&mpset->mp_neuron_rsvd_host_region);
	mp_destroy_gen_pool(&mpset->mp_neuron_rsvd_host_region);

	for (hbm_index = 0; hbm_index < mpset->num_hbms; hbm_index++) {
		mp_destroy_gen_pool(&mpset->mp_device[hbm_index]);
	}
	mutex_unlock(&mpset->lock);
}

struct mem_chunk *mpset_search_mc(struct neuron_mempool_set *mp, phys_addr_t pa)
{
	struct rb_node *node = mp->root.rb_node; /* top of the tree */

	while (node) {
		struct mem_chunk *mc = rb_entry(node, struct mem_chunk, node);

		if (pa >= mc->pa && pa < (mc->pa + mc->size)) {
			return mc;
		} else if (pa < mc->pa) {
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return NULL;
}

struct mem_chunk *mpset_search_mc_get(struct neuron_mempool_set *mpset, phys_addr_t pa, enum mc_ref_type ref_type)
{
	struct mem_chunk *mc;

	// all rbtree inserts/removes happen under mpset->lock, so it alone protects the
	// search and keeps the mc alive until the reference is taken.
	mutex_lock(&mpset->lock);
	mc = mpset_search_mc(mpset, pa);
	if (mc && (WARN_ON_ONCE(mc->magic != MEMCHUNK_MAGIC || mc_ref_is_zero(mc)) ||
		   !mc_ref_inc(mc, ref_type))) {
		mc = NULL;
	}
	mutex_unlock(&mpset->lock);

	return mc;
}

static inline struct list_head * mpset_get_lifespan_head(struct neuron_mempool_set *mpset, enum mc_lifespan lifespan)
{
	struct list_head *head = NULL;
	if (lifespan == MC_LIFESPAN_LOCAL) {
		head = &mpset->mc_lifespan_local_head;
	} else if (lifespan == MC_LIFESPAN_CUR_PROCESS) {
		int slot = npid_find_process_slot(mpset->nd);
		BUG_ON(slot == -1);
		head = &mpset->mc_lifespan_cur_process_head[slot];
	} else if (lifespan == MC_LIFESPAN_ALL_PROCESS) {
		head = &mpset->mc_lifespan_all_process_head;
	} else if (lifespan == MC_LIFESPAN_DEVICE) {
		head = &mpset->mc_lifespan_device_head;
	}
	return head;
}

static void mc_add_to_lifespan_list(struct mem_chunk *mc)
{
	struct neuron_mempool_set *mpset = mc->mpset;
	struct list_head *head;
	head = mpset_get_lifespan_head(mpset, mc->lifespan);
	list_add(&mc->lifespan_list, head);
}

static void mc_remove_from_lifespan_list(struct mem_chunk *mc)
{
	list_del(&mc->lifespan_list);
}

/** Drop the alloc ref of each MC in the given lifespan list. MCs that still hold other refs
 *  (e.g. still mmapped) are moved to new_head; with no new_head they are force freed.
 *
 *  The MC is moved under mpset->lock *before* its alloc ref is dropped, so if a concurrent
 *  mc_put() (e.g. munmap) later releases it, it is unlinked from new_head under that same lock.
 *  mc_free_() drops the lock, so always restart from the head of the list.
 */
static void mpset_free_lifespan_list(struct neuron_mempool_set *mpset, struct list_head *head,
				     struct list_head *new_head)
{
	mutex_lock(&mpset->lock);
	while (!list_empty(head)) {
		struct mem_chunk *mc = list_first_entry(head, struct mem_chunk, lifespan_list);

		if (new_head) {
			if (mc->ref_count != MC_REF_INIT)
				pr_info("mc lifespan extended mc:%p refcount:%#x lifespan:%d caller:%pf\n", mc,
				       mc->ref_count, mc->lifespan, mc->caller_pc);
			list_move(&mc->lifespan_list, new_head);
		} else if (mc->ref_count != MC_REF_INIT) { // no new head, so force free the mc
			pr_err("mc leaked mc:%p refcount:%#x lifespan:%d caller:%pf\n", mc,
			       mc->ref_count, mc->lifespan, mc->caller_pc);
			mc->ref_count = MC_REF_INIT;
		}
		mc_free_(&mc, MC_REF_TYPE_ALLOC, true); // releases mpset->lock
		mutex_lock(&mpset->lock);
	}
	mutex_unlock(&mpset->lock);
}

void mpset_free_expired_mc(struct neuron_mempool_set *mpset, enum mc_lifespan lifespan)
{
	struct list_head *head, *next_head;
	head = mpset_get_lifespan_head(mpset, lifespan);
	next_head = mpset_get_lifespan_head(mpset, lifespan+1);
	mpset_free_lifespan_list(mpset, head, next_head);
}

static inline u64 get_offset_for_scratchpad_alloc(const struct neuron_mempool *mp, u64 alloc_size)
{
	/*
	Contiguous scratchpad grows backwards from the end of the main genpool
	mp->region_size - mp->small_pool_size gives us the end of the main genpool

	mp->scratchpad_size is the size of the scratchpad currently and this alloc needs to be
	adjacent to any previous scratchpad page allocations, so subtracting
	(mp->scratchpad_size + size of this alloc) gives us the offset in main genpool
	*/

	return mp->region_size - mp->small_pool_size - mp->scratchpad_size - alloc_size;
}

static int mc_alloc_internal(struct neuron_device *nd, enum mc_lifespan lifespan, u64 size, u64 align,
	     enum mem_location location, u32 hbm_index, u32 nc_id, mem_alloc_category_t mem_type,
	     struct mem_chunk **result)
{
	struct mem_chunk *mc;
	struct neuron_mempool *mp = NULL;
	struct neuron_mempool_set *mpset = &nd->mpset;
	struct gen_pool *pool = NULL;
	struct gen_pool *alt_pool = NULL;
	int ret = 0;

	*result = NULL;

	// vet size (need dhal value for this)
	// Round the size up to a full page or multiple pages.
	// Make mmap() happy with any memory allocated via this function.
	if (size > INT64_MAX) {
		return -EINVAL;
	}
	size = roundup(size, PAGE_SIZE);
	if (hbm_index >= ndhal->ndhal_address_map.num_hbms)
		return -EINVAL;
#ifdef CONFIG_FAULT_INJECTION
	if (should_fail(&neuron_fail_mc_alloc, 1))
		return -ENOMEM;
#endif
	if (nc_id >= MAX_NC_PER_DEVICE) {
		return -EINVAL;
	}

	mc = (struct mem_chunk *)kmalloc(sizeof(struct mem_chunk), GFP_KERNEL);
	if (mc == NULL)
		return -ENOMEM;

	*result = mc;
	memset(mc, 0, sizeof(struct mem_chunk));

	mutex_lock(&mpset->lock);
	if (location == MEM_LOC_HOST) {
		if (align) {
			pr_err("Allocating aligned host memory not supported");
			ret = -EINVAL;
			goto exit;

		}
		if (mpset_has_neuron_rsvd_host_region()) {
			// Must not fall back to dma_alloc_coherent(): that memory would
			// live outside the reserved host region.
			mp = &mpset->mp_neuron_rsvd_host_region;
			mc->va = gen_pool_dma_alloc(mp->gen_pool, size, &mc->pa);
			mc->gen_pool = mp->gen_pool;
			if (mc->va == NULL)
				pr_info("reserved host region exhausted, needed %llu\n", size);
		} else {
			dma_addr_t addr;
			mc->va = dma_alloc_coherent(mpset->pdev, size, &addr,
					GFP_KERNEL | GFP_DMA32);
			mc->pa = (phys_addr_t)addr;
			// try to fill from reserved host memory
			if (mc->va == NULL) {
				int i;
				for (i = 0; i < MP_HOST_RESERVE_MEMORY_POOL_COUNT; i++) {
					u32 page_size = MP_HOST_PAGE_SIZE_MIN << i;
					if (page_size < size)
						continue;
					mp = &mpset->mp_hrm[i];
					mc->va = gen_pool_dma_alloc(mp->gen_pool, size, &mc->pa);
					mc->gen_pool = mp->gen_pool;
					if (mc->va) {
						// failed dma_alloc_coherent() above will generate a dump in dmesg
						// to make sure we don't chase the wrong leads in the future make clear
						// that the allocation was completed from our internal pool
						pr_err("Completed host allocation of %lluB from the internal pool\n", size);
						break;
					}
				}
			}
		}
		if (mc->va) {
			// dma_alloc_coherent() returns zeroed memory but gen_pool allocations
			// don't, and reserved pools keep contents across frees, processes and
			// driver reloads. Zero them so callers see the same contract on every
			// path and stale data from a previous owner is never exposed.
			if (mc->gen_pool)
				memset(mc->va, 0, size);
			mc->pa |= ndhal->ndhal_address_map.pci_host_base;
		} else
			pr_info("host mem occupied %lld\n", mpset->host_mem_size);
	} else {
		mp = &mpset->mp_device[hbm_index];
		if (!mp->gen_pool) {
			pr_err("mempool not initialized\n");
			ret = -ENOMEM;
			goto exit;
		}

		if (mp->gen_pool_small != NULL && size <= mempool_small_alloc_max) {
			pool = mp->gen_pool_small;
			alt_pool = mp->gen_pool;
		} else {
			pool = mp->gen_pool;
			alt_pool = mp->gen_pool_small;
		}

		if (NEURON_MEMALLOC_TYPE(mem_type) == NEURON_MEMALLOC_TYPE_CONTIGUOUS_SCRATCHPAD_DEVICE) {
			pool = mp->gen_pool;
			alt_pool = NULL;
			struct genpool_data_fixed offset_data = { .offset = get_offset_for_scratchpad_alloc(mp, size) };
			mc->va = (void *)gen_pool_alloc_algo(pool, size,
						     gen_pool_fixed_alloc, &offset_data);
			if (mc->va == NULL) {
				pr_err("nd %d HBM %d: Could not allocate %lld bytes at offset %ld for contiguous scratchpad\n", nd->device_index, hbm_index, size, offset_data.offset);
				ret = -ENOMEM;
				goto exit;
			}
			mc->pa = gen_pool_virt_to_phys(pool, (unsigned long)mc->va);
			mc->gen_pool = pool;
			mp->scratchpad_size += size;
		} else if (align > PAGE_SIZE) {

			if (align > INT_MAX) {
				pr_err("alignment value not supported %llu\n", align);
				ret = -EINVAL;
				goto exit;
			}
			struct genpool_data_align align_data = { .align = align};
			mc->va = (void *)gen_pool_alloc_algo(pool, size,
							     gen_pool_first_fit_align, &align_data);
			if (mc->va == NULL && alt_pool != NULL) {
				bool pool_is_main = (pool == mp->gen_pool);
				pr_warn_once("no space in %s genpool for HBM %d, needed %lld (alignment %lld), trying %s genpool\n", pool_is_main ? "main":"small",
					hbm_index, size, align, pool_is_main ? "small":"main");
				mc->va = (void *)gen_pool_alloc_algo(alt_pool, size,
							     gen_pool_first_fit_align, &align_data);
				mc->gen_pool = alt_pool;
			} else {
				mc->gen_pool = pool;
			}
			mc->pa = gen_pool_virt_to_phys(mc->gen_pool, (unsigned long) mc->va);
			if ((((align-1) & mc->pa) != 0) || mc->va == NULL){
				pr_err("Aligned memory allocation failed! size: 0x%llx, alignment: 0x%llx\n", size, align);
				if (mc->va != NULL) {
					gen_pool_free(mc->gen_pool, (unsigned long)mc->va, size);
				}
				ret = -ENOMEM;
				goto exit;
			}
		} else {
			mc->va = gen_pool_dma_alloc(pool, size, &mc->pa);
			if (mc->va == NULL && alt_pool != NULL) {
				bool pool_is_main = (pool == mp->gen_pool);
				pr_warn_once("no space in %s genpool for HBM %d, needed %lld, trying %s genpool\n", pool_is_main ? "main":"small",
					hbm_index, size, pool_is_main ? "small":"main");
				mc->va = gen_pool_dma_alloc(alt_pool, size, &mc->pa);
				mc->gen_pool = alt_pool;
			} else {
				mc->gen_pool = pool;
			}
		}
		if (mc->va) {
			mp->allocated_size += size;
		} else {
			if (mp->gen_pool_small == NULL) {
				pr_info("%s total %ld occupied %ld needed %lld available - main gen pool %ld\n", mp->name,
					mp->region_size, mp->allocated_size, size, gen_pool_avail(mp->gen_pool));
			} else {
				pr_info("%s total %ld occupied %ld needed %lld available - main gen pool %ld, small gen pool %ld\n", mp->name,
					mp->region_size, mp->allocated_size, size, gen_pool_avail(mp->gen_pool), gen_pool_avail(mp->gen_pool_small));
			}
		}
	}
	if (mc->va == NULL) {
		ret = -ENOMEM;
		goto exit;
	}
	
	mc->magic = MEMCHUNK_MAGIC;
	mc->mpset = mpset;
	mc->mp = mp;
	mc->size = size;
	mc->mc_handle = NMCH_INVALID_HANDLE;
	mc->mem_location = location;
	mc->hbm_index = hbm_index;
	mc->nc_id = nc_id;
	mc->pid = task_tgid_nr(current);
	mc->ref_count = MC_REF_INIT;
	mc->lifespan = lifespan;
	mc->caller_pc = __builtin_return_address(0);
	mc->alloc_type = mem_type;
	mc_add_to_lifespan_list(mc);

	write_lock(&mpset->rblock);
	mc_insert_node(&mpset->root, mc);
	write_unlock(&mpset->rblock);

	if (location == MEM_LOC_HOST) {
		mpset->host_mem_size += size;
		nsysfsmetric_inc_counter(nd, NON_NDS_METRIC, NON_NDS_COUNTER_HOST_MEM, nc_id, size, false);
	} else {
		mpset->device_mem_size += size;
		nsysfsmetric_inc_counter(nd, NON_NDS_METRIC, NON_NDS_COUNTER_DEVICE_MEM, nc_id, size, false);
	}
	mem_type = NEURON_MEMALLOC_TYPE(mem_type);
	if (!(mem_type >= 0 && mem_type < NEURON_MEMALLOC_TYPE_MAX)) {
		pr_warn_once("Memory allocation of unexpected type %d\n", mem_type);
		mem_type = (location == MEM_LOC_HOST) ? NEURON_MEMALLOC_TYPE_UNKNOWN_HOST : NEURON_MEMALLOC_TYPE_UNKNOWN_DEVICE;
	}
	int nc = (location == MEM_LOC_HOST) ? (-1) : (nc_id);
	int counter = mem_alloc_type_to_sysfs_counter[mem_type];
	nsysfsmetric_inc_counter(nd, NON_NDS_METRIC, counter, nc, size, false);

	npid_add_allocated_memory(nd, location, size);

exit:
	mutex_unlock(&mpset->lock);
	if (ret) {
		kfree(mc);
		*result = NULL;
	}
	return ret;
}

int mc_alloc_align(struct neuron_device *nd, enum mc_lifespan lifespan, u64 size, u64 align,
		   enum mem_location location, u32 hbm_index, u32 nc_id, mem_alloc_category_t mem_type,
		   struct mem_chunk **result) {
	return mc_alloc_internal(nd, lifespan, size, align, location, hbm_index, nc_id, mem_type, result);
};

// if locked, caller already holds mpset->lock. The lock is always released on return.
// return value: true if mc was released, false if not
static bool mc_free_(struct mem_chunk **mcp, enum mc_ref_type ref_type, bool locked)
{
	struct neuron_mempool_set *mpset;
	struct mem_chunk *mc = *mcp;
	*mcp = NULL;

	BUG_ON(mc == NULL);
	BUG_ON(mc->magic != MEMCHUNK_MAGIC);
	BUG_ON(mc_ref_is_zero(mc));
	mpset = mc->mpset;
	BUG_ON(mpset == NULL);
	if (!locked) {
		mutex_lock(&mpset->lock);
	}
	mc_ref_dec(mc, ref_type);
	if (!mc_ref_is_zero(mc)) {
		mutex_unlock(&mpset->lock);
		return false;
	}

	if (mc->mc_handle != NMCH_INVALID_HANDLE) {
		nmch_handle_free(mpset->nd, mc->mc_handle);
	}

	write_lock(&mpset->rblock);
	mc_remove_node(&mpset->root, mc);
	write_unlock(&mpset->rblock);
	mem_alloc_category_t mem_type = NEURON_MEMALLOC_TYPE(mc->alloc_type);
	if (!(mem_type >= 0 && mem_type < NEURON_MEMALLOC_TYPE_MAX)) {
		mem_type = (mc->mem_location == MEM_LOC_HOST) ? NEURON_MEMALLOC_TYPE_UNKNOWN_HOST : NEURON_MEMALLOC_TYPE_UNKNOWN_DEVICE;
	}
	int nc = (mc->mem_location == MEM_LOC_HOST) ? (-1) : (mc->nc_id);
	int counter = mem_alloc_type_to_sysfs_counter[mem_type];
	nsysfsmetric_dec_counter(mpset->nd, NON_NDS_METRIC, counter, nc, mc->size, false);
	if (mc->mem_location == MEM_LOC_HOST) {
		if (mc->mp) {
			gen_pool_free(mc->gen_pool, (u64)mc->va, mc->size);
			mc->mp->allocated_size -= mc->size;
		} else {
			dma_free_coherent(mpset->pdev, mc->size, mc->va, mc->pa & ~ndhal->ndhal_address_map.pci_host_base);
		}
		mpset->host_mem_size -= mc->size;
		nsysfsmetric_dec_counter(mpset->nd, NON_NDS_METRIC, NON_NDS_COUNTER_HOST_MEM, mc->nc_id, mc->size, false);
	} else if (mc->mem_location == MEM_LOC_DEVICE) {
		struct neuron_mempool *mp;
		mp = &mpset->mp_device[mc->hbm_index];
		gen_pool_free(mc->gen_pool, (u64)mc->va, mc->size);
		mp->allocated_size -= mc->size;
		mpset->device_mem_size -= mc->size;
		nsysfsmetric_dec_counter(mpset->nd, NON_NDS_METRIC, NON_NDS_COUNTER_DEVICE_MEM, mc->nc_id, mc->size, false);
	} else {
		BUG();
	}

	if (NEURON_MEMALLOC_TYPE(mc->alloc_type) == NEURON_MEMALLOC_TYPE_CONTIGUOUS_SCRATCHPAD_DEVICE) {
		if (mc->pa + mc->mp->scratchpad_size != mc->mp->main_pool_end_addr) {
			// Freeing in the middle of the contiguous scratchpad, which is wrong
			// However, we can't return errors in this function, so just log an error

			pr_err("nd%d: contiguous scratchpad: freeing page with pa %lld, expected page with pa %lld to be freed first",
				mc->mpset->nd->device_index, mc->pa, mc->mp->main_pool_end_addr - mc->mp->scratchpad_size);
		}

		mc->mp->scratchpad_size -= mc->size;
	}

	npid_dec_allocated_memory(mpset->nd, mc->mem_location, mc->size);
	mc_remove_from_lifespan_list(mc);
	mc->magic = 0xDEAD;
	mutex_unlock(&mpset->lock);

	kfree(mc);
	return true;
}

void mc_free(struct mem_chunk **mcp)
{
	mc_free_(mcp, MC_REF_TYPE_ALLOC, false);
}

int mc_free_by_handle(struct neuron_device *nd, neuron_mc_handle_t mc_handle)
{
	struct neuron_mempool_set *mpset = &nd->mpset;
	struct mem_chunk *mc;

	mutex_lock(&mpset->lock);
	mc = mc_handle_find(nd, mc_handle);
	if (mc == NULL) {
		mutex_unlock(&mpset->lock);
		return -ENOENT;
	}

	if (mc->pid != task_tgid_nr(current) || !NEURON_MEMALLOC_IS_USER(mc->alloc_type)) {
		pr_err_ratelimited("Process %d is trying to free memory it doesn't own. Memory is owned by process %d, or internal allocations\n", task_tgid_nr(current), mc->pid);
		mutex_unlock(&mpset->lock);
		return -EPERM;
	}
	trace_ioctl_mem_alloc(nd, mc);
	mc_free_(&mc, MC_REF_TYPE_ALLOC, true);
	return 0;
}

struct mem_chunk *mc_get(struct neuron_device *nd, neuron_mc_handle_t mc_handle, enum mc_ref_type ref_type)
{
	struct neuron_mempool_set *mpset = &nd->mpset;
	struct mem_chunk *mc;

	// mc_free_() drops the handle under mpset->lock before releasing the mc,
	// so holding it across lookup + inc guarantees the mc can't go away under us.
	mutex_lock(&mpset->lock);
	mc = mc_handle_find(nd, mc_handle);
	// a valid handle implies a live mc (handle is dropped before the mc is released)
	if (mc == NULL || WARN_ON_ONCE(mc->magic != MEMCHUNK_MAGIC || mc_ref_is_zero(mc)) ||
	    !mc_ref_inc(mc, ref_type)) {
		mc = NULL;
	}
	mutex_unlock(&mpset->lock);

	return mc;
}

void mc_put(struct mem_chunk **mcp, enum mc_ref_type ref_type)
{
	mc_free_(mcp, ref_type, false);
}

int mc_dump_all_chunks(struct neuron_device *nd, u32 hbm_index, u32 num_entries_in, struct neuron_ioctl_mem_chunk_info *data, u32 *num_entries_out)
{
	struct neuron_mempool_set *mpset = &nd->mpset;
	u32 cnt = 0;
	struct rb_node *node;

	read_lock(&mpset->rblock);
	for (node = rb_first(&mpset->root); node; node = rb_next(node)) {
		struct mem_chunk *mc = rb_entry(node, struct mem_chunk, node);
		if (mc->mem_location == MEM_LOC_DEVICE && mc->hbm_index == hbm_index) {
			if (cnt < num_entries_in) {
				struct neuron_ioctl_mem_chunk_info *i = &data[cnt];
				i->pa = mc->pa;
				i->size = mc->size;
				i->mem_type = NEURON_MEMALLOC_TYPE(mc->alloc_type);
			}
			cnt++;
		}
	}
	read_unlock(&mpset->rblock);
	*num_entries_out = cnt;
	return 0;
}

