/*
 * Copyright (c) modified file from original's Nordic Semiconductor ASA. All Rights Reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_INTERNAL_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_INTERNAL_H_

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ras.h>

#define BT_RAS_CP_OPCODE_LEN 1U
#define BT_RAS_CP_PARAMS_MAX_LEN 4U
#define BT_RAS_CP_WRITE_MAX_LEN (BT_RAS_CP_OPCODE_LEN + BT_RAS_CP_PARAMS_MAX_LEN)
#define BT_RAS_ACK_DATA_TIMEOUT K_SECONDS(5)

enum bt_ras_cp_opcode {
	BT_RAS_CP_OPCODE_GET_RD = 0x00,
	BT_RAS_CP_OPCODE_ACK_RD = 0x01,
	BT_RAS_CP_OPCODE_RETRIEVE_LOST_RD_SEGMENTS = 0x02,
	BT_RAS_CP_OPCODE_ABORT_OP = 0x03,
	BT_RAS_CP_OPCODE_SET_FILTER = 0x04,
};

enum bt_ras_cp_rsp_opcode {
	BT_RAS_CP_RSP_OPCODE_COMPLETE_RD_RSP = 0x00,
	BT_RAS_CP_RSP_OPCODE_COMPLETE_LOST_RD_SEG_RSP = 0x01,
	BT_RAS_CP_RSP_OPCODE_RSP_CODE = 0x02,
};

enum bt_ras_cp_rsp_code {
	BT_RAS_CP_RSP_RESERVED = 0x00,
	BT_RAS_CP_RSP_SUCCESS = 0x01,
	BT_RAS_CP_RSP_OPCODE_NOT_SUPPORTED = 0x02,
	BT_RAS_CP_RSP_INVALID_PARAMETER = 0x03,
	BT_RAS_CP_RSP_SUCCESS_PERSISTED = 0x04,
	BT_RAS_CP_RSP_ABORT_UNSUCCESSFUL = 0x05,
	BT_RAS_CP_RSP_PROCEDURE_NOT_COMPLETED = 0x06,
	BT_RAS_CP_RSP_SERVER_BUSY = 0x07,
	BT_RAS_CP_RSP_NO_RECORDS_FOUND = 0x08,
};

enum bt_ras_att_error {
	BT_RAS_ATT_ERR_WRITE_REQ_REJECTED = 0xFC,
	BT_RAS_ATT_ERR_CCC_CONFIG = 0xFD,
};

struct bt_ras_seg_header {
	bool first_seg : 1;
	bool last_seg : 1;
	uint8_t seg_counter : 6;
} __packed;
BUILD_ASSERT(sizeof(struct bt_ras_seg_header) == 1U, "Unexpected segment header size");

struct bt_ras_segment {
	struct bt_ras_seg_header header;
	uint8_t data[];
} __packed;

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_SERVICES_RAS_INTERNAL_H_ */
