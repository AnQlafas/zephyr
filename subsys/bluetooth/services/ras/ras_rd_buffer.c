/*
 * Copyright (c) modified file from original's Nordic Semiconductor ASA. All Rights Reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/slist.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/cs.h>
#include <zephyr/bluetooth/services/ras.h>

#include "ras_internal.h"

LOG_MODULE_DECLARE(bt_ras_rrsp, CONFIG_BT_RAS_RRSP_LOG_LEVEL);

#define BT_RAS_RD_POOL_SIZE \
	(CONFIG_BT_RAS_RRSP_MAX_ACTIVE_CONN * CONFIG_BT_RAS_RRSP_RD_BUFFERS_PER_CONN)
#define BT_RAS_DROP_PROCEDURE_NONE (-1)

BUILD_ASSERT(BT_RAS_RD_POOL_SIZE <= UINT8_MAX, "Too many RRSP buffers configured");

static struct ras_rd_buffer rd_buffers[BT_RAS_RD_POOL_SIZE];
static int8_t tx_power_cache[CONFIG_BT_MAX_CONN];
static int32_t drop_procedure_counter[CONFIG_BT_MAX_CONN];
static sys_slist_t callback_list = SYS_SLIST_STATIC_INIT(&callback_list);

static void notify_new_ranging_data(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct bt_ras_rd_buffer_cb *cb;

	SYS_SLIST_FOR_EACH_CONTAINER(&callback_list, cb, node) {
		if (cb->new_ranging_data_received != NULL) {
			cb->new_ranging_data_received(conn, ranging_counter);
		}
	}
}

static void notify_ranging_data_overwritten(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct bt_ras_rd_buffer_cb *cb;

	SYS_SLIST_FOR_EACH_CONTAINER(&callback_list, cb, node) {
		if (cb->ranging_data_overwritten != NULL) {
			cb->ranging_data_overwritten(conn, ranging_counter);
		}
	}
}

static struct ras_rd_buffer *rd_buffer_lookup(struct bt_conn *conn, uint16_t ranging_counter,
					      bool ready, bool busy)
{
	for (size_t i = 0; i < ARRAY_SIZE(rd_buffers); i++) {
		struct ras_rd_buffer *buf = &rd_buffers[i];

		if (buf->conn == conn && buf->ranging_counter == ranging_counter &&
		    buf->ready == ready && buf->busy == busy) {
			return buf;
		}
	}

	return NULL;
}

static void rd_buffer_init(struct bt_conn *conn, struct ras_rd_buffer *buf, uint16_t ranging_counter)
{
	buf->conn = bt_conn_ref(conn);
	buf->ranging_counter = ranging_counter;
	buf->subevent_cursor = 0U;
	buf->ready = false;
	buf->busy = true;
	buf->acked = false;
	atomic_clear(&buf->refcount);
}

static void rd_buffer_reset(struct ras_rd_buffer *buf)
{
	if (buf->conn != NULL) {
		bt_conn_unref(buf->conn);
	}

	buf->conn = NULL;
	buf->ranging_counter = 0U;
	buf->subevent_cursor = 0U;
	buf->ready = false;
	buf->busy = false;
	buf->acked = false;
	atomic_clear(&buf->refcount);
}

static struct ras_rd_buffer *rd_buffer_alloc(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct ras_rd_buffer *free_buf = NULL;
	struct ras_rd_buffer *oldest_ready_buf = NULL;
	uint16_t conn_buffer_count = 0U;
	uint16_t oldest_age = 0U;
	uint16_t overwritten_counter = 0U;

	for (size_t i = 0; i < ARRAY_SIZE(rd_buffers); i++) {
		struct ras_rd_buffer *buf = &rd_buffers[i];

		if (free_buf == NULL && buf->conn == NULL) {
			free_buf = buf;
		}

		if (buf->conn != conn) {
			continue;
		}

		conn_buffer_count++;

		if (buf->ready && !buf->busy && atomic_get(&buf->refcount) == 0) {
			uint16_t age = ranging_counter - buf->ranging_counter;

			if (age > oldest_age) {
				oldest_age = age;
				overwritten_counter = buf->ranging_counter;
				oldest_ready_buf = buf;
			}
		}
	}

	if (conn_buffer_count < CONFIG_BT_RAS_RRSP_RD_BUFFERS_PER_CONN) {
		if (free_buf == NULL) {
			return NULL;
		}

		rd_buffer_init(conn, free_buf, ranging_counter);
		return free_buf;
	}

	if (oldest_ready_buf == NULL) {
		return NULL;
	}

	if (!oldest_ready_buf->acked) {
		notify_ranging_data_overwritten(conn, overwritten_counter);
	}

	rd_buffer_reset(oldest_ready_buf);
	rd_buffer_init(conn, oldest_ready_buf, ranging_counter);

	return oldest_ready_buf;
}

static void cs_procedure_enabled(struct bt_conn *conn, uint8_t status,
				 struct bt_conn_le_cs_procedure_enable_complete *params)
{
	uint8_t conn_index = bt_conn_index(conn);

	__ASSERT_NO_MSG(conn_index < ARRAY_SIZE(tx_power_cache));

	if (status == BT_HCI_ERR_SUCCESS) {
		tx_power_cache[conn_index] = params->selected_tx_power;
		drop_procedure_counter[conn_index] = BT_RAS_DROP_PROCEDURE_NONE;
	}
}

static bool process_step_data(struct bt_le_cs_subevent_step *step, void *user_data)
{
	struct ras_rd_buffer *buf = user_data;
	uint16_t total_len = buf->subevent_cursor + BT_RAS_STEP_MODE_LEN + step->data_len;
	uint16_t max_len = BT_RAS_PROCEDURE_MEM - BT_RAS_RANGING_HEADER_LEN;

	if (total_len > max_len) {
		uint8_t conn_index = bt_conn_index(buf->conn);

		__ASSERT_NO_MSG(conn_index < ARRAY_SIZE(drop_procedure_counter));
		LOG_ERR("Not enough storage for step data (%u > %u)", total_len, max_len);
		drop_procedure_counter[conn_index] = buf->ranging_counter;

		return false;
	}

	buf->procedure.subevents[buf->subevent_cursor++] = step->mode;
	memcpy(&buf->procedure.subevents[buf->subevent_cursor], step->data, step->data_len);
	buf->subevent_cursor += step->data_len;

	return true;
}

static void cs_subevent_data_available(struct bt_conn *conn,
				       struct bt_conn_le_cs_subevent_result *result)
{
	uint16_t ranging_counter = bt_ras_get_ranging_counter(result->header.procedure_counter);
	struct ras_rd_buffer *buf = rd_buffer_lookup(conn, ranging_counter, false, true);
	uint8_t conn_index = bt_conn_index(conn);
	uint16_t max_len = BT_RAS_PROCEDURE_MEM - BT_RAS_RANGING_HEADER_LEN;
	struct ras_subevent_header *subevent;

	__ASSERT_NO_MSG(conn_index < ARRAY_SIZE(tx_power_cache));
	__ASSERT_NO_MSG(conn_index < ARRAY_SIZE(drop_procedure_counter));

	if (result->header.procedure_done_status == BT_CONN_LE_CS_PROCEDURE_ABORTED) {
		drop_procedure_counter[conn_index] = result->header.procedure_counter;
	}

	if (drop_procedure_counter[conn_index] == result->header.procedure_counter) {
		LOG_DBG("Dropping controller data for procedure %u",
			result->header.procedure_counter);

		if (buf != NULL) {
			rd_buffer_reset(buf);
		}

		return;
	}

	drop_procedure_counter[conn_index] = BT_RAS_DROP_PROCEDURE_NONE;

	if (buf == NULL) {
		buf = rd_buffer_alloc(conn, ranging_counter);
		if (buf == NULL) {
			LOG_WRN("No RRSP buffer available for ranging counter %u", ranging_counter);
			drop_procedure_counter[conn_index] = result->header.procedure_counter;
			return;
		}

		buf->procedure.ranging_header.ranging_counter = ranging_counter;
		buf->procedure.ranging_header.config_id = result->header.config_id;
		buf->procedure.ranging_header.selected_tx_power = tx_power_cache[conn_index];
		buf->procedure.ranging_header.antenna_paths_mask =
			BIT_MASK(result->header.num_antenna_paths);
	}

	if ((buf->subevent_cursor + sizeof(*subevent)) > max_len) {
		LOG_ERR("Not enough storage for a subevent header");
		drop_procedure_counter[conn_index] = result->header.procedure_counter;
		rd_buffer_reset(buf);
		return;
	}

	subevent = (struct ras_subevent_header *)&buf->procedure.subevents[buf->subevent_cursor];
	buf->subevent_cursor += sizeof(*subevent);

	subevent->start_acl_conn_event = result->header.start_acl_conn_event;
	subevent->freq_compensation = result->header.frequency_compensation;
	subevent->ranging_done_status = result->header.procedure_done_status;
	subevent->subevent_done_status = result->header.subevent_done_status;
	subevent->ranging_abort_reason = result->header.procedure_abort_reason;
	subevent->subevent_abort_reason = result->header.subevent_abort_reason;
	subevent->ref_power_level = result->header.reference_power_level;

	if (result->header.subevent_done_status == BT_CONN_LE_CS_SUBEVENT_ABORTED) {
		subevent->num_steps_reported = 0U;
	} else {
		subevent->num_steps_reported = result->header.num_steps_reported;

		if (result->step_data_buf != NULL) {
			struct net_buf_simple_state saved_state;

			net_buf_simple_save(result->step_data_buf, &saved_state);
			bt_le_cs_step_data_parse(result->step_data_buf, process_step_data, buf);
			net_buf_simple_restore(result->step_data_buf, &saved_state);
		}
	}

	if (drop_procedure_counter[conn_index] == result->header.procedure_counter) {
		rd_buffer_reset(buf);
		return;
	}

	if (subevent->ranging_done_status == BT_CONN_LE_CS_PROCEDURE_COMPLETE ||
	    subevent->ranging_done_status == BT_CONN_LE_CS_PROCEDURE_ABORTED) {
		buf->ready = true;
		buf->busy = false;
		notify_new_ranging_data(conn, ranging_counter);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	for (size_t i = 0; i < ARRAY_SIZE(rd_buffers); i++) {
		if (rd_buffers[i].conn == conn) {
			rd_buffer_reset(&rd_buffers[i]);
		}
	}
}

BT_CONN_CB_DEFINE(bt_ras_rd_buffer_cb) = {
	.le_cs_procedure_enable_complete = cs_procedure_enabled,
	.le_cs_subevent_data_available = cs_subevent_data_available,
	.disconnected = disconnected,
};

void bt_ras_rd_buffer_cb_register(struct bt_ras_rd_buffer_cb *cb)
{
	sys_slist_append(&callback_list, &cb->node);
}

bool bt_ras_rd_buffer_ready_check(struct bt_conn *conn, uint16_t ranging_counter)
{
	return rd_buffer_lookup(conn, ranging_counter, true, false) != NULL;
}

struct ras_rd_buffer *bt_ras_rd_buffer_claim(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct ras_rd_buffer *buf = rd_buffer_lookup(conn, ranging_counter, true, false);

	if (buf != NULL) {
		atomic_inc(&buf->refcount);
	}

	return buf;
}

int bt_ras_rd_buffer_release(struct ras_rd_buffer *buf)
{
	if (buf == NULL || atomic_get(&buf->refcount) == 0) {
		return -EINVAL;
	}

	atomic_dec(&buf->refcount);

	return 0;
}

int bt_ras_rd_buffer_bytes_pull(struct ras_rd_buffer *buf, uint8_t *out_buf, uint16_t max_data_len,
				uint16_t *read_cursor, bool *empty)
{
	uint16_t total_len;
	uint16_t remaining;
	uint16_t pull_len;

	if (buf == NULL || out_buf == NULL || read_cursor == NULL || empty == NULL || !buf->ready) {
		return 0;
	}

	total_len = sizeof(struct ras_ranging_header) + buf->subevent_cursor;
	__ASSERT_NO_MSG(*read_cursor <= total_len);

	remaining = total_len - *read_cursor;
	pull_len = MIN(max_data_len, remaining);

	memcpy(out_buf, &buf->procedure.buf[*read_cursor], pull_len);
	*read_cursor += pull_len;
	*empty = (remaining == pull_len);

	return pull_len;
}
