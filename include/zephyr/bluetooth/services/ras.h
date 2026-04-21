/*
 * Copyright (c) modified file from original's Nordic Semiconductor ASA 2024. All Rights Reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_
#define ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_

/**
 * @brief Ranging Service (RAS)
 * @defgroup bt_ras Ranging Service (RAS)
 * @ingroup bluetooth
 * @{
 *
 * [Experimental] Users should note that the APIs can change
 * as a part of ongoing development.
 */

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BT_UUID_RANGING_SERVICE_VAL 0x185B
#define BT_UUID_RAS_FEATURES_VAL 0x2C14
#define BT_UUID_RAS_REALTIME_RD_VAL 0x2C15
#define BT_UUID_RAS_ONDEMAND_RD_VAL 0x2C16
#define BT_UUID_RAS_CP_VAL 0x2C17
#define BT_UUID_RAS_RD_READY_VAL 0x2C18
#define BT_UUID_RAS_RD_OVERWRITTEN_VAL 0x2C19

#define BT_UUID_RANGING_SERVICE    BT_UUID_DECLARE_16(BT_UUID_RANGING_SERVICE_VAL)
#define BT_UUID_RAS_FEATURES       BT_UUID_DECLARE_16(BT_UUID_RAS_FEATURES_VAL)
#define BT_UUID_RAS_REALTIME_RD    BT_UUID_DECLARE_16(BT_UUID_RAS_REALTIME_RD_VAL)
#define BT_UUID_RAS_ONDEMAND_RD    BT_UUID_DECLARE_16(BT_UUID_RAS_ONDEMAND_RD_VAL)
#define BT_UUID_RAS_CP             BT_UUID_DECLARE_16(BT_UUID_RAS_CP_VAL)
#define BT_UUID_RAS_RD_READY       BT_UUID_DECLARE_16(BT_UUID_RAS_RD_READY_VAL)
#define BT_UUID_RAS_RD_OVERWRITTEN BT_UUID_DECLARE_16(BT_UUID_RAS_RD_OVERWRITTEN_VAL)

#define BT_RAS_RANGING_HEADER_LEN  4U
#define BT_RAS_SUBEVENT_HEADER_LEN 8U
#define BT_RAS_STEP_MODE_LEN       1U

#define BT_RAS_MAX_SUBEVENTS_PER_PROCEDURE 32U
#define BT_RAS_MAX_STEPS_PER_PROCEDURE     256U

#if defined(CONFIG_BT_RAS_MAX_ANTENNA_PATHS)
#define BT_RAS_MAX_ANTENNA_PATHS CONFIG_BT_RAS_MAX_ANTENNA_PATHS
#else
#define BT_RAS_MAX_ANTENNA_PATHS 1U
#endif

#define BT_RAS_STEP_MODE_2_3_ANT_DEPENDENT_LEN(antenna_paths) \
	(((antenna_paths) + 1U) * sizeof(struct bt_hci_le_cs_step_data_tone_info))

#define BT_RAS_STEP_MODE_0_MAX_LEN \
	MAX(sizeof(struct bt_hci_le_cs_step_data_mode_0_initiator), \
	    sizeof(struct bt_hci_le_cs_step_data_mode_0_reflector))
#define BT_RAS_STEP_MODE_1_MAX_LEN (sizeof(struct bt_hci_le_cs_step_data_mode_1))
#define BT_RAS_STEP_MODE_2_MAX_LEN \
	(sizeof(struct bt_hci_le_cs_step_data_mode_2) + \
	 BT_RAS_STEP_MODE_2_3_ANT_DEPENDENT_LEN(BT_RAS_MAX_ANTENNA_PATHS))
#define BT_RAS_STEP_MODE_3_MAX_LEN \
	(sizeof(struct bt_hci_le_cs_step_data_mode_3) + \
	 BT_RAS_STEP_MODE_2_3_ANT_DEPENDENT_LEN(BT_RAS_MAX_ANTENNA_PATHS))

#define BT_RAS_STEP_MODE_0_1_MAX_LEN   MAX(BT_RAS_STEP_MODE_0_MAX_LEN, BT_RAS_STEP_MODE_1_MAX_LEN)
#define BT_RAS_STEP_MODE_0_1_2_MAX_LEN MAX(BT_RAS_STEP_MODE_0_1_MAX_LEN, BT_RAS_STEP_MODE_2_MAX_LEN)

