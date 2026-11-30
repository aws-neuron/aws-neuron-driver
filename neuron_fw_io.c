// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright 2020, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

/* Neuron devices supports a communication protocol(FWIO) between software and hardware.
 * The protocol works by providing a queue where software posts requests and hardware responds in
 * another queue. The messages exchanged in this queues are struct fw_io_request and struct fw_io_response.
 * Sequence number and CRC are used to make sure the the communication is reliable.
 *
 * Post Metric (write statistics to CloudWatch) is the only request still sent this way. Newer
 * commands go through misc ram instead, see fw_io_execute_request_new().
 */

#define pr_fmt(fmt) "%s:%s: " fmt, KBUILD_MODNAME, __func__

#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/fault-inject.h>

#include "neuron_reg_access.h"
#include "neuron_device.h"
#include "neuron_arch.h"
#include "neuron_fw_io.h"
#include "neuron_dhal.h"

#ifdef CONFIG_FAULT_INJECTION
DECLARE_FAULT_ATTR(neuron_fail_fwio_post_metric);
#endif

int fw_io_ecc_read(void *bar0, uint64_t ecc_offset, uint32_t *ecc_err_count)
{
	if (ecc_offset != FW_IO_REG_SRAM_ECC_OFFSET &&
		ecc_offset != FW_IO_REG_HBM0_ECC_OFFSET &&
		ecc_offset != FW_IO_REG_HBM1_ECC_OFFSET &&
		ecc_offset != FW_IO_REG_HBM2_ECC_OFFSET &&
		ecc_offset != FW_IO_REG_HBM3_ECC_OFFSET) {
		pr_err("wrong ecc offset is given\n");
		return -EINVAL;
	}

	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + ecc_offset;
	int ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, ecc_err_count, 1, true);
	if (ret) {
		pr_err("failed to get ecc error count from the device for ecc_offset=%llu\n", ecc_offset);
		return -EIO;
	}

	return 0;
}

int fw_io_misc_ram_reg_read(void *bar0, u64 offset, u32 *val, bool log_error)
{
	if (offset % 4 != 0) {
		pr_err("invalid misc ram offset, needs to be 4 byte aligned\n");
		return -EPROTO;
	}
	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + offset;
	int ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, val, 1, true);
	// 0xdeadbeef: misc ram unreadable. All ones: read error response (e.g. AXI SLVERR)
	if (ret || *val == 0xdeadbeef || *val == 0xffffffff) {
		if (log_error) {
			pr_err("failed to read misc ram reg at offset 0x%llx\n", offset);
		}
		return -EIO;
	}
	return 0;
}

int fw_io_hbm_uecc_repair_state_read(void *bar0, uint32_t *hbm_repair_state)
{
	int ret;
	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_HBM_REPAIR_STATE_OFFSET;

	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, hbm_repair_state, 1, true);
	if (ret) {
		pr_err("failed to get hbm reapirable state\n");
		return -EIO;
	}
	/*
	 *  HBM Repair State Bitfield notes:
	 *      2 bits to represent the state of hbm repair
	 *      0x0 means no pending repair
	 *      0x1 means pending repair
	 *      0x2 means repair failure
	 */
	*hbm_repair_state = *hbm_repair_state & 0x3;
	return 0;
}

int fw_io_serial_number_read(void *bar0, uint64_t *serial_number)
{
	int ret = 0;

	uint32_t serial_number_lo = 0;
	void *addr_lo = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_SERIAL_NUMBER_LO_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr_lo, &serial_number_lo, 1, true);
	if (ret) {
		pr_err("failed to get the lower 32 bits of the serial number from the device\n");
		return -EIO;
	}

	uint32_t serial_number_hi = 0;
	void *addr_hi = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_SERIAL_NUMBER_HI_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr_hi, &serial_number_hi, 1, true);
	if (ret) {
		pr_err("failed to get the higher 32 bits of the serial number from the device\n");
		return -EIO;
	}

	*serial_number = ((uint64_t)serial_number_hi << 32) | serial_number_lo;

	return ret;
}

int fw_io_device_power_read(void *bar0, u32 *power, unsigned die)
{
	if (die >= ndhal->ndhal_address_map.dice_per_device) {
		pr_err("die %u is out of range\n", die);
		return -EINVAL;
	}

    // Read power utilization from MiscRAM.  The power utilization for each die are set up in contiguous 32 bit
    // miscram registers, so we can treat it like an array of uint32s for our purposes.
    // The caller logs, rate limited.
	return fw_io_misc_ram_reg_read(bar0, FW_IO_REG_POWER_UTIL_D0_OFFSET + 4 * die, power, false);
}

int fw_io_api_version_read(void * bar0, u32 *version)
{
	int ret;

	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_API_VERSION_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, version, 1, true);
	if (ret) {
		pr_err("failed to get api version from the device, ret = %d\n", ret);
	}

	return ret;
}

int fw_io_fw_build_read(void *bar0, u32 *fw_build)
{
	int ret;

	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_FW_BUILD_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, fw_build, 1, true);
	if (ret) {
		pr_err("failed to get fw build from the device, ret = %d\n", ret);
	}

	return ret;
}

int fw_io_server_info_read(void *bar0, int *server_id, int * rack_id)
{
	int ret;
	uint32_t server_info;

	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_SERVER_RACK_ID_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, &server_info, 1, true);
	if (ret) {
		pr_err("failed to get server info from the device, ret = %d\n", ret);
		return -EIO;
	}

	if (server_id != NULL) {
		*server_id = _REG_SERVERINFO_SVALID(server_info) ? _REG_SERVERINFO_SERVER(server_info) : -1;
	}
	if (rack_id != NULL) {
		*rack_id =  _REG_SERVERINFO_RVALID(server_info) ? _REG_SERVERINFO_RACK(server_info) : -1;
	}
	return 0;
}

