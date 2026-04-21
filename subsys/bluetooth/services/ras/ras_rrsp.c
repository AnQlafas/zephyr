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
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/byteorder.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/bluetooth/uuid.h>

#include "ras_internal.h"

LOG_MODULE_REGISTER(bt_ras_rrsp, CONFIG_BT_RAS_RRSP_LOG_LEVEL);

#define RRSP_WQ_STACK_SIZE 1024
#define RRSP_WQ_PRIORITY K_PRIO_PREEMPT(K_LOWEST_APPLICATION_THREAD_PRIO)
#define RRSP_CP_RSP_MAX_LEN 3U

K_THREAD_STACK_DEFINE(rrsp_wq_stack_area, RRSP_WQ_STACK_SIZE);
NET_BUF_SIMPLE_DEFINE_STATIC(segment_buf, CONFIG_BT_L2CAP_TX_MTU);

struct bt_ras_rrsp {
	struct bt_conn *conn;
	struct ras_rd_buffer *active_buf;
	struct k_work send_data_work;
	struct k_work cp_work;
	struct k_work status_work;
	struct k_timer cp_timeout;
	struct bt_gatt_indicate_params ranging_data_ind_params;
	struct bt_gatt_indicate_params cp_ind_params;
	struct bt_gatt_indicate_params status_ind_params;
	uint8_t cp_cmd_buf[BT_RAS_CP_WRITE_MAX_LEN];
	uint8_t cp_cmd_len;
	uint8_t cp_rsp_buf[RRSP_CP_RSP_MAX_LEN];
	uint8_t cp_rsp_len;
	uint8_t ready_status_buf[sizeof(uint16_t)];
	uint8_t overwritten_status_buf[sizeof(uint16_t)];
	uint16_t ready_ranging_counter;
	uint16_t overwritten_ranging_counter;
	uint16_t segment_counter;
	uint16_t active_buf_read_cursor;
	bool streaming;
	bool notify_ready;
	bool notify_overwritten;
	bool handle_cp_timeout;
};

static struct bt_ras_rrsp rrsp_pool[CONFIG_BT_RAS_RRSP_MAX_ACTIVE_CONN];
static struct k_work_q rrsp_wq;
static uint32_t ras_optional_features = RAS_FEAT_REALTIME_RD;
extern const struct bt_gatt_service_static ras_rrsp_svc;

static struct bt_ras_rrsp *rrsp_find(struct bt_conn *conn)
{
	for (size_t i = 0; i < ARRAY_SIZE(rrsp_pool); i++) {
		if (rrsp_pool[i].conn == conn) {
			return &rrsp_pool[i];
		}
	}

	return NULL;
}

static void rrsp_reset_active_buffer(struct bt_ras_rrsp *rrsp)
{
	if (rrsp->active_buf != NULL) {
		(void)bt_ras_rd_buffer_release(rrsp->active_buf);
	}

	rrsp->active_buf = NULL;
	rrsp->active_buf_read_cursor = 0U;
	rrsp->segment_counter = 0U;
	rrsp->streaming = false;
}

static ssize_t ras_features_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				 uint16_t len, uint16_t offset)
{
	uint32_t value = sys_cpu_to_le32(ras_optional_features);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

static ssize_t rd_ready_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			     uint16_t len, uint16_t offset)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);
	uint16_t value;

	if (rrsp == NULL) {
		return BT_GATT_ERR(BT_ATT_ERR_READ_NOT_PERMITTED);
	}

	value = sys_cpu_to_le16(rrsp->ready_ranging_counter);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

static ssize_t rd_overwritten_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				   uint16_t len, uint16_t offset)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);
	uint16_t value;

	if (rrsp == NULL) {
		return BT_GATT_ERR(BT_ATT_ERR_READ_NOT_PERMITTED);
	}

	value = sys_cpu_to_le16(rrsp->overwritten_ranging_counter);
	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value, sizeof(value));
}

