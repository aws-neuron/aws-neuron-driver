// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2026, Amazon.com, Inc. or its affiliates. All Rights Reserved
 *
 * Decoders for the firmware HBM layout records. Instances of a type identify
 * themselves in the payload, not by position.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>

#include "neuron_fw_metrics.h"
#include "neuron_fw_layout.h"
#include "neuron_device.h"

/* Payload wire formats, little-endian. Decoders read them in place in the
 * snapshot, so they're __packed for unaligned access.
 */
struct fw_metrics_ham_arb_payload {
	u8 tpb; /* +0 */
	u8 reserved[3]; /* +1 */
	u32 timestamp_hi; /* +4 high 32 bits of the notification timestamp */
	u32 monitors[4]; /* +8 two monitors per word, index[3:0] share[15:4] in each half */
} __packed;

struct fw_metrics_chip_temp_payload {
	u8 temp; /* +0 normalized */
	u8 die; /* +1 */
	u8 reserved[2]; /* +2 */
} __packed;

struct fw_metrics_liveness_payload {
	u16 reserved; /* +0 */
	u16 counter; /* +2 advances every 500ms, wraps at 16 bits */
} __packed;

static_assert(sizeof(struct fw_metrics_ham_arb_payload) == 24, "HAM arbitration payload must be 24 bytes");
static_assert(sizeof(struct fw_metrics_chip_temp_payload) == 4, "chip temperature payload must be 4 bytes");
static_assert(sizeof(struct fw_metrics_liveness_payload) == 4, "liveness payload must be 4 bytes");
static_assert(IS_ALIGNED(sizeof(struct fw_metrics_ham_arb_payload), FW_LAYOUT_PAYLOAD_ALIGN) &&
	      IS_ALIGNED(sizeof(struct fw_metrics_chip_temp_payload), FW_LAYOUT_PAYLOAD_ALIGN) &&
	      IS_ALIGNED(sizeof(struct fw_metrics_liveness_payload), FW_LAYOUT_PAYLOAD_ALIGN),
	      "payload sizes must be multiples of FW_LAYOUT_PAYLOAD_ALIGN");
static_assert(FW_METRICS_HAM_MONITORS == 2 * ARRAY_SIZE(((struct fw_metrics_ham_arb_payload *)0)->monitors),
	      "two HAM monitors per payload word");

void fw_metrics_init(struct neuron_device *nd)
{
	spin_lock_init(&nd->fw_metrics.lock);
}

/* one 16-bit half of a HAM monitors word */
static struct fw_metrics_ham_monitor fw_metrics_ham_monitor(u16 half)
{
	return (struct fw_metrics_ham_monitor){ .monitor = half & 0xf, .share = half >> 4 };
}


static void fw_metrics_decode_ham_arb(struct neuron_device *nd, const void *payload)
{
	const struct fw_metrics_ham_arb_payload *p = payload;
	struct fw_metrics_ham_arb *ham;
	int i;

	// newer platforms may have more TPBs than this driver knows, drop those
	if (p->tpb >= FW_METRICS_MAX_TPBS)
		return;

	ham = &nd->fw_metrics.next.ham_arb[p->tpb];
	ham->timestamp_hi = p->timestamp_hi;
	// word i holds ranks 2i (low half) and 2i + 1 (high half)
	for (i = 0; i < ARRAY_SIZE(p->monitors); i++) {
		ham->monitors[2 * i] = fw_metrics_ham_monitor(p->monitors[i] & 0xffff);
		ham->monitors[2 * i + 1] = fw_metrics_ham_monitor(p->monitors[i] >> 16);
	}
	nd->fw_metrics.next.present.ham_arb[p->tpb] = true;
}

static void fw_metrics_decode_chip_temp(struct neuron_device *nd, const void *payload)
{
	const struct fw_metrics_chip_temp_payload *p = payload;

	if (p->die >= FW_METRICS_MAX_DIES)
		return;

	nd->fw_metrics.next.chip_temp[p->die] = p->temp;
	nd->fw_metrics.next.present.chip_temp[p->die] = true;
}