int fw_io_reservation_id_read(void *bar0, uint64_t *reservation_id)
{
	int ret;
	uint32_t reservation_id_lo;
	uint32_t reservation_id_hi;
	void *addr;

	addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESERVATION_ID_LO;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, &reservation_id_lo, 1, true);
	if (ret) {
		pr_err("failed to get the lower 32 bits of the reservation id from the device\n");
		return -EIO;
	}
	addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESERVATION_ID_HI;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, &reservation_id_hi, 1, true);
	if (ret) {
		pr_err("failed to get the upper 32 bits of the reservation id from the device\n");
		return -EIO;
	}
	
	*reservation_id = ((uint64_t)reservation_id_hi << 32) | reservation_id_lo;
	return 0;
}

int fw_io_instance_partition_sz_read(void *bar0, int *instance_sz, int *partition_sz)
{
	int ret;
	uint32_t instance_partition_sz;

	void *addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_INSTANCE_PARTITION_SZ_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array(&addr, &instance_partition_sz, 1, true);
	if (ret) {
		pr_err("failed to get instance/partition size info from the device, ret = %d\n", ret);
		return -EIO;
	}

	if (instance_sz != NULL) {
		*instance_sz = _REG_INSTPARTSZ_INST(instance_partition_sz);
	}
	if (partition_sz != NULL) {
		*partition_sz = _REG_INSTPARTSZ_VAL(instance_partition_sz) ? _REG_INSTPARTSZ_PART(instance_partition_sz) : -1;
	}

	return 0;
}

int fw_io_device_id_read(void *bar0, u32 *device_id)
{
	void * addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_DEVICE_ID_OFFSET;
	return fw_io_read_csr_array_direct(&addr, device_id, 1, false);
}

/** Set base address of request and response queues.
 */
static int fw_io_init(void __iomem *bar0, u64 request_addr, u64 response_addr)
{
	reg_write32(bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_REQUEST_BASE_ADDR_LOW_OFFSET,
		    UINT64_LOW(request_addr));
	reg_write32(bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_REQUEST_BASE_ADDR_HIG_OFFSET,
		    UINT64_HIGH(request_addr));
	reg_write32(bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESPONSE_BASE_ADDR_LOW_OFFSET,
		    UINT64_LOW(response_addr));
	reg_write32(bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESPONSE_BASE_ADDR_HIGH_OFFSET,
		    UINT64_HIGH(response_addr));
	return 0;
}

/** Trigger doorbell so that FWIO request can be processed.
 */
static void fw_io_trigger(void __iomem *bar0)
{
	reg_write32(bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_TRIGGER_INT_NOSEC_OFFSET, 1);
}

static const u32 crc32c_table[256] = {
	0x00000000, 0xf26b8303, 0xe13b70f7, 0x1350f3f4, 0xc79a971f, 0x35f1141c, 0x26a1e7e8,
	0xd4ca64eb, 0x8ad958cf, 0x78b2dbcc, 0x6be22838, 0x9989ab3b, 0x4d43cfd0, 0xbf284cd3,
	0xac78bf27, 0x5e133c24, 0x105ec76f, 0xe235446c, 0xf165b798, 0x030e349b, 0xd7c45070,
	0x25afd373, 0x36ff2087, 0xc494a384, 0x9a879fa0, 0x68ec1ca3, 0x7bbcef57, 0x89d76c54,
	0x5d1d08bf, 0xaf768bbc, 0xbc267848, 0x4e4dfb4b, 0x20bd8ede, 0xd2d60ddd, 0xc186fe29,
	0x33ed7d2a, 0xe72719c1, 0x154c9ac2, 0x061c6936, 0xf477ea35, 0xaa64d611, 0x580f5512,
	0x4b5fa6e6, 0xb93425e5, 0x6dfe410e, 0x9f95c20d, 0x8cc531f9, 0x7eaeb2fa, 0x30e349b1,
	0xc288cab2, 0xd1d83946, 0x23b3ba45, 0xf779deae, 0x05125dad, 0x1642ae59, 0xe4292d5a,
	0xba3a117e, 0x4851927d, 0x5b016189, 0xa96ae28a, 0x7da08661, 0x8fcb0562, 0x9c9bf696,
	0x6ef07595, 0x417b1dbc, 0xb3109ebf, 0xa0406d4b, 0x522bee48, 0x86e18aa3, 0x748a09a0,
	0x67dafa54, 0x95b17957, 0xcba24573, 0x39c9c670, 0x2a993584, 0xd8f2b687, 0x0c38d26c,
	0xfe53516f, 0xed03a29b, 0x1f682198, 0x5125dad3, 0xa34e59d0, 0xb01eaa24, 0x42752927,
	0x96bf4dcc, 0x64d4cecf, 0x77843d3b, 0x85efbe38, 0xdbfc821c, 0x2997011f, 0x3ac7f2eb,
	0xc8ac71e8, 0x1c661503, 0xee0d9600, 0xfd5d65f4, 0x0f36e6f7, 0x61c69362, 0x93ad1061,
	0x80fde395, 0x72966096, 0xa65c047d, 0x5437877e, 0x4767748a, 0xb50cf789, 0xeb1fcbad,
	0x197448ae, 0x0a24bb5a, 0xf84f3859, 0x2c855cb2, 0xdeeedfb1, 0xcdbe2c45, 0x3fd5af46,
	0x7198540d, 0x83f3d70e, 0x90a324fa, 0x62c8a7f9, 0xb602c312, 0x44694011, 0x5739b3e5,
	0xa55230e6, 0xfb410cc2, 0x092a8fc1, 0x1a7a7c35, 0xe811ff36, 0x3cdb9bdd, 0xceb018de,
	0xdde0eb2a, 0x2f8b6829, 0x82f63b78, 0x709db87b, 0x63cd4b8f, 0x91a6c88c, 0x456cac67,
	0xb7072f64, 0xa457dc90, 0x563c5f93, 0x082f63b7, 0xfa44e0b4, 0xe9141340, 0x1b7f9043,
	0xcfb5f4a8, 0x3dde77ab, 0x2e8e845f, 0xdce5075c, 0x92a8fc17, 0x60c37f14, 0x73938ce0,
	0x81f80fe3, 0x55326b08, 0xa759e80b, 0xb4091bff, 0x466298fc, 0x1871a4d8, 0xea1a27db,
	0xf94ad42f, 0x0b21572c, 0xdfeb33c7, 0x2d80b0c4, 0x3ed04330, 0xccbbc033, 0xa24bb5a6,
	0x502036a5, 0x4370c551, 0xb11b4652, 0x65d122b9, 0x97baa1ba, 0x84ea524e, 0x7681d14d,
	0x2892ed69, 0xdaf96e6a, 0xc9a99d9e, 0x3bc21e9d, 0xef087a76, 0x1d63f975, 0x0e330a81,
	0xfc588982, 0xb21572c9, 0x407ef1ca, 0x532e023e, 0xa145813d, 0x758fe5d6, 0x87e466d5,
	0x94b49521, 0x66df1622, 0x38cc2a06, 0xcaa7a905, 0xd9f75af1, 0x2b9cd9f2, 0xff56bd19,
	0x0d3d3e1a, 0x1e6dcdee, 0xec064eed, 0xc38d26c4, 0x31e6a5c7, 0x22b65633, 0xd0ddd530,
	0x0417b1db, 0xf67c32d8, 0xe52cc12c, 0x1747422f, 0x49547e0b, 0xbb3ffd08, 0xa86f0efc,
	0x5a048dff, 0x8ecee914, 0x7ca56a17, 0x6ff599e3, 0x9d9e1ae0, 0xd3d3e1ab, 0x21b862a8,
	0x32e8915c, 0xc083125f, 0x144976b4, 0xe622f5b7, 0xf5720643, 0x07198540, 0x590ab964,
	0xab613a67, 0xb831c993, 0x4a5a4a90, 0x9e902e7b, 0x6cfbad78, 0x7fab5e8c, 0x8dc0dd8f,
	0xe330a81a, 0x115b2b19, 0x020bd8ed, 0xf0605bee, 0x24aa3f05, 0xd6c1bc06, 0xc5914ff2,
	0x37faccf1, 0x69e9f0d5, 0x9b8273d6, 0x88d28022, 0x7ab90321, 0xae7367ca, 0x5c18e4c9,
	0x4f48173d, 0xbd23943e, 0xf36e6f75, 0x0105ec76, 0x12551f82, 0xe03e9c81, 0x34f4f86a,
	0xc69f7b69, 0xd5cf889d, 0x27a40b9e, 0x79b737ba, 0x8bdcb4b9, 0x988c474d, 0x6ae7c44e,
	0xbe2da0a5, 0x4c4623a6, 0x5f16d052, 0xad7d5351,
};

