// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

/* Manages Neuron device's PCI configuration such as BAR access and MSI interrupt setup. */

#define pr_fmt(fmt) "%s:%s: " fmt, KBUILD_MODNAME, __func__

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/atomic.h>
#include <linux/version.h>
#include <linux/delay.h>
#include <linux/umh.h>

#include "neuron_ds.h"
#include "neuron_reg_access.h"
#include "neuron_metrics.h"
#include "neuron_dma.h"
#include "neuron_dhal.h"
#include "neuron_nq.h"
#include "neuron_pci.h"
#include "neuron_log.h"
#include "neuron_cdev.h"
#include "neuron_ham_throttle.h"


static struct pci_device_id neuron_pci_dev_ids[] = {
	{ PCI_DEVICE(AMZN_VENDOR_ID, TRN1_DEVICE_ID0) },
	{ PCI_DEVICE(AMZN_VENDOR_ID, INF2_DEVICE_ID0) },
	{ PCI_DEVICE(AMZN_VENDOR_ID, TRN2_DEVICE_ID0) },
	{ PCI_DEVICE(AMZN_VENDOR_ID, TRN3_DEVICE_ID0) },
	{ PCI_DEVICE(AMZN_VENDOR_ID, TRN3_DEVICE_ID1) },
	{
		0,
	},
};

#define EFA_V1_DEVICE_ID 0xEFA0
#define EFA_V2_DEVICE_ID 0xEFA1
#define EFA_V3_DEVICE_ID 0xEFA2
#define EFA_V4_DEVICE_ID 0xEFA3

static const struct pci_device_id neuron_efa_dev_ids[] = {
	{ PCI_DEVICE(AMZN_VENDOR_ID, EFA_V4_DEVICE_ID), .driver_data = NEURON_EFA_VERSION_V4 },
	{ PCI_DEVICE(AMZN_VENDOR_ID, EFA_V3_DEVICE_ID), .driver_data = NEURON_EFA_VERSION_V3 },
	{ PCI_DEVICE(AMZN_VENDOR_ID, EFA_V2_DEVICE_ID), .driver_data = NEURON_EFA_VERSION_V2 },
	{ PCI_DEVICE(AMZN_VENDOR_ID, EFA_V1_DEVICE_ID), .driver_data = NEURON_EFA_VERSION_V1 },
	{ 0, },
};

// some old kernels do not have pci_info defined.
#ifndef pci_info
#define pci_info(pdev, fmt, arg...) dev_info(&(pdev)->dev, fmt, ##arg)
#endif

