// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

#ifndef NEURON_DEVICE_H
#define NEURON_DEVICE_H

// Maximum neuron devices supported on a system.
#define MAX_NEURON_DEVICE_COUNT 64
#define MAX_NC_PER_DEVICE 8
#define MAX_TS_PER_DEVICE 16

#include "neuron_arch.h"
#include "neuron_mempool.h"
#include "neuron_mc_handle.h"
#include "neuron_ring.h"
#include "neuron_core.h"
#include "neuron_reset.h"
#include "neuron_cinit.h"
#include "neuron_crwl.h"
#include "neuron_pid.h"
#include "neuron_ioctl.h"
#include "neuron_ds.h"
#include "neuron_metrics.h"
#include "neuron_sysfs_metrics.h"
#include "neuron_log.h"
#include "neuron_power.h"
#include "neuron_ham_throttle.h"
#include "neuron_fw_io.h"
#include "neuron_fw_layout.h"
#include "neuron_fw_metrics.h"

#ifndef static_assert
#define static_assert(expr, ...)
#endif

/* Vendor / Device ID for all devices supported by the driver */
#define AMZN_VENDOR_ID  0x1D0F
#define INF2_DEVICE_ID0 0x7264
#define TRN1_DEVICE_ID0 0x7164
#define TRN2_DEVICE_ID0 0x7364
#define TRN3_DEVICE_ID0 0x7564
#define TRN3_DEVICE_ID1 0x7565

// Global host memory buf size used for memset the device memory
#define MEMSET_HOST_BUF_SIZE MAX_DMA_DESC_SIZE // guessed optimal DMA transfer and PCIe TLP size.

// PCI BAR addresses on switched fabrics
#define NEURON_MAX_BAR_QUERY_TYPES 2

struct neuron_pci_device {
	phys_addr_t bar0_pa;
	void __iomem *bar0;
	u64 bar0_size;
	phys_addr_t bar2_pa;
	void __iomem *bar2;
	u64 bar2_size;
	phys_addr_t bar4_pa;
	void __iomem *bar4;
	u64 bar4_size;
};

enum neuron_device_state {
	NEURON_DEVICE_STATE_RESET = 0,
	NEURON_DEVICE_STATE_READY = 1,
	NEURON_DEVICE_STATE_INVALID = 2
};

struct neuron_hbm_scrub_ctx {
	struct mem_chunk *rx_mc[NUM_DMA_ENG_PER_DEVICE];
	struct mem_chunk *tx_mc[NUM_DMA_ENG_PER_DEVICE];
	struct mem_chunk *completion_marker_buf[MAX_NUM_HBMS]; // one memchunk shared by all DMA engines for an HBM to reduce internal fragmentation
	struct mem_chunk *hostbuf_mc[NUM_DMA_ENG_PER_DEVICE];
};

struct neuron_device_bar_info {
	bool cached;
	u8 count;
	struct fw_io_bar_entry bars[NEURON_MAX_SWITCH_BARS];
};

/**
 * struct neuron_ham_throttle - per-device periodic HAM throttle state.
 *
 * @periodic_mc: slot-9 notification-queue host buffer per NC (allocated once,
 *               reused across resets).
 * @agg_count: number of most-recent entries a sysfs read aggregates, per NC.
 *             0 is treated as 1 (report only the latest entry).
 */
struct neuron_ham_throttle {
	struct mem_chunk *periodic_mc[MAX_NC_PER_DEVICE];
	u32 agg_count[MAX_NC_PER_DEVICE];
};

/**
 * struct neuron_secure_mode - per-device Secure Neuron state.
 *
 * @lock: serializes programming of the host iATU regions.
 * @enabled: set once the host iATU regions have been programmed (see
 *           NEURON_IOCTL_SET_HOST_IATU_REGIONS), or when post-reset config finds
 *           them already programmed in firmware. Switches H2T transfers to
 *           buffered io. Only ever set to true, so post-reset config writes it
 *           without @lock; read locklessly by the dma path via READ_ONCE().
 * @num_entries: number of valid entries in @entries. 0 while @enabled if the
 *               regions were found already programmed, until the next
 *               successful NEURON_IOCTL_SET_HOST_IATU_REGIONS.
 * @entries: the iATU regions that were programmed, kept so later calls can be
 *           checked against them.
 */