static void dx_crc32c_add(const u8 *data, size_t len, u32 *csum)
{
	size_t i;

	for (i = 0; i < len; i++) {
		*csum = (*csum >> 8) ^ crc32c_table[(*csum ^ data[i]) & 0xff];
	}
}

// Note: fw_io_cmd_timeout_tbl is only used in fw_io_execute_request_new().
// The timeouts only apply to cmd 3-5 as cmd 1-2 are still using legacy framework.
// In the future when switching cmd 1-2 to new framework, will likely need to
// bump timeout to 10s as fimrware side request can complete ranging from 100ms to 7s.
static const u32 fw_io_cmd_timeout_tbl[FW_IO_CMD_MAX] = {
	0,                   // cmd 0
	(1000 * 1000 * 1),   // cmd 1 (FW_IO_CMD_READ)
	(1000 * 1000 * 1),   // cmd 2 (FW_IO_CMD_POST_TO_CW)
	(1000 * 1000 * 90),  // cmd 3 (FW_IO_CMD_SET_POWER_PROFILE)
	(1000 * 1000 * 15),   // cmd 4 (FW_IO_CMD_GET_DATA)
	(1000 * 1000 * 60),   // cmd 5 (FW_IO_CMD_SET_FEATURE)
	0,   // cmd 6 (currently unimplemented in Driver)
	(1000 * 1000 * 20),   // cmd 7 (FW_IO_CMD_SET_PCIE_PROFILE)
	(1000 * 1000 * 20),  // cmd 8 (FW_IO_CMD_SET_MAX_VERSION)
	(1000 * 1000 * 20),   // cmd 9 (FW_IO_CMD_SET_HOST_IATU_REGIONS)
};

static const u32 fw_io_cmd_retry_tbl[FW_IO_CMD_MAX] = {
	0,   // cmd 0
	15,  // cmd 1 (FW_IO_CMD_READ)
	15,  // cmd 2 (FW_IO_CMD_POST_TO_CW)
	3,   // cmd 3 (FW_IO_CMD_SET_POWER_PROFILE)
	3,   // cmd 4 (FW_IO_CMD_GET_DATA)
	3,   // cmd 5 (FW_IO_CMD_SET_FEATURE)
	0,   // cmd 6 (currently unimplemented in Driver)
	3,   // cmd 7 (FW_IO_CMD_SET_PCIE_PROFILE)
	1,   // cmd 8 (FW_IO_CMD_SET_MAX_VERSION)
	3,   // cmd 9 (FW_IO_CMD_SET_HOST_IATU_REGIONS)
};

static u32 crc32c(const u8 *hdr, const u8 *data, size_t len) 
{
	u32 csum = 0xffffffff;
	if (hdr != NULL)
		dx_crc32c_add(hdr, 8, &csum);
	dx_crc32c_add(data, len, &csum);
	return csum ^ 0xffffffff;
}