int dup_helper_enable = 1;
module_param(dup_helper_enable, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(dup_helper_enable, "enable duplicate routing id unload helper");

int wc_enable = 1;
module_param(wc_enable, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(wc_enable, "enable write combining");

int dynamic_hbm_sizing = 0;
module_param(dynamic_hbm_sizing, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
MODULE_PARM_DESC(dynamic_hbm_sizing, "derive HBM size from the dram BAR size");

// number of devices managed
static atomic_t device_count = ATOMIC_INIT(0);

struct neuron_device *neuron_devices[MAX_NEURON_DEVICE_COUNT] = { 0 };
int total_neuron_devices = 0;

extern unsigned int nmetric_log_posts;

extern void ndmar_preinit(struct neuron_device *nd);

struct neuron_device *neuron_pci_get_device(u8 device_index)
{
	BUG_ON(device_index >= MAX_NEURON_DEVICE_COUNT);
	return neuron_devices[device_index];
}

static atomic_t dup_rid_cnt = ATOMIC_INIT(0); // count of duplicate routing IDs encountered
int neuron_pci_handle_dup_routing_id(void) {
	int  ret = -ENODEV;
	int  dup_cnt;
	char cmd[256];

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
	dup_cnt = atomic_fetch_add(1, &dup_rid_cnt);
#else
	dup_cnt = atomic_add_return(1, &dup_rid_cnt) - 1;
#endif

	// If this is the first dup encounted, unload the driver
	if ((dup_cnt == 0) && dup_helper_enable) {
		pr_err("scheduling unload of %s due to duplicate routing id\n", module_name(THIS_MODULE));

		int n = snprintf(cmd, sizeof(cmd), "sleep 10;/sbin/modprobe -r %s", module_name(THIS_MODULE));
		if (n >= sizeof(cmd)) {
			pr_err("unable to schedule driver unload cmd buffer len exceeded\n");
			return -EINVAL;
		}
		char *argv[] = 		  { "/bin/sh",
								"-c",
								cmd,
								NULL};
		static char *envp[] = { "HOME=/",
								"TERM=linux",
								"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
								NULL};

		ret = call_usermodehelper( argv[0], argv, envp, UMH_WAIT_EXEC);
		if (ret) {
			pr_err("unable to schedule driver unload. Error: %d\n", ret);
		}
	}

	return ret;
}

static int neuron_pci_device_init(struct neuron_device *nd)
{
	int i, ret;

	if (nd == NULL)
		return -1;

	// neuron devices are 64bit, so set dma mask to 64bit so that kernel can allocate memory from Normal zone
	ret = dma_set_mask(&nd->pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask(&nd->pdev->dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(&nd->pdev->dev, "No usable DMA configuration.\n");
			return ret;
		} else {
			dma_set_coherent_mask(&nd->pdev->dev, DMA_BIT_MASK(32));
			dev_err(&nd->pdev->dev, "Using 32bit DMA configuration.\n");
		}
	} else {
		dma_set_coherent_mask(&nd->pdev->dev, DMA_BIT_MASK(64));
	}

	ret = nr_create_thread(nd);
	if (ret)
		return ret;

	// Set the core init state to invalid
	nci_reset_state(nd);

	ndmar_preinit(nd);

	// Initialize the mc handle map
	ret = nmch_handle_init(nd);
	if (ret)
		goto fail_mch;

	// Initialize the device mpset
	memset(&nd->mpset, 0, sizeof(struct neuron_mempool_set));

	// Initialize the host portion in mpset
	ret = mpset_constructor(&nd->mpset, &(nd->pdev->dev), nd);
	if (ret)
		goto fail_mpset;

	// fw_io buffers are allocated from the mpset, and the reset below issues fw_io
	// requests that use them, so set up fw_io after mpset and before reset.
	nd->fw_io_ctx = fw_io_setup(nd);
	if (nd->fw_io_ctx == NULL) {
		pr_err("fw_io initialization failed");
		ret = -ENODEV;
		goto fail_fw_io;
	}

	ret = nnq_init_storage(nd);
	if (ret)
		goto fail_nq_mc;

	// Initialize CRWL struct
	for (i = 0; i < MAX_NC_PER_DEVICE; i++)
		mutex_init(&nd->crwl[i].lock);

	nd->supports_hbm_7200 = -1;

	ret = ncdev_create_device_node(nd);
	if (ret) {
		pci_info(nd->pdev, "create device node failed\n");
		goto fail_chardev;
	}

	ret = nr_start_ncs(nd, NEURON_NC_MAP_DEVICE, NEURON_RESET_REQUEST_ALL);
	if (ret)
		goto fail_start_ncs;

	return 0;

fail_start_ncs:
	ncdev_delete_device_node(nd);
fail_chardev:
	nnq_destroy_storage(nd);
fail_nq_mc:
	fw_io_destroy((struct fw_io_ctx *)nd->fw_io_ctx);
	nd->fw_io_ctx = NULL;
fail_fw_io:
	mpset_destructor(&nd->mpset);
fail_mpset:
	nmch_handle_cleanup(nd);
fail_mch:
	return ret;
}

static int neuron_pci_device_close(struct neuron_device *nd)
{
	int ret;

	ret = ncdev_delete_device_node(nd);
	if (ret) {
		pci_info(nd->pdev, "delete device node failed\n");
		return ret;
	}
	// disable NQ after disabling PCI device so that the device cant DMA anything after this
	nnq_destroy_all(nd);
	nnq_destroy_storage(nd);
	ndmar_close(nd);
	neuron_ds_destroy(&nd->datastore);

	// tear down fw_io before the mpset that backs its buffers
	if (nd->fw_io_ctx)
		fw_io_destroy((struct fw_io_ctx *)nd->fw_io_ctx);
	nd->fw_io_ctx = NULL;

	mpset_destructor(&nd->mpset);
	nmch_handle_cleanup(nd);

	mutex_destroy(&nd->secure_mode.lock);
	mutex_destroy(&nd->lock);
	return 0;
}

static enum neuron_efa_version neuron_pci_efa_version = NEURON_EFA_VERSION_NONE;

enum neuron_efa_version neuron_pci_get_efa_version(void)
{
	return neuron_pci_efa_version;
}

static void neuron_pci_probe_efa_version(void)
{
	const struct pci_device_id *id;
	struct pci_dev *pdev;

	if (neuron_pci_efa_version != NEURON_EFA_VERSION_NONE) {
		return;
	}

	for (id = neuron_efa_dev_ids; id->vendor; id++) {
		pdev = pci_get_device(id->vendor, id->device, NULL);
		if (pdev) {
			neuron_pci_efa_version = (enum neuron_efa_version)id->driver_data;
			pci_dev_put(pdev);
			return;
		}
	}
}

static void neuron_pci_set_device_architecture(struct neuron_device *nd)
{
	unsigned short device = nd->pdev->device;
	enum neuron_arch arch = NEURON_ARCH_INVALID;
	u8 revision;
	pci_read_config_byte(nd->pdev, PCI_REVISION_ID, &revision);

	switch(device) {
		case TRN1_DEVICE_ID0:
		case INF2_DEVICE_ID0:
			arch = NEURON_ARCH_V2;
			break;
		case TRN2_DEVICE_ID0:
			arch = NEURON_ARCH_V3;
			break;
		case TRN3_DEVICE_ID0:
		case TRN3_DEVICE_ID1:
			arch = NEURON_ARCH_V4;
			break;
		default:
			return;
	}
	narch_init(arch, revision);
}

static bool is_valid_bar(int bar) {
	return ((bar == ndhal->ndhal_pci.apb_bar) || (bar == ndhal->ndhal_pci.axi_bar) || (bar == ndhal->ndhal_pci.dram_bar));
}

/**
 * neuron_pci_reserve_bar() - Mark the PCI region associated with PCI BAR as being reserved
 *
 * @param dev: PCI device whose resources are to be reserved
 * @param bar: BAR to be reserved
 * @param res_name: Name to be associated with resource.
 * @return int: Returns 0 on success, otherwise failure
 */
static int neuron_pci_reserve_bar(struct pci_dev *dev, int bar, const char *res_name) {
	int ret;

	if (!is_valid_bar(bar)) {
		pci_info(dev, "invalid BAR%d\n", bar);
		goto err;
	}
	if (bar == BAR_UNUSED) {
		return 0;
	}

	ret = pci_request_region(dev, bar, res_name);
	if (ret) {
		pci_info(dev, "BAR %d: can't reserve %s\n", bar, res_name);
		goto err;
	}

	return 0;

err:
	// allow failure to map on dram bar, as some setups may not support it
	if (bar == ndhal->ndhal_pci.dram_bar) {
		return 0;
	} else {
		return -ENODEV;
	}
}

 /**
 * neuron_pci_set_npdev() - set BAR's physical addr, io addr, and size of neuron_pci_device
 *
 * @param dev: PCI device that owns the BAR
 * @param bar: BAR number
 * @param res_name: Name associated with resource
 * @param bar_pa: start physical address of BAR
 * @param bar_ioaddr: __iomem address to device BAR
 * @param bar_size: size of BAR
 * @return int: Returns 0 on success, otherwise failure
 */
static int neuron_pci_set_npdev(struct pci_dev *dev,
                            int bar,
                            const char *res_name,
                            phys_addr_t *bar_pa,
                            void __iomem **bar_ioaddr,
                            u64 *bar_size) {
	if (!is_valid_bar(bar)) {
		pci_info(dev, "invalid BAR%d\n", bar);
		return -ENODEV;
	}
	if (bar == BAR_UNUSED) {
		return 0;
	}

	if (pci_resource_len(dev, bar) == 0) {
		pci_info(dev, "BAR%d len is 0\n", bar);
		goto err;
	}

	*bar_pa = pci_resource_start(dev, bar);
	if (!(*bar_pa)) {
		pci_info(dev, "Can't get start address of BAR%d %s\n", bar, res_name);
		goto err;
	}
	*bar_size = pci_resource_len(dev, bar);

	if (bar == ndhal->ndhal_pci.dram_bar) {
		ndhal->ndhal_pci.dram_bar_size = *bar_size;
	}

	if (bar == ndhal->ndhal_pci.dram_bar && wc_enable) {
		*bar_ioaddr = pci_iomap_wc(dev, bar, pci_resource_len(dev, bar));
	}
	else {
		*bar_ioaddr = pci_iomap(dev, bar, pci_resource_len(dev, bar));
	}

	return 0;

err:
	// allow failure to map on dram bar, as some setups may not support it
	if (bar == ndhal->ndhal_pci.dram_bar) {
		*bar_pa = 0;
		*bar_size = 0;
		*bar_ioaddr = NULL;
		return 0;
	} else {
		return -ENODEV;
	}
}

/**
 * neuron_pci_release_bar() - Release a PCI BAR
 *
 * @param dev: PCI device whose resources were previously reserved by pci_request_region()
 * @param bar: BAR to be reserved
 *
 */
static int neuron_pci_release_bar(struct pci_dev *dev, int bar) {
	if (!is_valid_bar(bar)) {
		pci_info(dev, "invalid BAR%d\n", bar);
		return -ENODEV;
	}
	if (bar == BAR_UNUSED) {
		return 0;
	}

	pci_release_region(dev, bar);
	return 0;
}

static int neuron_pci_probe(struct pci_dev *dev, const struct pci_device_id *id)
{
	int ret = 0;
	struct neuron_device *nd;

	nd = kvzalloc(sizeof(struct neuron_device), GFP_KERNEL);
	if (nd == NULL) {
		pci_info(dev, "Can't allocate memory for neuron_device\n");
		goto fail_alloc_nd_mem;
	}
	mutex_init(&nd->lock);
	mutex_init(&nd->secure_mode.lock);
	fw_metrics_init(nd);

    nmetric_init_driver_metrics(nd);

	if (neuron_log_init(nd)) {
		pci_warn(dev, "Warning: Can't allocate memory for neuron log\n");
	}

	nd->pdev = dev;
	pci_set_drvdata(dev, nd);

	ret = pci_enable_device(dev);
	if (ret) {
		pci_info(dev, "Can't enable the device\n");
		goto fail_enable;
	}

	pci_set_master(dev);

	// set the architecture
	neuron_pci_set_device_architecture(nd);

	ret = neuron_dhal_init(dev->device);
	if (ret) {
		pci_info(dev, "Failed to init neuron_dhal\n");
		goto fail_dhal_init;
	}

	neuron_pci_probe_efa_version();

	// map apb bar
	ret = neuron_pci_reserve_bar(dev, ndhal->ndhal_pci.apb_bar, "APB");
	if (ret) {
		goto fail_bar0_map;
	}
	ret = neuron_pci_set_npdev(dev, ndhal->ndhal_pci.apb_bar, "APB", &nd->npdev.bar0_pa, &nd->npdev.bar0, &nd->npdev.bar0_size);
	if (ret) {
		goto fail_bar0_resource;
	}

	// map bar2
	ret = neuron_pci_reserve_bar(dev,  ndhal->ndhal_pci.axi_bar, "AXI");
	if (ret) {
		goto fail_bar2_map;
	}
	ret = neuron_pci_set_npdev(dev, ndhal->ndhal_pci.axi_bar, "AXI", &nd->npdev.bar2_pa, &nd->npdev.bar2, &nd->npdev.bar2_size);
	if (ret) {
		goto fail_bar2_resource;
	}

	// map bar4
	ret = neuron_pci_reserve_bar(dev, ndhal->ndhal_pci.dram_bar, "BAR4");
	if (ret) {
		goto fail_bar4_map;
	}
	ret = neuron_pci_set_npdev(dev, ndhal->ndhal_pci.dram_bar, "BAR4", &nd->npdev.bar4_pa, &nd->npdev.bar4, &nd->npdev.bar4_size);
	if (ret) {
		goto fail_bar4_resource;
	}

	ret = ndhal->ndhal_pci.neuron_pci_init(nd);
	if (ret) {
		goto fail_bar4_resource;
	}


#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
	nd->device_index = atomic_fetch_add(1, &device_count);
#else
	nd->device_index = atomic_add_return(1, &device_count) - 1;
#endif
	ret = ndhal->ndhal_pci.neuron_pci_get_device_id(nd, dev); // get device id from the device for V2
	if (ret)
		goto fail_bar4_resource;

	// before neuron_pci_device_init() creates the sysfs nodes that read the stats
	npower_init_stats(nd);

	ret = neuron_pci_device_init(nd);
	if (ret)
		goto fail_bar4_resource;

	// initialize datastore
	ret = neuron_ds_init(&nd->datastore, nd);
	if (ret)
		goto fail_nds_resource;

	ret = mc_alloc_align(nd, MC_LIFESPAN_DEVICE, NDMA_QUEUE_DUMMY_RING_SIZE, 0, MEM_LOC_HOST, 0, 0, NEURON_MEMALLOC_TYPE_NCDEV_HOST,
		       &nd->ndma_q_dummy_mc);
	if (ret)
		goto fail_nds_resource;

	// allocate memset mc (if datastore succeeded)
	ret = mc_alloc_align(nd, MC_LIFESPAN_DEVICE, MEMSET_HOST_BUF_SIZE, 0, MEM_LOC_HOST, 0, 0, NEURON_MEMALLOC_TYPE_NCDEV_HOST,
		       &nd->memset_mc);
	if (ret)
		goto fail_memset_mc;

	if (nmetric_log_posts != 0) {
		// initialize metric aggregation and posting
		ret = nmetric_init(nd);
		if (ret)
			goto fail_nmetric_resource;
	 }

	mutex_init(&nd->memset_lock);

	BUG_ON(neuron_devices[nd->device_index] != NULL);
	neuron_devices[nd->device_index] = nd;

	return 0;

fail_nmetric_resource:
	nmetric_stop_thread(nd);
	mc_free(&nd->memset_mc);
fail_memset_mc:
	mc_free(&nd->ndma_q_dummy_mc);
fail_nds_resource:
	neuron_ds_destroy(&nd->datastore);
fail_bar4_resource:
	neuron_pci_release_bar(dev, ndhal->ndhal_pci.dram_bar);
fail_bar4_map:
fail_bar2_resource:
	neuron_pci_release_bar(dev, ndhal->ndhal_pci.axi_bar);
fail_bar2_map:
fail_bar0_resource:
	neuron_pci_release_bar(dev, ndhal->ndhal_pci.apb_bar);
fail_bar0_map:
	pci_disable_device(dev);
fail_dhal_init:
fail_enable:
	mutex_destroy(&nd->secure_mode.lock);
	mutex_destroy(&nd->lock);
	neuron_log_destroy( nd);
	kvfree(nd);
fail_alloc_nd_mem:
	pci_set_drvdata(dev, NULL);
	return ret;
}

static void neuron_pci_remove(struct pci_dev *dev)
{
	struct neuron_device *nd;

	nd = pci_get_drvdata(dev);
	if (nd == NULL)
		return;

	nr_stop_thread(nd);

	neuron_ham_throttle_destroy(nd);

	nmetric_stop_thread(nd);

    ndhal->ndhal_ext_cleanup();

	neuron_pci_release_bar(dev, ndhal->ndhal_pci.apb_bar);

	neuron_pci_release_bar(dev, ndhal->ndhal_pci.axi_bar);

	neuron_pci_release_bar(dev, ndhal->ndhal_pci.dram_bar);

	pci_disable_device(dev);

	neuron_pci_device_close(nd);

	if (nd->npdev.bar0) {
		pci_iounmap(dev, nd->npdev.bar0);
	}
	if (nd->npdev.bar2) {
		pci_iounmap(dev, nd->npdev.bar2);
	}
	if (nd->npdev.bar4) {
		pci_iounmap(dev, nd->npdev.bar4);
	}

	neuron_log_destroy(nd);

	kvfree(nd);
}

static struct pci_driver neuron_pci_driver = {
	.name = "neuron-driver",
	.id_table = neuron_pci_dev_ids,
	.probe = neuron_pci_probe,
	.remove = neuron_pci_remove,
};

int neuron_pci_module_init(void)
{
	int ret;

	ret = pci_register_driver(&neuron_pci_driver);
	if (ret != 0) {
		pr_err("Failed to register neuron inf driver %d\n", ret);
		return ret;
	}
	total_neuron_devices = atomic_read(&device_count);
	return 0;
}

void neuron_pci_module_exit(void)
{
	neuron_dhal_cleanup();
	pci_unregister_driver(&neuron_pci_driver);
	neuron_dhal_free();
}