static int rrsp_cp_indicate(struct bt_ras_rrsp *rrsp)
{
	struct bt_gatt_attr *attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_CP);

	__ASSERT_NO_MSG(attr != NULL);

	if (!bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_INDICATE)) {
		LOG_WRN("Peer is not subscribed to the RAS Control Point");
		return -EINVAL;
	}

	rrsp->cp_ind_params.attr = attr;
	rrsp->cp_ind_params.uuid = NULL;
	rrsp->cp_ind_params.data = rrsp->cp_rsp_buf;
	rrsp->cp_ind_params.len = rrsp->cp_rsp_len;
	rrsp->cp_ind_params.func = NULL;
	rrsp->cp_ind_params.destroy = NULL;

	return bt_gatt_indicate(rrsp->conn, &rrsp->cp_ind_params);
}

static int rrsp_cp_send_rsp_code(struct bt_ras_rrsp *rrsp, enum bt_ras_cp_rsp_code code)
{
	rrsp->cp_rsp_buf[0] = BT_RAS_CP_RSP_OPCODE_RSP_CODE;
	rrsp->cp_rsp_buf[1] = (uint8_t)code;
	rrsp->cp_rsp_len = 2U;

	return rrsp_cp_indicate(rrsp);
}

static int rrsp_cp_send_complete_rd_rsp(struct bt_ras_rrsp *rrsp, uint16_t ranging_counter)
{
	rrsp->cp_rsp_buf[0] = BT_RAS_CP_RSP_OPCODE_COMPLETE_RD_RSP;
	sys_put_le16(ranging_counter, &rrsp->cp_rsp_buf[1]);
	rrsp->cp_rsp_len = 3U;

	return rrsp_cp_indicate(rrsp);
}

static int rrsp_status_send(struct bt_ras_rrsp *rrsp, const struct bt_uuid *uuid, const void *data,
			    uint16_t len)
{
	struct bt_gatt_attr *attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, uuid);

	__ASSERT_NO_MSG(attr != NULL);

	if (bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_INDICATE)) {
		rrsp->status_ind_params.attr = attr;
		rrsp->status_ind_params.uuid = NULL;
		rrsp->status_ind_params.data = data;
		rrsp->status_ind_params.len = len;
		rrsp->status_ind_params.func = NULL;
		rrsp->status_ind_params.destroy = NULL;

		return bt_gatt_indicate(rrsp->conn, &rrsp->status_ind_params);
	}

	if (bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_NOTIFY)) {
		return bt_gatt_notify(rrsp->conn, attr, data, len);
	}

	return -EINVAL;
}

static void rrsp_send_data_work_handler(struct k_work *work);
static void rrsp_cp_work_handler(struct k_work *work);
static void rrsp_status_work_handler(struct k_work *work);
static void rrsp_cp_timeout_handler(struct k_timer *timer);

int bt_ras_rrsp_alloc(struct bt_conn *conn)
{
	struct bt_ras_rrsp *rrsp = NULL;

	if (rrsp_find(conn) != NULL) {
		return -EALREADY;
	}

	for (size_t i = 0; i < ARRAY_SIZE(rrsp_pool); i++) {
		if (rrsp_pool[i].conn == NULL) {
			rrsp = &rrsp_pool[i];
			break;
		}
	}

	if (rrsp == NULL) {
		return -ENOMEM;
	}

	memset(rrsp, 0, sizeof(*rrsp));
	rrsp->conn = bt_conn_ref(conn);
	k_work_init(&rrsp->send_data_work, rrsp_send_data_work_handler);
	k_work_init(&rrsp->cp_work, rrsp_cp_work_handler);
	k_work_init(&rrsp->status_work, rrsp_status_work_handler);
	k_timer_init(&rrsp->cp_timeout, rrsp_cp_timeout_handler, NULL);

	return 0;
}

void bt_ras_rrsp_free(struct bt_conn *conn)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);

	if (rrsp == NULL) {
		return;
	}

	(void)k_work_cancel(&rrsp->send_data_work);
	(void)k_work_cancel(&rrsp->cp_work);
	(void)k_work_cancel(&rrsp->status_work);
	k_timer_stop(&rrsp->cp_timeout);
	k_work_queue_drain(&rrsp_wq, false);
	rrsp_reset_active_buffer(rrsp);

	if (rrsp->conn != NULL) {
		bt_conn_unref(rrsp->conn);
	}

	memset(rrsp, 0, sizeof(*rrsp));
}