struct neuron_secure_mode {
	struct mutex lock;
	bool enabled;
	u8 num_entries;
	struct fw_io_iatu_entry entries[NEURON_IOCTL_MAX_IATU_ENTRIES];
};

struct neuron_device {
	struct pci_dev *pdev;
	int device_index;
	volatile enum neuron_device_state device_state; // current state of this device
	struct mutex lock; // serialize neuron_device access when device-wide exclusion is needed

	// all the processes that are opened this device
	struct neuron_attached_process attached_processes[NEURON_MAX_PROCESS_PER_DEVICE];

	void *ncdev; // chardev created for this devices

	struct neuron_pci_device npdev;

	bool dmar_init_done[MAX_NC_PER_DEVICE];
	struct ndma_eng ndma_engine[NUM_DMA_ENG_PER_DEVICE];
	// DMA engine of each h2t queue an nc allocated, -1 if none. A queue can be allocated on any top level
	// engine, so this is what maps an nc's qid to its ring. qids are kept unique per nc across engines.
	s16 h2t_queue_eng_id[MAX_NC_PER_DEVICE][DMA_MAX_Q_MAX];
	struct mutex h2t_queue_lock; // serializes h2t queue allocation and release

	// held for operations that disrupt H2D DMA engines - reset, host link iATU programming,
	// an h2t queue allocation on another nc's engine waits for it. Taken before h2t_queue_lock.
	struct mutex h2t_reset_lock;

	struct mem_chunk *ndma_q_dummy_mc; // when any DMA queue is reset, it would set to point to this mc

	void *fw_io_ctx;

	// firmware's misc ram version, read when the driver reports its own, 0 until read.
	// volatile: written by the metrics thread
	volatile u32 fw_misc_ram_version;
	// whether firmware acked min(firmware's, driver's) misc ram version. volatile: written by the metrics thread
	volatile bool misc_ram_version_acked;
	// set by a device reset, cleared when the metrics thread reports the version again
	volatile bool misc_ram_version_stale;
	struct neuron_secure_mode secure_mode;

	struct neuron_mempool_set mpset;

	// memory chunk allocated for notification queue in each neuron core.
	struct mem_chunk **nq_mc[MAX_NC_PER_DEVICE];
	// memory chunk allocated for notification queue in each TOP_SP.
	struct mem_chunk **ts_nq_mc[MAX_TS_PER_DEVICE];
	// memory chunks allocated for notification queues on each H2D DMA engine,
	// indexed by the dhal-provided dense H2D index (see ndhal_ndmar.h2d_eng_index).
	struct mem_chunk *h2d_nq_mc[NUM_H2D_DMA_PER_DEVICE];

	// memory chunk for setting device mem
	struct mem_chunk *memset_mc;
	struct mutex memset_lock;

	// memory chunk handle map
	struct neuron_mc_handle_map nmch;

	struct neuron_datastore datastore; // neuron datastore

	struct neuron_metrics metrics; // aggregated metrics

	struct neuron_fw_layout fw_layout; // reader for the firmware HBM layout

	struct neuron_fw_metrics fw_metrics; // metrics decoded from the firmware HBM layout

	struct neuron_power power; // stats about device power utilization

	struct neuron_ham_throttle ham_throttle; // periodic HAM throttle NQ state

	struct neuron_crwl crwl[MAX_NC_PER_DEVICE]; // cooperative rw lock per NC.

	struct neuron_reset nr; // neuron reset thread's data

	struct neuron_cinit nci[MAX_NC_PER_DEVICE]; // neuron

	u64 nc_model_started_count[MAX_NC_PER_DEVICE]; // number of times the NCs has started model

	struct nsysfsmetric_metrics sysfs_metrics;

	struct neuron_log_obj log_obj; // logging object

	struct neuron_hbm_scrub_ctx hbm_scrub_ctx;

	struct neuron_device_bar_info bar_info[NEURON_MAX_BAR_QUERY_TYPES];

	// volatile to prevent compiler optimizations since accessed by different threads
	// Indicates whether any performance profile with 7200 Mhz HBM is supported by this device
	volatile int supports_hbm_7200;

	// volatile to prevent compiler optimizations since accessed by different threads
	// This is the true value per-device, instead of the global one in ndhal_perf used only for metrics
	volatile int current_perf_profile;

	// DMA completion thread for async IO
	struct ndma_h2d_dma_cmpltn_thread dma_cmpltn_thread;
};

#endif

