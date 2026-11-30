// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * Reader for the firmware HBM layout.
 *
 * Instead of fixed misc-ram registers, firmware publishes a versioned,
 * self-describing region in the HBM0 firmware carveout. A 64-byte header is
 * followed by record_count records, each an 8-byte TLV (type-length-value)
 * descriptor followed by its payload.
 *
 *   header -> tlv 1 -> payload 1 -> tlv 2 -> payload 2 -> ...
 *
 * This file handles the layout only. The payload decoders are in
 * neuron_fw_metrics.c.
 *
 * 1. Firmware publishes only after it accepts the driver's misc-ram version,
 *    so the reader waits for nd->misc_ram_version_acked.
 * 2. Every FW_LAYOUT_READ_INTERVAL_MS the reader DMAs the region into a
 *    snapshot, checks the header (magic, INITIALIZED, crc32c, ver_major) and
 *    decodes each record. Metrics are present only while the liveness counter
 *    advances, so a read with an invalid header has none.
 * 3. Firmware rebuilds the layout on any reset, device or TPB, and the header
 *    is invalid until it's done. Records may still read zero or stale for a
 *    while. Metrics that need freshness have their own guard, like the HAM
 *    timestamp.
 */

#ifndef NEURON_FW_LAYOUT_H
#define NEURON_FW_LAYOUT_H

#include <linux/types.h>

struct neuron_device;
struct mem_chunk;

#define FW_LAYOUT_READ_INTERVAL_MS 250

#define FW_LAYOUT_PAYLOAD_ALIGN 4 /* payload lengths are multiples of this */

struct neuron_fw_layout {
	struct mem_chunk *snapshot_mc; /* DMA target, allocated on the first read */
	unsigned long next_read; /* jiffies */
};

/**
 * fw_layout_poll() - read the layout and decode it into nd->fw_metrics
 * @nd: neuron device
 *
 * Called every metrics tick while the device is READY. Reads at most every
 * FW_LAYOUT_READ_INTERVAL_MS.
 */
void fw_layout_poll(struct neuron_device *nd);

/**
 * fw_layout_arch_supported() - whether firmware on this arch can ever publish the layout
 *
 * Metrics from the layout aren't exposed where it can't.
 */
bool fw_layout_arch_supported(void);

/**
 * fw_layout_supported() - whether the device can publish the layout at all
 * @nd: neuron device
 *
 * False if the reader is disabled or the device's firmware can't provide
 * firmware metrics, see fw_io_misc_ram_feature_supported().
 */
bool fw_layout_supported(struct neuron_device *nd);

#endif