static ssize_t cp_write(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			uint16_t len, uint16_t offset, uint8_t flags)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);

	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	if (!bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_INDICATE)) {
		return BT_GATT_ERR(BT_RAS_ATT_ERR_CCC_CONFIG);
	}

	if (rrsp == NULL || k_work_is_pending(&rrsp->cp_work) || len > BT_RAS_CP_WRITE_MAX_LEN) {
		return BT_GATT_ERR(BT_RAS_ATT_ERR_WRITE_REQ_REJECTED);
	}

	memcpy(rrsp->cp_cmd_buf, buf, len);
	rrsp->cp_cmd_len = (uint8_t)len;
	k_work_submit_to_queue(&rrsp_wq, &rrsp->cp_work);

	return len;
}

static void cp_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_DBG("RAS-CP CCC changed: %u", value);
}

static void rd_ready_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_DBG("Ranging Data Ready CCC changed: %u", value);
}

static void rd_overwritten_ccc_cfg_changed(const struct bt_gatt_attr *attr, uint16_t value)
{
	ARG_UNUSED(attr);
	LOG_DBG("Ranging Data Overwritten CCC changed: %u", value);
}

static ssize_t ondemand_rd_ccc_cfg_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					    uint16_t value)
{
	struct bt_gatt_attr *realtime_attr =
		bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_REALTIME_RD);

	ARG_UNUSED(attr);

	if (value == 0U) {
		return sizeof(value);
	}

	if (bt_gatt_is_subscribed(conn, realtime_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return BT_GATT_ERR(BT_RAS_ATT_ERR_CCC_CONFIG);
	}

	return sizeof(value);
}

static ssize_t realtime_rd_ccc_cfg_write_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
					    uint16_t value)
{
	struct bt_gatt_attr *ondemand_attr =
		bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_ONDEMAND_RD);

	ARG_UNUSED(attr);

	if (value == 0U) {
		return sizeof(value);
	}

	if (bt_gatt_is_subscribed(conn, ondemand_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return BT_GATT_ERR(BT_RAS_ATT_ERR_CCC_CONFIG);
	}

	return sizeof(value);
}

BT_GATT_SERVICE_DEFINE(ras_rrsp_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_RANGING_SERVICE),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_FEATURES, BT_GATT_CHRC_READ,
			       BT_GATT_PERM_READ_ENCRYPT, ras_features_read, NULL, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_ONDEMAND_RD,
			       BT_GATT_CHRC_INDICATE | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, ondemand_rd_ccc_cfg_write_cb,
				  BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_REALTIME_RD,
			       BT_GATT_CHRC_INDICATE | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC_WITH_WRITE_CB(NULL, realtime_rd_ccc_cfg_write_cb,
				  BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_CP,
			       BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_INDICATE,
			       BT_GATT_PERM_WRITE_ENCRYPT, NULL, cp_write, NULL),
	BT_GATT_CCC(cp_ccc_cfg_changed, BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_RD_READY,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_INDICATE | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ_ENCRYPT, rd_ready_read, NULL, NULL),
	BT_GATT_CCC(rd_ready_ccc_cfg_changed,
		    BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
	BT_GATT_CHARACTERISTIC(BT_UUID_RAS_RD_OVERWRITTEN,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_INDICATE | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ_ENCRYPT, rd_overwritten_read, NULL, NULL),
	BT_GATT_CCC(rd_overwritten_ccc_cfg_changed,
		    BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT)
);

#if defined(CONFIG_BT_RAS_RRSP_AUTO_ALLOC_INSTANCE)
static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err == 0U) {
		(void)bt_ras_rrsp_alloc(conn);
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	bt_ras_rrsp_free(conn);
}

BT_CONN_CB_DEFINE(bt_ras_rrsp_conn_cb) = {
	.connected = connected,
	.disconnected = disconnected,
};
#endif