int fw_io_execute_request(struct fw_io_ctx *ctx, u8 command_id, const u8 *req, u32 req_size,
			  u8 *resp, u32 resp_size)
{
	int ret;
	const u32 max_req_size = ctx->request_response_size - sizeof(struct fw_io_request);
	const u32 max_resp_size = ctx->request_response_size - sizeof(struct fw_io_response);
	u8 resp_seq;
	if (req_size > max_req_size) {
		pr_err("invalid request size: %u, max: %u\n", req_size, max_req_size);
		return -EINVAL;
	}
	if (resp_size > max_resp_size) {
		pr_err("invalid response size: %u, max: %u\n", resp_size, max_resp_size);
		return -EINVAL;
	}

	// HACK: Skip mutex lock for POST_TO_CW commands as fw_io_post_metric() already holds the lock
	// TODO: Remove this hack implementation when legacy API is deprecated
	if (command_id != FW_IO_CMD_POST_TO_CW) {
		mutex_lock(&ctx->lock);
	}

	int i;
	for (i=0; i < FW_IO_RD_RETRY; i++){

		fw_io_init(ctx->bar0, ctx->request_addr, ctx->response_addr);
		if (++ctx->next_seq_num == 0)
			ctx->next_seq_num = 1;

		memcpy(ctx->request->data, req, req_size);
		ctx->request->request_hdr.hdr.sequence_number = ctx->next_seq_num;
		ctx->request->request_hdr.hdr.command_id = command_id;
		ctx->request->request_hdr.hdr.size = req_size + sizeof(struct fw_io_request);
		ctx->request->request_hdr.hdr.crc32 = 0;
		ctx->request->request_hdr.hdr.crc32 = crc32c((const u8 *)&ctx->request->request_hdr, ctx->request->data, ctx->request->request_hdr.hdr.size - sizeof(ctx->request->request_hdr.hdr));
		// make sure the sequence number we will wait on is not the same
		ctx->response->response_hdr.hdr.sequence_number = 0;
		dma_rmb();
		fw_io_trigger(ctx->bar0);
		// now wait for resp->seq == req->seq which indicates that request has been completed and
		// we have a response
		ktime_t start_time = ktime_get();

		volatile u8 *fwio_seq = (volatile u8 *)&ctx->response->response_hdr.hdr.sequence_number;

		do {
			resp_seq = READ_ONCE(*fwio_seq);
			if (resp_seq == ctx->next_seq_num)
				break;
			msleep(1);
		} while ( ktime_to_us(ktime_sub(ktime_get(), start_time)) < FW_IO_RD_TIMEOUT);

		ret = -1;
		if (resp_seq != ctx->next_seq_num) {
			if (command_id != FW_IO_CMD_POST_TO_CW)
				pr_err("seq: %u, cmd: %u timed out\n", ctx->next_seq_num, command_id);
			continue;
		}
		if (ctx->response->response_hdr.hdr.error_code == FW_IO_SUCCESS) {
			if ((ctx->response->response_hdr.hdr.size - sizeof(struct fw_io_response)) > resp_size) {
				// this is probably not possible
				pr_err("seq: %u, cmd: %u response too large (%u)\n", ctx->next_seq_num,
			       	command_id, ctx->response->response_hdr.hdr.size);
				goto done;
			}
			memcpy(resp, ctx->response->data,
		       	ctx->response->response_hdr.hdr.size - sizeof(struct fw_io_response));
			ret = 0;
			goto done;
		}
		ctx->fw_io_err_count++;
		pr_err("seq: %u, cmd: %u failed %u\n", ctx->next_seq_num, command_id,
	       	ctx->response->response_hdr.hdr.error_code);
		// if we get an unsupported command response, don't retry
		if (ctx->response->response_hdr.hdr.error_code == FW_IO_UNKNOWN_COMMAND) {
			ret = -1;
			goto done;
		}
	}
done:

	// HACK: Only unlock if we locked (not FW_IO_CMD_POST_TO_CW)
	// TODO: Remove this hack implementation when legacy API is deprecated
	if (command_id != FW_IO_CMD_POST_TO_CW) {
		mutex_unlock(&ctx->lock);
	}
	return ret;
}

