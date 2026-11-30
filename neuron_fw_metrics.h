// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * Metrics decoded from the firmware HBM layout into nd->fw_metrics.
 */

#ifndef NEURON_FW_METRICS_H
#define NEURON_FW_METRICS_H

#include <linux/spinlock.h>
#include <linux/types.h>

struct neuron_device;

/* record types */
enum fw_metrics_type {
	FW_METRICS_TYPE_LIVENESS = 3,
	FW_METRICS_TYPE_HAM_ARB_ENCODING = 1,
	FW_METRICS_TYPE_NORMALIZED_CHIP_TEMP = 2,
	FW_METRICS_TYPE_MAX = 4, /* one past the highest type, this and higher are ignored */
};

#define FW_METRICS_MAX_TPBS 8
#define FW_METRICS_MAX_DIES 2
#define FW_METRICS_HAM_MONITORS 8 /* top 8 of the 14 HAM monitors */

/* the liveness counter advances every 500ms */
#define FW_METRICS_LIVENESS_TIMEOUT_MS 2000

enum fw_metrics_liveness {
	FW_METRICS_LIVENESS_UNKNOWN = 0, /* no valid layout, or no beat since it became valid */
	FW_METRICS_LIVENESS_ALIVE,
	FW_METRICS_LIVENESS_DEAD, /* valid layout, but no beat for FW_METRICS_LIVENESS_TIMEOUT_MS */
};

/* one HAM monitor's share of a TPB's arbitration window */
struct fw_metrics_ham_monitor {
	u8 monitor; /* 0-3 UM 0-3, 4-5 SW 0-1, 6-13 GPIO 0-7 */
	u16 share; /* out of 4095 */
};

/* per-TPB HAM arbitration */
struct fw_metrics_ham_arb {
	u32 timestamp_hi; /* high 32 bits of the TPB's notification timestamp at the write */
	struct fw_metrics_ham_monitor monitors[FW_METRICS_HAM_MONITORS]; /* highest share first */
};

/* metrics the read carried, other values are meaningless */
struct fw_metrics_present {
	bool ham_arb[FW_METRICS_MAX_TPBS];
	bool chip_temp[FW_METRICS_MAX_DIES];
};

/* metrics from one read */
struct fw_metrics_snapshot {
	enum fw_metrics_liveness liveness;
	struct fw_metrics_present present; /* all false unless liveness is ALIVE */

	struct fw_metrics_ham_arb ham_arb[FW_METRICS_MAX_TPBS];
	u8 chip_temp[FW_METRICS_MAX_DIES]; /* per-die max, 0 (50C or below) to 255 (105C or above) */
};

/* liveness counter across reads */
struct fw_metrics_liveness_track {
	u64 since_ns; /* ktime_get_ns() of the last change or of the streak's first read, 0 if no streak */
	u16 counter;
	bool beat; /* the counter changed during the streak */
	bool read; /* the read being decoded carried the counter */
};

/* nd->fw_metrics. The metrics thread decodes into next and publishes it, readers use fw_metrics_get(). */
struct neuron_fw_metrics {
	spinlock_t lock; /* protects published and published_ns */
	struct fw_metrics_snapshot published;
	u64 published_ns; /* ktime_get_ns() at the publish */

	struct fw_metrics_snapshot next;
	struct fw_metrics_liveness_track live;
};

/**
 * fw_metrics_init() - set up nd->fw_metrics
 * @nd: neuron device
 */
void fw_metrics_init(struct neuron_device *nd);

/**
 * fw_metrics_decode() - parse one layout record into the next snapshot
 * @nd: neuron device
 * @type_id: the record's payload type
 * @payload: the payload bytes
 * @length: payload length in bytes
 *
 * Ignores types without a decoder and rejects payloads that aren't exactly
 * their type's size.
 */
void fw_metrics_decode(struct neuron_device *nd, u16 type_id, const u8 *payload, u32 length);

/**
 * fw_metrics_publish() - finish a read and publish its snapshot
 * @nd: neuron device
 *
 * Call once per read attempt, valid or not. Sets the liveness and drops every
 * metric unless firmware is alive.
 */
void fw_metrics_publish(struct neuron_device *nd);

/**
 * fw_metrics_get() - copy the last published snapshot
 * @nd: neuron device
 * @out: the copy
 *
 * A snapshot older than FW_METRICS_LIVENESS_TIMEOUT_MS reads as UNKNOWN with
 * nothing present.
 */
void fw_metrics_get(struct neuron_device *nd, struct fw_metrics_snapshot *out);

#endif