static void rrsp_ranging_data_tx_done(struct bt_conn *conn, void *user_data)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);

	ARG_UNUSED(user_data);

	if (rrsp != NULL) {
		k_work_submit_to_queue(&rrsp_wq, &rrsp->send_data_work);
	}
}

static void rrsp_ranging_data_ind_done(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
				       uint8_t err)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);

	ARG_UNUSED(params);
	ARG_UNUSED(err);

	if (rrsp != NULL) {
		k_work_submit_to_queue(&rrsp_wq, &rrsp->send_data_work);
	}
}

static int rrsp_send_ranging_data(struct bt_ras_rrsp *rrsp, struct net_buf_simple *buf)
{
	struct bt_gatt_attr *attr =
		bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_REALTIME_RD);

	if (!bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_ONDEMAND_RD);
	}

	if (attr == NULL ||
	    !bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return -EINVAL;
	}

	if (bt_gatt_is_subscribed(rrsp->conn, attr, BT_GATT_CCC_NOTIFY)) {
		struct bt_gatt_notify_params params = {
			.attr = attr,
			.data = buf->data,
			.len = buf->len,
			.func = rrsp_ranging_data_tx_done,
		};

		return bt_gatt_notify_cb(rrsp->conn, &params);
	}

	rrsp->ranging_data_ind_params.attr = attr;
	rrsp->ranging_data_ind_params.uuid = NULL;
	rrsp->ranging_data_ind_params.data = buf->data;
	rrsp->ranging_data_ind_params.len = buf->len;
	rrsp->ranging_data_ind_params.func = rrsp_ranging_data_ind_done;
	rrsp->ranging_data_ind_params.destroy = NULL;

	return bt_gatt_indicate(rrsp->conn, &rrsp->ranging_data_ind_params);
}

static int rrsp_send_segment(struct bt_ras_rrsp *rrsp)
{
	uint16_t max_data_len;
	struct bt_ras_segment *segment;
	bool first_seg;
	bool last_seg = false;
	int pulled;
	int err;

	__ASSERT_NO_MSG(rrsp->active_buf != NULL);

	max_data_len = bt_gatt_get_mtu(rrsp->conn) - (4U + sizeof(struct bt_ras_seg_header));
	net_buf_simple_reset(&segment_buf);

	segment = net_buf_simple_add(&segment_buf, sizeof(*segment) + max_data_len);
	if (segment == NULL) {
		return -ENOMEM;
	}

	first_seg = (rrsp->active_buf_read_cursor == 0U);
	pulled = bt_ras_rd_buffer_bytes_pull(rrsp->active_buf, segment->data, max_data_len,
					     &rrsp->active_buf_read_cursor, &last_seg);
	if (pulled <= 0) {
		return 0;
	}

	segment->header.first_seg = first_seg;
	segment->header.last_seg = last_seg;
	segment->header.seg_counter = rrsp->segment_counter & BIT_MASK(6);
	net_buf_simple_remove_mem(&segment_buf, max_data_len - pulled);

	err = rrsp_send_ranging_data(rrsp, &segment_buf);
	if (err != 0) {
		rrsp->active_buf_read_cursor -= pulled;
		return err;
	}

	rrsp->segment_counter++;

	if (last_seg) {
		rrsp->streaming = false;

		if (bt_gatt_is_subscribed(rrsp->conn,
					  bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0,
							       BT_UUID_RAS_ONDEMAND_RD),
					  BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
			err = rrsp_cp_send_complete_rd_rsp(rrsp, rrsp->active_buf->ranging_counter);
			if (err != 0) {
				LOG_WRN("Failed to indicate complete ranging-data response (%d)", err);
			}

			k_timer_start(&rrsp->cp_timeout, BT_RAS_ACK_DATA_TIMEOUT, K_NO_WAIT);
		} else {
			rrsp_reset_active_buffer(rrsp);
		}
	}

	return 0;
}