int fw_io_execute_request_new(struct fw_io_ctx *ctx, u8 command_id, const u8 *req, u32 req_size, u8 *resp, u32 resp_size)
{
	int ret;
	int i, j;
	union fw_io_request_hdr req_header;

	u32 api_version_num = 0;

	ret = fw_io_api_version_read(ctx->bar0, &api_version_num);

	if ((ret != 0) || (api_version_num < ndhal->ndhal_fw_io.new_readless_read_min_api_version)) {
		pr_info_once("Firmware version %d, using legacy Firmware/Runtime comm framework", api_version_num);
		return -ENOTSUPP;
	}

	mutex_lock(&ctx->lock);
	ret = -EIO;
	u32 retry_count = (command_id < FW_IO_CMD_MAX) ? fw_io_cmd_retry_tbl[command_id] : FW_IO_RD_RETRY;
	for (i=0; i < retry_count; i++){
		if (++ctx->next_seq_num == 0)
			ctx->next_seq_num = 1;

		req_header.hdr.sequence_number = ctx->next_seq_num;
		req_header.hdr.command_id = command_id;
		req_header.hdr.size = req_size + sizeof(req_header);
		req_header.hdr.crc32 = 0;
		req_header.hdr.crc32 = crc32c((const u8 *)&req_header, req, req_size);

		// Write data
		if (req_size > 0) {
			u32 *data = (u32*)req;
			for (j=0; j < (req_size + 3) / 4; j++) {
				reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_DATA_OFFSET + j*4, data[j]);
			}
		}

		// Write header
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_REQUEST_BASE_ADDR_HIG_OFFSET, req_header.reg.dw0);
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_REQUEST_BASE_ADDR_LOW_OFFSET, req_header.reg.dw1);

		// Zero response header
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESPONSE_BASE_ADDR_HIGH_OFFSET, 0);
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESPONSE_BASE_ADDR_LOW_OFFSET, 0);

		// Set ack and trigger
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_ACK_OFFSET, 1);
		reg_write32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_TRIGGER_INT_NOSEC_OFFSET, 1);

		// Poll for completion
		ktime_t start_time = ktime_get();
		u32 trigger;
		u32 timeout = (command_id < FW_IO_CMD_MAX) ? fw_io_cmd_timeout_tbl[command_id] : FW_IO_RD_TIMEOUT;
		do {
			reg_read32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_TRIGGER_INT_NOSEC_OFFSET, &trigger);
			if (!trigger) break;
			msleep(1);
		} while (ktime_to_us(ktime_sub(ktime_get(), start_time)) < timeout);
		if (trigger) {
			if (command_id != FW_IO_CMD_POST_TO_CW)
				pr_err("seq: %u, cmd: %u timed out\n", ctx->next_seq_num, command_id);
			ret = -ETIMEDOUT;
			continue;
		}
		
		// Read response header
		union fw_io_response_hdr_new resp_header;
		reg_read32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_REQUEST_BASE_ADDR_HIG_OFFSET, &resp_header.reg.dw0);

		if (resp_header.hdr.sequence_number != ctx->next_seq_num) {
			if (command_id != FW_IO_CMD_POST_TO_CW)
				pr_err("seq: %u, cmd: %u seq mismatch\n", ctx->next_seq_num, command_id);
			ret = -EPROTO;
			continue;
		}

		if (resp_header.hdr.error_code == FW_IO_SUCCESS) {
			u32 data_size = resp_header.hdr.size - sizeof(resp_header);
			if (data_size > 0 && resp != NULL) {
				u32 copy_size = min(resp_size, data_size);
				u32 *resp_data = (u32*)resp;
				for (j = 0; j < copy_size / 4; j++) {
					reg_read32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_DATA_OFFSET + j*4, &resp_data[j]);
				}
				if (copy_size % 4) {
					u32 remaining_resp = 0;
					int idx = copy_size/4;
					reg_read32(ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_DATA_OFFSET + idx*4, &remaining_resp);
					memcpy(&resp_data[idx], &remaining_resp, copy_size % 4);
				}
			}
			ret = 0;
			break;
		}

		ret = -EIO;
		if (resp_header.hdr.error_code == FW_IO_UNKNOWN_COMMAND) {
			// firmware predates the command, not an IO error
			ret = -ENOTSUPP;
			break;
		}
		ctx->fw_io_err_count++;
		pr_err_ratelimited("seq: %u, cmd: %u failed %u\n", ctx->next_seq_num, command_id, resp_header.hdr.error_code);
	}

	mutex_unlock(&ctx->lock);
	return ret;
}

/* CRC32C, as used by the fw_io command channel and the HBM layout header */
u32 fw_io_calc_crc32(const u8 *data, u32 len)
{
	return crc32c(NULL, data, len);
}

int fw_io_read_csr_array_direct(void **addrs, u32 *values, u32 num_csrs, bool operational)
{
	int i;

	if (operational) {
		for (i = 0; i < num_csrs; i++) {
			values[i] = readl(addrs[i]);
		}
		return 0;
	}

	// reading during initialization/reset (only allow 1 read at a time)
	if (num_csrs != 1) {
		pr_err("error: attempting multi-csr read during reset/initialization\n");
		return -1;
	}
	
	for (i=0; i < FW_IO_RD_RETRY; i++) {
		ktime_t start_time = ktime_get();
		do {
			values[0] = readl(addrs[0]);

			if (values[0] != 0xdeadbeef) return 0;
			msleep(1);
		} while (ktime_to_us(ktime_sub(ktime_get(), start_time)) < FW_IO_RD_TIMEOUT);
	}
	return -1;
}

void fw_io_initiate_reset(void __iomem *bar0, bool device_reset, u32 tpb_reset_map_lo, u32 tpb_reset_map_hi)
{
    void __iomem *misc_ram_addr = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset;
    u32 reset_type;

    if (device_reset) {
        reset_type = FW_IO_RESET_TYPE_DEVICE;
    } else {
        reset_type = FW_IO_RESET_TYPE_TPB;
        reg_write32(misc_ram_addr + FW_IO_REG_RESET_TPB_MAP_LO_OFFSET, tpb_reset_map_lo);
        reg_write32(misc_ram_addr + FW_IO_REG_RESET_TPB_MAP_HI_OFFSET, tpb_reset_map_hi);
        mb();
    }

    reg_write32(misc_ram_addr + FW_IO_REG_RESET_OFFSET, reset_type);
    mb();
    fw_io_trigger(bar0);
}

bool fw_io_is_reset_initiated(void __iomem *bar0)
{
	void *address;
	int ret;
	u32 val;

	address = bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_RESET_OFFSET;
	ret = ndhal->ndhal_fw_io.fw_io_read_csr_array((void **)&address, &val, 1, false);
	if (ret == 0 && val == 0)
		return true;
	return false;
}

