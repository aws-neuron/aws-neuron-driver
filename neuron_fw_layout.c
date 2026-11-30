// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * Reader for the firmware HBM layout, see neuron_fw_layout.h.
 */

#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>

#include "neuron_fw_layout.h"
#include "neuron_fw_metrics.h"
#include "neuron_device.h"
#include "neuron_dhal.h"
#include "neuron_dma.h"
#include "neuron_fw_io.h"
#include "neuron_mempool.h"

/* layout major version this driver parses, unrelated to the misc-ram version */
#define FW_LAYOUT_VER_MAJOR 1

/* The layout starts 1MB into HBM0, inside the carveout (MEMPOOL_CARVEOUT_SIZE).
 * The driver reads the first 4KB, well above what firmware publishes today.
 */
#define FW_LAYOUT_REGION_HBM_OFFSET 0x100000ull
#define FW_LAYOUT_REGION_SIZE 0x1000u

#define FW_LAYOUT_MAGIC 0x5043 /* "PC" */
#define FW_LAYOUT_HDR_INITIALIZED (1u << 0) /* layout fully written */

#define FW_LAYOUT_HEADER_SIZE 64
#define FW_LAYOUT_TLV_SIZE 8

/* header at the base of the region, little-endian */
struct fw_layout_header {
	u16 magic; /* 0x00 FW_LAYOUT_MAGIC */
	u16 flags; /* 0x02 FW_LAYOUT_HDR_INITIALIZED */
	u16 ver_major; /* 0x04 incompatible changes */
	u16 ver_minor; /* 0x06 new record types only */
	u32 record_count; /* 0x08 */
	u32 header_crc32; /* 0x0C crc32c of the header with this field zeroed */
	u8 reserved[48]; /* 0x10 */
} __packed;

/* record descriptor, followed by its payload */
struct fw_layout_tlv {
	u16 type_id; /* +0x00 enum fw_metrics_type, unknown types are skipped */
	u16 flags; /* +0x02 reserved */
	u32 length; /* +0x04 payload bytes */
} __packed;

static_assert(sizeof(struct fw_layout_header) == FW_LAYOUT_HEADER_SIZE, "fw layout header must be 64 bytes");
static_assert(sizeof(struct fw_layout_tlv) == FW_LAYOUT_TLV_SIZE, "fw layout descriptor must be 8 bytes");
static_assert(FW_LAYOUT_REGION_SIZE <= MAX_DMA_DESC_SIZE, "fw layout read must fit one DMA descriptor");
static_assert(IS_ALIGNED(FW_LAYOUT_HEADER_SIZE, FW_LAYOUT_PAYLOAD_ALIGN) && IS_ALIGNED(FW_LAYOUT_TLV_SIZE, FW_LAYOUT_PAYLOAD_ALIGN),
	      "fw layout header and descriptor must keep records aligned");

static int fw_layout_enable = 1;
module_param(fw_layout_enable, int, S_IRUSR | S_IRGRP);
MODULE_PARM_DESC(fw_layout_enable, "enable the firmware HBM layout reader");

/* retry interval after a failed allocation or read */
#define FW_LAYOUT_READ_RETRY_MS 10000

/* DMA the region into the snapshot with one descriptor on NC0's default H2T queue */
static int fw_layout_read_region(struct neuron_device *nd)
{
	dma_addr_t region_pa = ndhal->ndhal_mpset.device_dram_effective_base_addr[0] - MEMPOOL_CARVEOUT_SIZE +
			       FW_LAYOUT_REGION_HBM_OFFSET;
	int ret = -EBUSY;

	// resets rebuild the H2T rings under h2t_reset_lock, and a failed one
	// leaves NC0's freed. Other operations which can disrupt H2D DMA also take this lock.
	if (!mutex_trylock(&nd->h2t_reset_lock))
		return -EBUSY;
	if (nd->dmar_init_done[0])
		ret = ndma_memcpy(nd, 0, region_pa, nd->fw_layout.snapshot_mc->pa, FW_LAYOUT_REGION_SIZE);
	mutex_unlock(&nd->h2t_reset_lock);
	return ret;
}

/*
 * Check the snapshot's magic, INITIALIZED flag, crc32c and ver_major, in that order.
 * Returns -EAGAIN if it isn't valid yet and -EINVAL for an unsupported major.
 */