static void rrsp_send_data_work_handler(struct k_work *work)
{
	struct bt_ras_rrsp *rrsp = CONTAINER_OF(work, struct bt_ras_rrsp, send_data_work);
	int err;

	if (!rrsp->streaming || rrsp->active_buf == NULL) {
		return;
	}

	err = rrsp_send_segment(rrsp);
	if (err == -EINVAL || err == -ENOTCONN) {
		LOG_WRN("Stopping RRSP stream (%d)", err);
		rrsp_reset_active_buffer(rrsp);
		return;
	}

	if (err != 0) {
		LOG_WRN("Retrying RRSP segment send (%d)", err);
		k_work_submit_to_queue(&rrsp_wq, &rrsp->send_data_work);
	}
}

static void rrsp_status_work_handler(struct k_work *work)
{
	struct bt_ras_rrsp *rrsp = CONTAINER_OF(work, struct bt_ras_rrsp, status_work);

	if (rrsp->handle_cp_timeout) {
		if (rrsp->active_buf != NULL) {
			rrsp_reset_active_buffer(rrsp);
		}

		rrsp->handle_cp_timeout = false;
	}

	if (rrsp->notify_overwritten) {
		int err;

		sys_put_le16(rrsp->overwritten_ranging_counter, rrsp->overwritten_status_buf);
		err = rrsp_status_send(rrsp, BT_UUID_RAS_RD_OVERWRITTEN, rrsp->overwritten_status_buf,
				       sizeof(rrsp->overwritten_status_buf));
		if (err != 0) {
			LOG_WRN("Failed to send overwritten status (%d)", err);
		}

		rrsp->notify_overwritten = false;
	}

	if (rrsp->notify_ready) {
		int err;

		sys_put_le16(rrsp->ready_ranging_counter, rrsp->ready_status_buf);
		err = rrsp_status_send(rrsp, BT_UUID_RAS_RD_READY, rrsp->ready_status_buf,
				       sizeof(rrsp->ready_status_buf));
		if (err != 0) {
			LOG_WRN("Failed to send ready status (%d)", err);
		}

		rrsp->notify_ready = false;
	}
}

static void rrsp_cp_handle(struct bt_ras_rrsp *rrsp)
{
	struct net_buf_simple req;
	uint8_t opcode;
	uint8_t param_len;
	struct bt_gatt_attr *realtime_attr =
		bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_REALTIME_RD);

	net_buf_simple_init_with_data(&req, rrsp->cp_cmd_buf, rrsp->cp_cmd_len);

	opcode = net_buf_simple_pull_u8(&req);
	param_len = MIN(req.len, BT_RAS_CP_PARAMS_MAX_LEN);

	if (rrsp->streaming) {
		(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_SERVER_BUSY);
		return;
	}

	if (bt_gatt_is_subscribed(rrsp->conn, realtime_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_INVALID_PARAMETER);
		return;
	}

	switch (opcode) {
	case BT_RAS_CP_OPCODE_GET_RD: {
		uint16_t ranging_counter;
		struct bt_gatt_attr *ondemand_attr =
			bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_ONDEMAND_RD);

		if (param_len != sizeof(uint16_t)) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_INVALID_PARAMETER);
			return;
		}

		ranging_counter = net_buf_simple_pull_le16(&req);

		if (!bt_gatt_is_subscribed(rrsp->conn, ondemand_attr,
					   BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_INVALID_PARAMETER);
			return;
		}

		if (rrsp->active_buf != NULL) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_SERVER_BUSY);
			return;
		}

		if (!bt_ras_rd_buffer_ready_check(rrsp->conn, ranging_counter)) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_NO_RECORDS_FOUND);
			return;
		}

		if (rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_SUCCESS) != 0) {
			return;
		}

		rrsp->active_buf = bt_ras_rd_buffer_claim(rrsp->conn, ranging_counter);
		if (rrsp->active_buf == NULL) {
			return;
		}

		rrsp->active_buf_read_cursor = 0U;
		rrsp->segment_counter = 0U;
		rrsp->streaming = true;
		k_work_submit_to_queue(&rrsp_wq, &rrsp->send_data_work);
		return;
	}

	case BT_RAS_CP_OPCODE_ACK_RD: {
		uint16_t ranging_counter;

		if (param_len != sizeof(uint16_t)) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_INVALID_PARAMETER);
			return;
		}

		ranging_counter = net_buf_simple_pull_le16(&req);
		if (rrsp->active_buf == NULL || rrsp->active_buf->ranging_counter != ranging_counter) {
			(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_NO_RECORDS_FOUND);
			return;
		}

		k_timer_stop(&rrsp->cp_timeout);
		rrsp->handle_cp_timeout = false;
		rrsp->active_buf->acked = true;
		rrsp_reset_active_buffer(rrsp);
		(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_SUCCESS);
		return;
	}

	default:
		(void)rrsp_cp_send_rsp_code(rrsp, BT_RAS_CP_RSP_OPCODE_NOT_SUPPORTED);
		return;
	}
}