int fw_io_post_metric(struct fw_io_ctx *ctx, u8 *data, u32 size)
{
	if (!ctx) {
		pr_err("error: attempting to post metrics without initializing fw_io_ctx");
		return -EINVAL;
	}
	u32 size_aligned = (size / sizeof(u32)) * sizeof(u32);
	u32 padded_u32 = 0;
	u32 *m = (u32 *)data;
	int i;
	int ret;

#ifdef CONFIG_FAULT_INJECTION
	if (should_fail(&neuron_fail_fwio_post_metric, 1))
		return -ETIMEDOUT;
#endif
	if (size > FW_IO_REG_METRIC_BUF_SZ) {
		return -E2BIG;
	}

	// Lock mutex to prevent race condition with new interface
	mutex_lock(&ctx->lock);

	// Write the data in the misc ram first
	void * offset = (void *) (ctx->bar0 + ndhal->ndhal_address_map.bar0_misc_ram_offset + FW_IO_REG_DATA_OFFSET);
	for (i = 0; i < (size / 4); i++) {
		reg_write32(offset + (i * 4), m[i]);
	}

	// Copy the remaining bytes
	if (size - size_aligned) {
		memcpy((uint8_t *)&padded_u32, data + size_aligned, size - size_aligned);
		reg_write32(offset + size_aligned, padded_u32);
	}

	ret = ndhal->ndhal_fw_io.fw_io_execute_request(ctx, FW_IO_CMD_POST_TO_CW, data, size, data, size);

	mutex_unlock(&ctx->lock);
	return ret;
}

int fw_io_post_metric_new(struct fw_io_ctx *ctx, u8 *data, u32 size)
{
    if (size > FW_IO_REG_METRIC_BUF_SZ) {
        return -E2BIG;
    }
    return fw_io_execute_request_new(ctx, FW_IO_CMD_POST_TO_CW, data, size, NULL, 0);
}

u64 fw_io_get_err_count(struct fw_io_ctx *ctx)
{
	if (ctx == NULL) {
		return 0;
	}
	return ctx->fw_io_err_count;
}

// Max size available for each message.
#define FW_IO_MAX_SIZE 0xffff

struct fw_io_ctx *fw_io_setup(struct neuron_device *nd)
{
	int ret;
	struct fw_io_ctx *ctx = (struct fw_io_ctx *)kzalloc(sizeof(struct fw_io_ctx), GFP_KERNEL);
	if (ctx == NULL) {
		pr_err("memory allocation failed\n");
		return NULL;
	}
	ctx->fw_io_err_count = 0;
	ctx->bar0 = nd->npdev.bar0;
	ctx->next_seq_num = 1;
	mutex_init(&ctx->lock);

	ctx->request_response_size = FW_IO_MAX_SIZE;

	ret = mc_alloc_align(nd, MC_LIFESPAN_DEVICE, FW_IO_MAX_SIZE, 0, MEM_LOC_HOST, 0, 0,
			     NEURON_MEMALLOC_TYPE_NCDEV_HOST, &ctx->request_mc);
	if (ret) {
		pr_err("fw_io request buffer allocation failed\n");
		goto error;
	}
	ctx->request = (struct fw_io_request *)ctx->request_mc->va;
	ctx->request_addr = ctx->request_mc->pa;

	ret = mc_alloc_align(nd, MC_LIFESPAN_DEVICE, FW_IO_MAX_SIZE, 0, MEM_LOC_HOST, 0, 0,
			     NEURON_MEMALLOC_TYPE_NCDEV_HOST, &ctx->response_mc);
	if (ret) {
		pr_err("fw_io response buffer allocation failed\n");
		goto error;
	}
	ctx->response = (struct fw_io_response *)ctx->response_mc->va;
	ctx->response_addr = ctx->response_mc->pa;

	// Firmware handles a doorbell as a legacy request when reg_123 holds no reset, including a
	// reset doorbell it handles after reg_123 is cleared, and reads the queue addresses at that
	// point. Legacy requests set them only before each attempt, so until the first one they still
	// hold whatever the previous driver instance left, often its freed buffers. Point them at our
	// buffers before the probe reset rings the doorbell. The request buffer is zeroed, so firmware
	// rejects it and writes no response.
	fw_io_init(ctx->bar0, ctx->request_addr, ctx->response_addr);

	return ctx;

error:
	fw_io_destroy(ctx);
	return NULL;
}

void fw_io_destroy(struct fw_io_ctx *ctx)
{
	if (ctx == NULL)
		return;

	// Clear the queue addresses before freeing the buffers, so a doorbell firmware handles later
	// can't DMA a response into memory the kernel has handed to someone else. Firmware rejects a
	// 0 address, or with a 0 response address reads a 0 request header from misc-ram, and writes
	// nothing.
	fw_io_init(ctx->bar0, 0, 0);

	if (ctx->request_mc)
		mc_free(&ctx->request_mc);
	if (ctx->response_mc)
		mc_free(&ctx->response_mc);
	ctx->request = NULL;
	ctx->response = NULL;

	kfree(ctx);
}

static inline uint32_t unrepairable_ecc_err_count(uint32_t api_version, uint32_t ecc_err_count) {
	// API Version<6:  bitfield[15:0] Uncorrectable Errors
	// API Version>=6: bitfield[15:12] Uncorrectable Errors
	return (api_version >= 6) ? ((ecc_err_count >> 12) & 0xf) : (ecc_err_count & 0xffff);
}

static inline uint32_t repairable_ecc_err_count(uint32_t api_version, uint32_t ecc_err_count) {
	// API Version<6: N/A
	// API Version>=6: bitfield[11:0] Repairable Errors
	return (api_version >= 6) ? (ecc_err_count & 0xfff) : 0;
}