static int fw_layout_check_header(struct neuron_device *nd, struct fw_layout_header *hdr)
{
	u32 crc;

	memcpy(hdr, nd->fw_layout.snapshot_mc->va, sizeof(*hdr));

	if (hdr->magic != FW_LAYOUT_MAGIC)
		return -EAGAIN;
	if (!(hdr->flags & FW_LAYOUT_HDR_INITIALIZED))
		return -EAGAIN; // firmware is mid-write
	crc = hdr->header_crc32;
	hdr->header_crc32 = 0;
	if (fw_io_calc_crc32((const u8 *)hdr, sizeof(*hdr)) != crc)
		return -EAGAIN; // torn or corrupt header
	hdr->header_crc32 = crc;
	// TODO: refactor if we need to support multiple major versions
	if (hdr->ver_major != FW_LAYOUT_VER_MAJOR) {
		pr_err_once("nd%d: fw layout ver %u.%u unsupported (driver supports major %u), not parsing\n",
			    nd->device_index, hdr->ver_major, hdr->ver_minor, FW_LAYOUT_VER_MAJOR);
		return -EINVAL;
	}
	return 0;
}

/* decode the snapshot's records into the next metrics snapshot */
static void fw_layout_decode(struct neuron_device *nd)
{
	const u8 *region = nd->fw_layout.snapshot_mc->va;
	struct fw_layout_header hdr;
	u32 pos = sizeof(hdr);
	u32 i;

	if (fw_layout_check_header(nd, &hdr))
		return;
	pr_info_once("nd%d: fw layout ver %u.%u active, %u records\n",
		     nd->device_index, hdr.ver_major, hdr.ver_minor, hdr.record_count);

	for (i = 0; i < hdr.record_count; i++) {
		const struct fw_layout_tlv *tlv;

		if (pos + sizeof(*tlv) > FW_LAYOUT_REGION_SIZE)
			goto overflow;
		tlv = (const void *)(region + pos);
		pos += sizeof(*tlv);
		if (tlv->length > FW_LAYOUT_REGION_SIZE - pos)
			goto overflow;
		// later offsets depend on this length
		if (!IS_ALIGNED(tlv->length, FW_LAYOUT_PAYLOAD_ALIGN)) {
			pr_err_once("nd%d: fw layout record %u of %u has unaligned length %u, skipping the rest\n",
				    nd->device_index, i, hdr.record_count, tlv->length);
			return;
		}

		fw_metrics_decode(nd, tlv->type_id, region + pos, tlv->length);
		pos += tlv->length;
	}
	return;

overflow:
	pr_err_once("nd%d: fw layout record %u of %u runs past the %u bytes read, skipping the rest\n",
		    nd->device_index, i, hdr.record_count, FW_LAYOUT_REGION_SIZE);
}

/* read and decode the region, returns the ms until the next read */
static unsigned int fw_layout_read(struct neuron_device *nd)
{
	struct neuron_fw_layout *fwl = &nd->fw_layout;
	int ret;

	// firmware publishes only after the version ack, and only if it has the feature.
	// NOTE: metrics stay absent for a few seconds after any reset, device or
	// TPB, even with the version acked. Firmware rebuilds the layout first, and
	// the header fails the check until it's done.
	if (!nd->misc_ram_version_acked || !fw_layout_supported(nd))
		return FW_LAYOUT_READ_INTERVAL_MS;

	if (!fwl->snapshot_mc && mc_alloc_align(nd, MC_LIFESPAN_DEVICE, FW_LAYOUT_REGION_SIZE, 0, MEM_LOC_HOST, 0, 0,
						NEURON_MEMALLOC_TYPE_NCDEV_HOST, &fwl->snapshot_mc)) {
		pr_err_once("nd%d: no host buffer for the fw layout, retrying every %ums\n",
			    nd->device_index, FW_LAYOUT_READ_RETRY_MS);
		return FW_LAYOUT_READ_RETRY_MS;
	}

	ret = fw_layout_read_region(nd);
	if (ret == -EBUSY)
		return FW_LAYOUT_READ_INTERVAL_MS; // a reset, H2T queue setup or iATU programming holds the lock, or NC0's rings are down
	if (ret) {
		pr_err_once("nd%d: fw layout read failed (%d), retrying every %ums\n",
			    nd->device_index, ret, FW_LAYOUT_READ_RETRY_MS);
		return FW_LAYOUT_READ_RETRY_MS;
	}

	fw_layout_decode(nd);
	return FW_LAYOUT_READ_INTERVAL_MS;
}

void fw_layout_poll(struct neuron_device *nd)
{
	struct neuron_fw_layout *fwl = &nd->fw_layout;

	if (time_before(jiffies, fwl->next_read))
		return;
	fwl->next_read = jiffies + msecs_to_jiffies(fw_layout_read(nd));
	fw_metrics_publish(nd);
}

bool fw_layout_arch_supported(void)
{
	return ndhal->ndhal_fw_io.feature_min_misc_ram_ver[MISC_RAM_FEATURE_FW_METRICS] != 0;
}

bool fw_layout_supported(struct neuron_device *nd)
{
	return fw_layout_enable && fw_io_misc_ram_feature_supported(nd, MISC_RAM_FEATURE_FW_METRICS);
}