static void fw_metrics_decode_liveness(struct neuron_device *nd, const void *payload)
{
	const struct fw_metrics_liveness_payload *p = payload;
	struct fw_metrics_liveness_track *live = &nd->fw_metrics.live;

	// firmware sets INITIALIZED before its first beat, so a streak starts without one
	if (!live->since_ns) {
		live->since_ns = ktime_get_ns();
		live->beat = false;
	} else if (p->counter != live->counter) {
		// the counter wraps at 16 bits, so any change is a beat
		live->since_ns = ktime_get_ns();
		live->beat = true;
	}
	live->counter = p->counter;
	live->read = true;
}

/* decoders by type, types without one are ignored */
static const struct fw_metrics_decoder {
	const char *name;
	u32 length; /* payloads of any other length are rejected */
	void (*decode)(struct neuron_device *nd, const void *payload);
} fw_metrics_decoders[FW_METRICS_TYPE_MAX] = {
	[FW_METRICS_TYPE_HAM_ARB_ENCODING] = { "HAM arbitration", sizeof(struct fw_metrics_ham_arb_payload),
					       fw_metrics_decode_ham_arb },
	[FW_METRICS_TYPE_NORMALIZED_CHIP_TEMP] = { "chip temperature", sizeof(struct fw_metrics_chip_temp_payload),
						   fw_metrics_decode_chip_temp },
	[FW_METRICS_TYPE_LIVENESS] = { "liveness", sizeof(struct fw_metrics_liveness_payload),
				       fw_metrics_decode_liveness },
};

void fw_metrics_decode(struct neuron_device *nd, u16 type_id, const u8 *payload, u32 length)
{
	const struct fw_metrics_decoder *d;

	if (type_id >= FW_METRICS_TYPE_MAX || !fw_metrics_decoders[type_id].decode)
		return;
	d = &fw_metrics_decoders[type_id];
	if (length != d->length) {
		pr_err_once("nd%d: fw layout %s payload is %u bytes, expected %u\n",
			    nd->device_index, d->name, length, d->length);
		return;
	}
	d->decode(nd, payload);
}

void fw_metrics_publish(struct neuron_device *nd)
{
	struct neuron_fw_metrics *fwm = &nd->fw_metrics;
	struct fw_metrics_liveness_track *live = &fwm->live;
	u64 now = ktime_get_ns();

	// a read without the counter (no valid layout, a reset, a skipped read) ends the streak
	if (!live->read)
		live->since_ns = 0;
	live->read = false;

	if (!live->since_ns)
		fwm->next.liveness = FW_METRICS_LIVENESS_UNKNOWN;
	else if (now - live->since_ns >= FW_METRICS_LIVENESS_TIMEOUT_MS * NSEC_PER_MSEC)
		fwm->next.liveness = FW_METRICS_LIVENESS_DEAD;
	else
		fwm->next.liveness = live->beat ? FW_METRICS_LIVENESS_ALIVE : FW_METRICS_LIVENESS_UNKNOWN;
	if (fwm->next.liveness != FW_METRICS_LIVENESS_ALIVE)
		memset(&fwm->next.present, 0, sizeof(fwm->next.present));

	spin_lock(&fwm->lock);
	fwm->published = fwm->next;
	fwm->published_ns = now;
	spin_unlock(&fwm->lock);

	memset(&fwm->next.present, 0, sizeof(fwm->next.present));
}

void fw_metrics_get(struct neuron_device *nd, struct fw_metrics_snapshot *out)
{
	struct neuron_fw_metrics *fwm = &nd->fw_metrics;
	u64 published_ns;

	spin_lock(&fwm->lock);
	*out = fwm->published;
	published_ns = fwm->published_ns;
	spin_unlock(&fwm->lock);

	// the metrics thread stops reading while the device isn't ready
	if (ktime_get_ns() - published_ns >= FW_METRICS_LIVENESS_TIMEOUT_MS * NSEC_PER_MSEC) {
		out->liveness = FW_METRICS_LIVENESS_UNKNOWN;
		memset(&out->present, 0, sizeof(out->present));
	}
}