void fw_io_get_total_ecc_err_counts(void *bar0, uint32_t *unrepairable_ecc_count, uint32_t *repairable_ecc_count) {
	uint32_t total_unrepairable_ecc_err_count = 0;
	uint32_t total_repairable_ecc_err_count = 0;
	uint32_t hbm_index = 0;
	uint32_t ecc_err_count = 0;
	uint64_t ecc_offset = 0;

	uint32_t api_version;
	fw_io_api_version_read(bar0, &api_version);

	for (hbm_index = 0; hbm_index < ndhal->ndhal_address_map.num_hbms; hbm_index++) {
		ecc_offset = FW_IO_REG_HBM0_ECC_OFFSET + hbm_index * sizeof(uint32_t);
		ecc_err_count = 0;
		int ret = fw_io_ecc_read(bar0, ecc_offset, &ecc_err_count);
		if (ret) {
			pr_err("sysfs failed to read ECC HBM%u error from FWIO\n", hbm_index);
		} else if (ecc_err_count != 0xdeadbeef) {
			total_unrepairable_ecc_err_count += unrepairable_ecc_err_count(api_version, ecc_err_count);
			total_repairable_ecc_err_count += repairable_ecc_err_count(api_version, ecc_err_count);
		}
	}
	*unrepairable_ecc_count = total_unrepairable_ecc_err_count;
	*repairable_ecc_count = total_repairable_ecc_err_count;
}

int fw_io_set_power_profile(struct fw_io_ctx *ctx, uint32_t profile)
{
	union fw_io_req_perfprofile_data data = {0};
	data.rec.profile = (uint8_t)profile;
	data.rec.voltage_margin = 0;
	data.rec.frequency_index = 0;
	data.rec.ocw_index = 0;

	if (!ctx) {
		return -EINVAL;
	}

	return fw_io_execute_request_new(ctx, FW_IO_CMD_SET_POWER_PROFILE, (u8 *)&data, sizeof(data), NULL, 0);
}

int fw_io_get_performance_profile(struct fw_io_ctx *ctx, uint32_t *profile)
{
	struct fw_io_get_data_request req = {0};
	struct fw_io_get_perfprofile_response resp = {0};
	int ret;
	if (!ctx || !profile) {
		return -EINVAL;
	}

	req.type = FW_IO_GET_DATA_PERF_PROFILE;

	ret = fw_io_execute_request_new(ctx, FW_IO_CMD_GET_DATA, (u8 *)&req, sizeof(req.type), (u8 *)&resp, sizeof(resp));
	if (ret == 0) {
		*profile = (uint32_t)resp.profile;
	} else {
		pr_err("failed to get profile, ret = %d\n", ret);
	}

	return ret;
}

int fw_io_enable_throttling_notifications(struct fw_io_ctx *ctx, bool enable)
{	/*
	 * Note: 
	 * This implementation assumes throttling notifications is the only feature.
	 * Current behavior sets features=0x01 (enable) or features=0x00 (disable all)
	 * When more features are added, we need to:
	 * 1. Add a get feature command to read current feature state
	 * 2. Cache the current features bitmap in fw_io_ctx
	 * 3. Set/clear individual feature bits
	 * This will avoid wiping out other enabled features when disabling one feature
	 */
	u8 features = 0;

	if (!ctx) {
		return -EINVAL;
	}

	if (enable) {
		features = FW_IO_FEATURE_THROTTLING_NOTIFICATIONS;
	}

	return fw_io_execute_request_new(ctx, FW_IO_CMD_SET_FEATURE, &features, sizeof(features), NULL, 0);
}

int fw_io_get_available_profiles(struct fw_io_ctx *ctx, u16 feature, u8 *num_profiles, u8 bitmap[32])
{
	struct fw_io_get_data_request req = {0};
	struct fw_io_get_available_profiles_response response;
	int ret;
	if (!ctx) {
		return -EINVAL;
	}

	req.type = FW_IO_GET_DATA_AVAILABLE_PROFILES;
	req.available_profiles.operation = feature;

	ret = fw_io_execute_request_new(ctx, FW_IO_CMD_GET_DATA, (u8*)&req, sizeof(req.type) + sizeof(req.available_profiles), (u8*)&response, sizeof(response));
	if (ret) {
		return ret;
	}

	*num_profiles = response.num_profiles;
	memcpy(bitmap, response.profiles_bitmap, sizeof(response.profiles_bitmap));
	return 0;
}

int fw_io_get_bar_info(struct fw_io_ctx *ctx, u8 query_type, struct fw_io_bar_entry *entries, u8 *count)
{
	struct fw_io_get_data_request req = {0};
	struct fw_io_bar_entry_response resp[NEURON_MAX_SWITCH_BARS] = {0};
	int ret = 0;
	int i = 0;

	if (!ctx) {
		return -EINVAL;
	}

	req.type = FW_IO_GET_DATA_BAR_INFO;
	req.bar_info.query_type = query_type;

	ret = fw_io_execute_request_new(ctx, FW_IO_CMD_GET_DATA, (u8 *)&req, sizeof(req.type) + sizeof(req.bar_info), (u8 *)resp, sizeof(resp));
	if (ret) {
		return ret;
	}

	for (i = 0; i < NEURON_MAX_SWITCH_BARS; i++) {
		if (resp[i].bar_type == 0) {
			break;
		}
		entries[i].bar_type = resp[i].bar_type;
		entries[i].bar_address = (u64)resp[i].bar_address << 32;
	}
	*count = i;

	return 0;
}

int fw_io_set_pcie_profile(struct fw_io_ctx *ctx, uint8_t profile)
{
	if (!ctx) {
		return -EINVAL;
	}

	return fw_io_execute_request_new(ctx, FW_IO_CMD_SET_PCIE_PROFILE, &profile, sizeof(profile), NULL, 0);
}

int fw_io_get_pcie_profile(struct fw_io_ctx *ctx, uint8_t *profile)
{
	struct fw_io_get_data_request req = {0};
	uint8_t pcie_profile;
	int ret;
	if (!ctx || !profile) {
		return -EINVAL;
	}

	req.type = FW_IO_GET_DATA_PCIE_PROFILE;

	ret = fw_io_execute_request_new(ctx, FW_IO_CMD_GET_DATA, (u8 *)&req, sizeof(req.type), &pcie_profile, sizeof(pcie_profile));
	if (ret == 0) {
		*profile = pcie_profile;
	} else {
		pr_err("failed to get pcie profile, ret = %d\n", ret);
	}

	return ret;
}