#if defined(CONFIG_BT_RAS_MODE_3_SUPPORTED)
#define BT_RAS_MAX_STEP_DATA_LEN MAX(BT_RAS_STEP_MODE_0_1_2_MAX_LEN, BT_RAS_STEP_MODE_3_MAX_LEN)
#else
#define BT_RAS_MAX_STEP_DATA_LEN BT_RAS_STEP_MODE_0_1_2_MAX_LEN
#endif

#define BT_RAS_PROCEDURE_MEM \
	(BT_RAS_RANGING_HEADER_LEN + \
	 (BT_RAS_MAX_SUBEVENTS_PER_PROCEDURE * BT_RAS_SUBEVENT_HEADER_LEN) + \
	 (BT_RAS_MAX_STEPS_PER_PROCEDURE * BT_RAS_STEP_MODE_LEN) + \
	 (BT_RAS_MAX_STEPS_PER_PROCEDURE * BT_RAS_MAX_STEP_DATA_LEN))

enum ras_feat {
	RAS_FEAT_REALTIME_RD = BIT(0),
	RAS_FEAT_RETRIEVE_LOST_RD_SEG = BIT(1),
	RAS_FEAT_ABORT_OP = BIT(2),
	RAS_FEAT_FILTER_RD = BIT(3),
};

struct ras_ranging_header {
	uint16_t ranging_counter : 12;
	uint8_t config_id : 4;
	int8_t selected_tx_power;
	uint8_t antenna_paths_mask;
} __packed;
BUILD_ASSERT(sizeof(struct ras_ranging_header) == BT_RAS_RANGING_HEADER_LEN,
	     "Unexpected ranging header size");

struct ras_subevent_header {
	uint16_t start_acl_conn_event;
	uint16_t freq_compensation;
	uint8_t ranging_done_status : 4;
	uint8_t subevent_done_status : 4;
	uint8_t ranging_abort_reason : 4;
	uint8_t subevent_abort_reason : 4;
	int8_t ref_power_level;
	uint8_t num_steps_reported;
} __packed;
BUILD_ASSERT(sizeof(struct ras_subevent_header) == BT_RAS_SUBEVENT_HEADER_LEN,
	     "Unexpected subevent header size");

struct bt_ras_rd_buffer_cb {
	void (*new_ranging_data_received)(struct bt_conn *conn, uint16_t ranging_counter);
	void (*ranging_data_overwritten)(struct bt_conn *conn, uint16_t ranging_counter);
	sys_snode_t node;
};

struct ras_rd_buffer {
	struct bt_conn *conn;
	uint16_t ranging_counter;
	uint16_t subevent_cursor;
	atomic_t refcount;
	bool ready;
	bool busy;
	bool acked;
	union {
		uint8_t buf[BT_RAS_PROCEDURE_MEM];
		struct {
			struct ras_ranging_header ranging_header;
			uint8_t subevents[];
		} __packed;
	} procedure;
};

int bt_ras_rrsp_alloc(struct bt_conn *conn);
void bt_ras_rrsp_free(struct bt_conn *conn);

void bt_ras_rd_buffer_cb_register(struct bt_ras_rd_buffer_cb *cb);
bool bt_ras_rd_buffer_ready_check(struct bt_conn *conn, uint16_t ranging_counter);
struct ras_rd_buffer *bt_ras_rd_buffer_claim(struct bt_conn *conn, uint16_t ranging_counter);
int bt_ras_rd_buffer_release(struct ras_rd_buffer *buf);
int bt_ras_rd_buffer_bytes_pull(struct ras_rd_buffer *buf, uint8_t *out_buf, uint16_t max_data_len,
				uint16_t *read_cursor, bool *empty);

static inline uint16_t bt_ras_get_ranging_counter(uint16_t procedure_counter)
{
	return procedure_counter & 0x0FFFU;
}

#ifdef __cplusplus
}
#endif

/**
 * @}
 */

#endif /* ZEPHYR_INCLUDE_BLUETOOTH_SERVICES_RAS_H_ */