static void rrsp_cp_work_handler(struct k_work *work)
{
	struct bt_ras_rrsp *rrsp = CONTAINER_OF(work, struct bt_ras_rrsp, cp_work);

	rrsp_cp_handle(rrsp);
}

static void rrsp_cp_timeout_handler(struct k_timer *timer)
{
	struct bt_ras_rrsp *rrsp = CONTAINER_OF(timer, struct bt_ras_rrsp, cp_timeout);

	rrsp->handle_cp_timeout = true;
	k_work_submit_to_queue(&rrsp_wq, &rrsp->status_work);
}

static void rrsp_new_ranging_data(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);
	struct bt_gatt_attr *ondemand_attr;
	struct bt_gatt_attr *realtime_attr;

	if (rrsp == NULL) {
		return;
	}

	ondemand_attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_ONDEMAND_RD);
	if (bt_gatt_is_subscribed(conn, ondemand_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		rrsp->ready_ranging_counter = ranging_counter;
		rrsp->notify_ready = true;
		k_work_submit_to_queue(&rrsp_wq, &rrsp->status_work);
		return;
	}

	realtime_attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_REALTIME_RD);
	if (!bt_gatt_is_subscribed(conn, realtime_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return;
	}

	if (rrsp->streaming) {
		LOG_DBG("Dropping new ranging data while RRSP is busy");
		return;
	}

	rrsp->active_buf = bt_ras_rd_buffer_claim(conn, ranging_counter);
	if (rrsp->active_buf == NULL) {
		return;
	}

	rrsp->active_buf_read_cursor = 0U;
	rrsp->segment_counter = 0U;
	rrsp->streaming = true;
	k_work_submit_to_queue(&rrsp_wq, &rrsp->send_data_work);
}

static void rrsp_ranging_data_overwritten(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct bt_ras_rrsp *rrsp = rrsp_find(conn);
	struct bt_gatt_attr *ondemand_attr;

	if (rrsp == NULL) {
		return;
	}

	ondemand_attr = bt_gatt_find_by_uuid(ras_rrsp_svc.attrs, 0, BT_UUID_RAS_ONDEMAND_RD);
	if (!bt_gatt_is_subscribed(conn, ondemand_attr, BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) {
		return;
	}

	rrsp->overwritten_ranging_counter = ranging_counter;
	rrsp->notify_overwritten = true;
	k_work_submit_to_queue(&rrsp_wq, &rrsp->status_work);
}

static struct bt_ras_rd_buffer_cb rd_buffer_callbacks = {
	.new_ranging_data_received = rrsp_new_ranging_data,
	.ranging_data_overwritten = rrsp_ranging_data_overwritten,
};

static int bt_ras_rrsp_init(void)
{
	static const struct k_work_queue_config cfg = {
		.name = "bt_ras_rrsp",
	};

	k_work_queue_init(&rrsp_wq);
	k_work_queue_start(&rrsp_wq, rrsp_wq_stack_area, K_THREAD_STACK_SIZEOF(rrsp_wq_stack_area),
			   RRSP_WQ_PRIORITY, &cfg);
	bt_ras_rd_buffer_cb_register(&rd_buffer_callbacks);

	return 0;
}

SYS_INIT(bt_ras_rrsp_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