bool fw_io_misc_ram_feature_supported(struct neuron_device *nd, enum misc_ram_feature feature)
{
	u32 min_ver = ndhal->ndhal_fw_io.feature_min_misc_ram_ver[feature];
	u32 fw_ver = nd->fw_misc_ram_version; // 0 until read. Unknown isn't unsupported, readers see no data yet

	// the driver never reports its version on qemu/emu, see fw_io_report_misc_ram_version()
	if (narch_is_qemu() || narch_is_emu())
		return false;
	return min_ver != 0 && ndhal->ndhal_fw_io.max_misc_ram_version >= min_ver && (fw_ver == 0 || fw_ver >= min_ver);
}

// the lowest feature version, 0 if the platform has none
static u32 fw_io_min_feature_misc_ram_version(void)
{
	u32 min_ver = 0;
	int feature;

	for (feature = 0; feature < MISC_RAM_FEATURE_COUNT; feature++) {
		u32 ver = ndhal->ndhal_fw_io.feature_min_misc_ram_ver[feature];

		if (ver != 0 && (min_ver == 0 || ver < min_ver))
			min_ver = ver;
	}
	return min_ver;
}

void fw_io_report_misc_ram_version(struct neuron_device *nd)
{
	u32 driver_ver = ndhal->ndhal_fw_io.max_misc_ram_version;
	u32 min_ver = fw_io_min_feature_misc_ram_version();
	u32 fw_ver, common_ver;
	int ret;

	// clear first. A reset landing mid-attempt re-arms it
	nd->misc_ram_version_stale = false;
	nd->misc_ram_version_acked = false;
	nd->fw_misc_ram_version = 0;

	// nothing to report on v2/unminted platforms, nothing behind the BARs on qemu/emu
	if (driver_ver == 0 || min_ver == 0 || !nd->fw_io_ctx || narch_is_qemu() || narch_is_emu())
		return;

	ret = fw_io_misc_ram_reg_read(nd->npdev.bar0, FW_IO_REG_API_VERSION_OFFSET, &fw_ver, false);
	if (ret) {
		pr_warn("nd%d: firmware misc-ram version unreadable, not reporting the driver's version to firmware\n", nd->device_index);
		return;
	}
	nd->fw_misc_ram_version = fw_ver;

	// firmware this old has no feature to negotiate
	if (fw_ver < min_ver) {
		pr_info_once("firmware misc-ram version 0x%x predates the driver's features, keeping the legacy behavior\n", fw_ver);
		return;
	}
	common_ver = min(driver_ver, fw_ver); // firmware rejects a version above its own

	ret = fw_io_execute_request_new(nd->fw_io_ctx, FW_IO_CMD_SET_MAX_VERSION,
					(const u8 *)&common_ver, sizeof(common_ver), NULL, 0);
	if (ret == 0) {
		nd->misc_ram_version_acked = true;
		pr_info("nd%d: reported misc-ram version 0x%x to firmware (firmware 0x%x, driver 0x%x)\n",
			nd->device_index, common_ver, fw_ver, driver_ver);
	} else {
		pr_warn("nd%d: reporting misc-ram version 0x%x to firmware failed (%d), firmware keeps the legacy behavior\n",
			nd->device_index, common_ver, ret);
	}
}

int fw_io_set_host_iatu_regions(struct fw_io_ctx *ctx, struct fw_io_iatu_entry *entries, uint8_t num_entries) {
	if (!ctx || !entries || num_entries == 0) {
		return -EINVAL;
	}
	if (num_entries > NEURON_IOCTL_MAX_IATU_ENTRIES) { // firmware programs at most this many entries
		return -E2BIG;
	}
	// For each entry, addr and size should be 4 KB aligned
	// It's already the PAGE_SIZE, so don't think we need to validate
	// Firmware will round up (for size) / round down (for addr) to nearest multiple of 4 KB if not 4 KB aligned

	return fw_io_execute_request_new(ctx, FW_IO_CMD_SET_HOST_IATU_REGIONS, (u8*)entries, num_entries * sizeof(struct fw_io_iatu_entry), NULL, 0);
}

int fw_io_get_num_host_iatu_regions(struct fw_io_ctx *ctx, uint8_t *num_regions)
{
	struct fw_io_get_data_request req = {0};
	// start out of range so a response without a data byte isn't read as "no regions"
	uint8_t count = U8_MAX;
	u32 fw_ver;
	int ret;

	if (!ctx || !num_regions) {
		return -EINVAL;
	}

	// older firmware fails the request rather than reporting it unknown
	// avoid retries
	ret = fw_io_misc_ram_reg_read(ctx->bar0, FW_IO_REG_API_VERSION_OFFSET, &fw_ver, false);
	if (ret) {
		return ret;
	}
	if (fw_ver < ndhal->ndhal_fw_io.get_num_host_iatu_regions_min_api_version) {
		return -ENOTSUPP;
	}

	req.type = FW_IO_GET_DATA_NUM_HOST_IATU_REGIONS;

	ret = fw_io_execute_request_new(ctx, FW_IO_CMD_GET_DATA, (u8 *)&req, sizeof(req.type), &count, sizeof(count));
	if (ret) {
		pr_err("failed to get number of host iATU regions, ret = %d\n", ret);
		return ret;
	}
	if (count > NEURON_IOCTL_MAX_IATU_ENTRIES) { // firmware programs at most this many entries
		pr_err("firmware reported %u host iATU regions, expected at most %u\n", count, NEURON_IOCTL_MAX_IATU_ENTRIES);
		return -EPROTO;
	}

	*num_regions = count;
	return 0;
}

