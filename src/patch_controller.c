/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file patch_controller.c
 * @brief Asynchronous MIDI-CI patch controller and Program Change navigator.
 *
 * Coordinates Discovery, Property Exchange queries (``DeviceInfo``,
 * ``ChannelList``, ``ProgramList``), live ``ChannelList`` subscription
 * notifications, and Bank Select + Program Change transmission via
 * ``<zephyr/audio/midi_port.h>`` on a dedicated Zephyr workqueue.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include "patch_controller.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/audio/midi.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(patch_controller, LOG_LEVEL_INF);

/** @brief 7-bit MIDI data mask. */
#define MIDI_DATA_MASK			0x7FU
#define MIDI_PORT_DATA_MASK		MIDI_DATA_MASK

/** @brief 1-based MIDI channel bounds (1..16). */
#define MIDI_PORT_CHANNEL_MIN		1U
#define MIDI_PORT_CHANNEL_MAX		16U

/** @brief 4-bit MIDI channel mask (0..15). */
#define MIDI_CHANNEL_MASK		0x0FU

/** @brief Transmit a MIDI 1.0 Control Change via the active explorer transport. */
static int send_cc(struct patch_controller *ctrl, uint8_t channel_1based,
		   uint8_t cc, uint8_t value)
{
	uint8_t ch0 = 0U;
	struct midi_ump ump;

	if (channel_1based >= 1U) {
		ch0 = (uint8_t)((channel_1based - 1U) & MIDI_CHANNEL_MASK);
	}

	ump = UMP_MIDI1_CHANNEL_VOICE(MIDI_CI_UMP_GROUP,
				      UMP_MIDI_CONTROL_CHANGE,
				      ch0, cc & MIDI_DATA_MASK,
				      value & MIDI_DATA_MASK);
	return midi_ci_explorer_send_ump(ctrl->explorer, ump);
}

/** @brief Transmit a MIDI 1.0 Program Change via the active explorer transport. */
static int send_program_change(struct patch_controller *ctrl,
			       uint8_t channel_1based, uint8_t pc)
{
	uint8_t ch0 = 0U;
	struct midi_ump ump;

	if (channel_1based >= 1U) {
		ch0 = (uint8_t)((channel_1based - 1U) & MIDI_CHANNEL_MASK);
	}

	ump = UMP_MIDI1_CHANNEL_VOICE(MIDI_CI_UMP_GROUP,
				      UMP_MIDI_PROGRAM_CHANGE,
				      ch0, pc & MIDI_DATA_MASK, 0U);
	return midi_ci_explorer_send_ump(ctrl->explorer, ump);
}

/** @brief Debounce delay before re-fetching ChannelList after a notify push. */
#define PATCH_CTRL_NOTIFY_DEBOUNCE_MS	80U

/** @brief Settle delay after Invalidate MUID before sending Discovery. */
#define PATCH_CTRL_MUID_SETTLE_MS	50U

/** @brief MIDI Bank Select MSB controller number. */
#define MIDI_CC_BANK_SELECT_MSB		0U

/** @brief MIDI Bank Select LSB controller number. */
#define MIDI_CC_BANK_SELECT_LSB		32U

/** @brief Number of ProgramList entries fetched per page when matching title. */
#define PATCH_CTRL_SCAN_PAGE_SIZE	8U

/** @brief Maximum number of entries scanned when resolving title -> index. */
#define PATCH_CTRL_MAX_SCAN_ENTRIES	64U

/** @brief Fallback Program Change range when ProgramList is unavailable. */
#define PATCH_CTRL_FALLBACK_PC_COUNT	128U

/** @brief Default 1-based MIDI channel if ChannelList omits channel. */
#define PATCH_CTRL_DEFAULT_CHANNEL	1U

/** @brief Dedicated stack for the patch controller workqueue thread. */
K_THREAD_STACK_DEFINE(patch_ctrl_workq_stack, PATCH_CTRL_WORKQ_STACK_SIZE);

/**
 * @brief Locate the value position for a JSON key inside a JSON string.
 *
 * Searches for ``"<key>"`` followed by optional whitespace and ``:``.
 *
 * @param json NUL-terminated JSON text.
 * @param key  Unquoted JSON object key name.
 * @return Pointer to the first non-whitespace character of the value, or NULL.
 */
static const char *json_find_value(const char *json, const char *key)
{
	char pattern[40];
	const char *pos;
	size_t pat_len;
	int written;

	if (json == NULL || key == NULL) {
		return NULL;
	}

	written = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	if (written <= 0 || (size_t)written >= sizeof(pattern)) {
		return NULL;
	}
	pat_len = (size_t)written;

	pos = json;
	while (true) {
		pos = strstr(pos, pattern);
		if (pos == NULL) {
			return NULL;
		}
		pos += pat_len;

		while (*pos == ' ' || *pos == '\t' || *pos == '\r' ||
		       *pos == '\n') {
			pos++;
		}
		if (*pos == ':') {
			pos++;
			while (*pos == ' ' || *pos == '\t' || *pos == '\r' ||
			       *pos == '\n') {
				pos++;
			}
			return pos;
		}
	}
}

/**
 * @brief Extract a JSON string value for @p key into @p out.
 *
 * @param json     NUL-terminated JSON text.
 * @param key      Key name to look up.
 * @param out      Destination buffer.
 * @param out_size Capacity of @p out in bytes.
 * @return true if found and copied, false otherwise.
 */
static bool json_extract_string(const char *json, const char *key,
				char *out, size_t out_size)
{
	const char *p;
	size_t idx = 0U;

	if (out == NULL || out_size == 0U) {
		return false;
	}

	p = json_find_value(json, key);
	if (p == NULL || *p != '"') {
		return false;
	}
	p++;

	while (*p != '\0' && *p != '"') {
		if (*p == '\\' && p[1] != '\0') {
			p++;
		}
		if (idx + 1U < out_size) {
			out[idx++] = *p;
		}
		p++;
	}

	out[idx] = '\0';
	return true;
}

/**
 * @brief Extract a non-negative integer value for @p key.
 *
 * @param json    NUL-terminated JSON text.
 * @param key     Key name to look up.
 * @param out_val Destination integer pointer.
 * @return true if found and parsed, false otherwise.
 */
static bool json_extract_uint(const char *json, const char *key,
			      uint32_t *out_val)
{
	const char *p;
	char *endp = NULL;
	unsigned long val;

	if (out_val == NULL) {
		return false;
	}

	p = json_find_value(json, key);
	if (p == NULL || !isdigit((unsigned char)*p)) {
		return false;
	}

	val = strtoul(p, &endp, 10);
	if (endp == p) {
		return false;
	}

	*out_val = (uint32_t)val;
	return true;
}

/**
 * @brief Extract a 3-element ``"bankPC": [msb, lsb, pc]`` JSON array.
 *
 * @param json    NUL-terminated JSON text.
 * @param out_msb Destination for Bank Select MSB (0..127).
 * @param out_lsb Destination for Bank Select LSB (0..127).
 * @param out_pc  Destination for Program Change (0..127).
 * @return true if all three integers were parsed, false otherwise.
 */
static bool json_extract_bank_pc(const char *json, uint8_t *out_msb,
				 uint8_t *out_lsb, uint8_t *out_pc)
{
	const char *p;
	char *endp = NULL;
	unsigned long vals[3];
	int i;

	p = json_find_value(json, "bankPC");
	if (p == NULL || *p != '[') {
		return false;
	}
	p++;

	for (i = 0; i < 3; i++) {
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (!isdigit((unsigned char)*p)) {
			return false;
		}
		vals[i] = strtoul(p, &endp, 10);
		if (endp == p) {
			return false;
		}
		p = endp;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			p++;
		}
		if (i < 2) {
			if (*p != ',') {
				return false;
			}
			p++;
		}
	}

	*out_msb = (uint8_t)(vals[0] & MIDI_PORT_DATA_MASK);
	*out_lsb = (uint8_t)(vals[1] & MIDI_PORT_DATA_MASK);
	*out_pc = (uint8_t)(vals[2] & MIDI_PORT_DATA_MASK);
	return true;
}

/**
 * @brief Format the auxiliary status line inside ``ctrl->view``.
 *
 * Caller must hold ``ctrl->lock``.
 */
static void update_status_line_locked(struct patch_controller *ctrl)
{
	if (!ctrl->view.connected) {
		return;
	}

	if (ctrl->view.program_count > 0U) {
		(void)snprintf(ctrl->view.status_line,
			       sizeof(ctrl->view.status_line),
			       "CH %u  |  %u / %u  |  PC %u",
			       (unsigned int)ctrl->view.midi_channel,
			       (unsigned int)(ctrl->view.program_index + 1U),
			       (unsigned int)ctrl->view.program_count,
			       (unsigned int)ctrl->program_num);
	} else {
		(void)snprintf(ctrl->view.status_line,
			       sizeof(ctrl->view.status_line),
			       "CH %u  |  PC %u",
			       (unsigned int)ctrl->view.midi_channel,
			       (unsigned int)ctrl->program_num);
	}
}

/**
 * @brief Build ProgramList extra_json query string with optional resId.
 */
static void build_program_list_query(const struct patch_controller *ctrl,
				     uint16_t offset, uint16_t limit,
				     char *out, size_t out_size)
{
	if (ctrl->prog_res_id[0] != '\0') {
		(void)snprintf(out, out_size,
			       "{\"resId\":\"%s\",\"offset\":%u,\"limit\":%u}",
			       ctrl->prog_res_id, (unsigned int)offset,
			       (unsigned int)limit);
	} else {
		(void)snprintf(out, out_size, "{\"offset\":%u,\"limit\":%u}",
			       (unsigned int)offset, (unsigned int)limit);
	}
}

/**
 * @brief Fetch ChannelList and update patch name, channel, and bank/PC.
 *
 * @param ctrl Controller instance.
 * @return 0 on success, or negative errno on failure.
 */
static int fetch_channel_list(struct patch_controller *ctrl)
{
	struct midi_ci_pe_response resp;
	char title[PATCH_CTRL_NAME_TEXT_LEN];
	char res_id[PATCH_CTRL_RES_ID_LEN];
	uint32_t ch = PATCH_CTRL_DEFAULT_CHANNEL;
	uint8_t msb = 0U;
	uint8_t lsb = 0U;
	uint8_t pc = 0U;
	bool has_title;
	bool has_bank_pc;
	bool has_res_id;
	int ret;

	ret = midi_ci_explorer_pe_get(ctrl->explorer, "ChannelList", NULL,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_WRN("PE Get ChannelList failed: %d", ret);
		return ret;
	}

	has_title = json_extract_string(resp.body, "programTitle",
					title, sizeof(title));
	(void)json_extract_uint(resp.body, "channel", &ch);
	has_bank_pc = json_extract_bank_pc(resp.body, &msb, &lsb, &pc);
	has_res_id = json_extract_string(resp.body, "resId",
					 res_id, sizeof(res_id));

	if (ch < MIDI_PORT_CHANNEL_MIN || ch > MIDI_PORT_CHANNEL_MAX) {
		ch = PATCH_CTRL_DEFAULT_CHANNEL;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.midi_channel = (uint8_t)ch;
	if (has_title) {
		(void)snprintf(ctrl->view.patch_name,
			       sizeof(ctrl->view.patch_name), "%s", title);
	}
	if (has_bank_pc) {
		ctrl->bank_msb = msb;
		ctrl->bank_lsb = lsb;
		ctrl->program_num = pc;
		ctrl->view.program_index = pc;
	}
	if (has_res_id) {
		(void)snprintf(ctrl->prog_res_id, sizeof(ctrl->prog_res_id),
			       "%s", res_id);
	}
	update_status_line_locked(ctrl);
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);

	return 0;
}

/**
 * @brief Fetch X-ParameterList and populate knob names and CC numbers.
 */
static void fetch_parameter_list(struct patch_controller *ctrl)
{
	struct midi_ci_pe_response resp;
	const char *cursor;
	uint8_t idx = 0U;
	int ret;

	ret = midi_ci_explorer_pe_get(ctrl->explorer, "X-ParameterList", NULL,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_WRN("PE Get X-ParameterList failed: %d", ret);
		return;
	}

	cursor = resp.body;
	k_mutex_lock(&ctrl->lock, K_FOREVER);
	memset(ctrl->view.knobs, 0, sizeof(ctrl->view.knobs));

	while (cursor != NULL && idx < PATCH_CTRL_MAX_KNOBS) {
		const char *obj_start = strchr(cursor, '{');
		const char *obj_end;
		char name[PATCH_CTRL_KNOB_NAME_LEN];
		uint32_t cc = 0U;

		if (obj_start == NULL) {
			break;
		}
		obj_end = strchr(obj_start, '}');

		if (json_extract_string(obj_start, "name", name, sizeof(name))) {
			(void)snprintf(ctrl->view.knobs[idx].name,
				       sizeof(ctrl->view.knobs[idx].name),
				       "%s", name);
		}
		if (json_extract_uint(obj_start, "controlcc", &cc)) {
			ctrl->view.knobs[idx].control_cc =
				(uint8_t)(cc & MIDI_PORT_DATA_MASK);
			ctrl->view.knobs[idx].valid = true;
		}

		idx++;
		if (obj_end == NULL) {
			break;
		}
		cursor = obj_end + 1;
	}

	ctrl->view.knob_count = idx;
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief Fetch X-ProgramEdit and populate live knob values and display strings.
 */
static void fetch_program_edit(struct patch_controller *ctrl)
{
	struct midi_ci_pe_response resp;
	const char *cursor;
	uint8_t idx = 0U;
	int ret;

	ret = midi_ci_explorer_pe_get(ctrl->explorer, "X-ProgramEdit", NULL,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_WRN("PE Get X-ProgramEdit failed: %d", ret);
		return;
	}

	cursor = json_find_value(resp.body, "currentValues");
	if (cursor == NULL) {
		cursor = resp.body;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);

	while (cursor != NULL && idx < PATCH_CTRL_MAX_KNOBS) {
		const char *obj_start = strchr(cursor, '{');
		const char *obj_end;
		char name[PATCH_CTRL_KNOB_NAME_LEN];
		char disp[PATCH_CTRL_KNOB_DISP_LEN];
		char unit[PATCH_CTRL_KNOB_UNIT_LEN];
		uint32_t val = 0U;

		if (obj_start == NULL) {
			break;
		}
		obj_end = strchr(obj_start, '}');

		if (json_extract_string(obj_start, "name", name, sizeof(name))) {
			(void)snprintf(ctrl->view.knobs[idx].name,
				       sizeof(ctrl->view.knobs[idx].name),
				       "%s", name);
		}
		if (json_extract_uint(obj_start, "value", &val)) {
			ctrl->view.knobs[idx].value =
				(uint8_t)(val & MIDI_PORT_DATA_MASK);
		}
		if (json_extract_string(obj_start, "displayValue",
					disp, sizeof(disp))) {
			(void)snprintf(ctrl->view.knobs[idx].display_value,
				       sizeof(ctrl->view.knobs[idx].display_value),
				       "%s", disp);
		}
		if (json_extract_string(obj_start, "displayUnit",
					unit, sizeof(unit))) {
			(void)snprintf(ctrl->view.knobs[idx].display_unit,
				       sizeof(ctrl->view.knobs[idx].display_unit),
				       "%s", unit);
		}

		idx++;
		if (obj_end == NULL) {
			break;
		}
		cursor = obj_end + 1;
	}

	if (idx > ctrl->view.knob_count) {
		ctrl->view.knob_count = idx;
	}
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief Fetch one page of ProgramList entries into ctrl->view.list_entries.
 */
static void fetch_list_page(struct patch_controller *ctrl, uint16_t offset)
{
	struct midi_ci_pe_response resp;
	char extra[96];
	const char *cursor;
	uint32_t total = 0U;
	uint8_t idx = 0U;
	int ret;

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.list_loading = true;
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);

	build_program_list_query(ctrl, offset, PATCH_CTRL_LIST_PAGE_SIZE,
				 extra, sizeof(extra));
	ret = midi_ci_explorer_pe_get(ctrl->explorer, "ProgramList", extra,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_WRN("PE Get ProgramList page @%u failed: %d",
			(unsigned int)offset, ret);
		k_mutex_lock(&ctrl->lock, K_FOREVER);
		ctrl->view.list_loading = false;
		ctrl->view.revision++;
		k_mutex_unlock(&ctrl->lock);
		return;
	}

	(void)json_extract_uint(resp.header, "totalCount", &total);

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	memset(ctrl->view.list_entries, 0, sizeof(ctrl->view.list_entries));
	ctrl->view.list_offset = offset;
	if (total > 0U) {
		ctrl->view.program_count = (uint16_t)total;
	}

	cursor = resp.body;
	while (cursor != NULL && idx < PATCH_CTRL_LIST_PAGE_SIZE) {
		const char *obj_start = strchr(cursor, '{');
		const char *obj_end;
		struct patch_list_entry *e = &ctrl->view.list_entries[idx];

		if (obj_start == NULL) {
			break;
		}
		obj_end = strchr(obj_start, '}');

		if (json_extract_string(obj_start, "title",
					e->title, sizeof(e->title))) {
			(void)json_extract_bank_pc(obj_start, &e->bank_msb,
						   &e->bank_lsb,
						   &e->program_num);
			e->index = (uint16_t)(offset + idx);
			e->valid = true;
			idx++;
		}

		if (obj_end == NULL) {
			break;
		}
		cursor = obj_end + 1;
	}

	ctrl->view.list_count = idx;
	ctrl->view.list_loading = false;
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief Work handler fetching the requested ProgramList page.
 */
static void list_work_handler(struct k_work *work)
{
	struct patch_controller *ctrl =
		CONTAINER_OF(work, struct patch_controller, list_work);
	uint16_t offset;
	bool connected;

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	offset = ctrl->requested_list_offset;
	connected = ctrl->view.connected;
	k_mutex_unlock(&ctrl->lock);

	if (!connected) {
		return;
	}

	fetch_list_page(ctrl, offset);
}

/**
 * @brief Resolve total ProgramList count and match current title to an index.
 */
static void sync_program_list_index(struct patch_controller *ctrl)
{
	struct midi_ci_pe_response resp;
	char extra[96];
	char target_name[PATCH_CTRL_NAME_TEXT_LEN];
	uint32_t total = 0U;
	uint16_t max_scan;
	uint16_t offset;
	bool found = false;
	int ret;

	build_program_list_query(ctrl, 0U, 1U, extra, sizeof(extra));
	ret = midi_ci_explorer_pe_get(ctrl->explorer, "ProgramList", extra,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		LOG_WRN("PE Get ProgramList probe failed: %d", ret);
		return;
	}

	(void)json_extract_uint(resp.header, "totalCount", &total);

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.program_count = (uint16_t)total;
	(void)snprintf(target_name, sizeof(target_name), "%s",
		       ctrl->view.patch_name);
	update_status_line_locked(ctrl);
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);

	if (total == 0U || target_name[0] == '\0') {
		return;
	}

	max_scan = (uint16_t)total;
	if (max_scan > PATCH_CTRL_MAX_SCAN_ENTRIES) {
		max_scan = PATCH_CTRL_MAX_SCAN_ENTRIES;
	}

	for (offset = 0U; offset < max_scan && !found;
	     offset += PATCH_CTRL_SCAN_PAGE_SIZE) {
		const char *cursor;
		uint16_t idx_in_page = 0U;

		build_program_list_query(ctrl, offset,
					 PATCH_CTRL_SCAN_PAGE_SIZE,
					 extra, sizeof(extra));
		ret = midi_ci_explorer_pe_get(ctrl->explorer, "ProgramList",
					      extra, &resp,
					      MIDI_CI_DEFAULT_TIMEOUT_MS);
		if (ret != 0) {
			break;
		}

		cursor = resp.body;
		while (cursor != NULL) {
			char entry_title[PATCH_CTRL_NAME_TEXT_LEN];
			uint8_t msb = 0U;
			uint8_t lsb = 0U;
			uint8_t pc = 0U;
			const char *next_obj;

			next_obj = strchr(cursor, '{');
			if (next_obj == NULL) {
				break;
			}
			if (json_extract_string(next_obj, "title",
						entry_title,
						sizeof(entry_title))) {
				if (strcmp(entry_title, target_name) == 0) {
					(void)json_extract_bank_pc(next_obj,
								   &msb, &lsb,
								   &pc);
					k_mutex_lock(&ctrl->lock, K_FOREVER);
					ctrl->view.program_index =
						(uint16_t)(offset + idx_in_page);
					ctrl->bank_msb = msb;
					ctrl->bank_lsb = lsb;
					ctrl->program_num = pc;
					update_status_line_locked(ctrl);
					ctrl->view.revision++;
					k_mutex_unlock(&ctrl->lock);
					found = true;
					break;
				}
			}
			idx_in_page++;
			cursor = strchr(next_obj, '}');
			if (cursor != NULL) {
				cursor++;
			}
		}
	}
}

/**
 * @brief Work handler executing full Discovery, DeviceInfo, ChannelList, and
 *        ChannelList subscription.
 */
static void sync_work_handler(struct k_work *work)
{
	struct patch_controller *ctrl =
		CONTAINER_OF(work, struct patch_controller, sync_work);
	struct midi_ci_peer_info peer;
	struct midi_ci_pe_caps caps;
	struct midi_ci_pe_response resp;
	char family[32];
	char version[16];
	char sub_id[PATCH_CTRL_SUB_ID_LEN];
	bool was_connected;
	int ret;

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	was_connected = ctrl->view.connected;
	ctrl->view.busy = true;
	ctrl->chlst_sub_id[0] = '\0';
	ctrl->param_sub_id[0] = '\0';
	ctrl->prog_res_id[0] = '\0';
	(void)snprintf(ctrl->view.status_line, sizeof(ctrl->view.status_line),
		       "Discovering MIDI-CI synth...");
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);

	if (was_connected) {
		(void)midi_ci_explorer_reset_muid(ctrl->explorer);
		k_sleep(K_MSEC(PATCH_CTRL_MUID_SETTLE_MS));
	}

	ret = midi_ci_explorer_discover(ctrl->explorer, MIDI2_CI_VERSION_2,
					&peer, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret != 0) {
		ret = midi_ci_explorer_discover(ctrl->explorer,
						MIDI2_CI_VERSION_1, &peer,
						MIDI_CI_DEFAULT_TIMEOUT_MS);
	}

	if (ret != 0) {
		k_mutex_lock(&ctrl->lock, K_FOREVER);
		ctrl->view.connected = false;
		ctrl->view.busy = false;
		(void)snprintf(ctrl->view.synth_info,
			       sizeof(ctrl->view.synth_info),
			       "MIDI-CI Offline");
		(void)snprintf(ctrl->view.patch_name,
			       sizeof(ctrl->view.patch_name),
			       "No Synth Found");
		(void)snprintf(ctrl->view.status_line,
			       sizeof(ctrl->view.status_line),
			       "Check DIN5 cables and tap SYNC");
		ctrl->view.revision++;
		k_mutex_unlock(&ctrl->lock);
		return;
	}

	if ((peer.ci_category & MIDI2_CI_CAT_PROPERTY_EXCHANGE) == 0U) {
		LOG_WRN("Peer MUID 0x%07X does not support Property Exchange (0x%02X)",
			peer.muid, peer.ci_category);
		k_mutex_lock(&ctrl->lock, K_FOREVER);
		ctrl->view.connected = false;
		ctrl->view.busy = false;
		(void)snprintf(ctrl->view.synth_info,
			       sizeof(ctrl->view.synth_info),
			       "MUID 0x%07X", peer.muid);
		(void)snprintf(ctrl->view.patch_name,
			       sizeof(ctrl->view.patch_name),
			       "No PE Support");
		(void)snprintf(ctrl->view.status_line,
			       sizeof(ctrl->view.status_line),
			       "Peer advertised PE=0  |  tap SYNC");
		ctrl->view.revision++;
		k_mutex_unlock(&ctrl->lock);
		return;
	}

	(void)midi_ci_explorer_pe_cap(ctrl->explorer, &caps,
				      MIDI_CI_DEFAULT_TIMEOUT_MS);

	family[0] = '\0';
	version[0] = '\0';
	if (midi_ci_explorer_pe_get(ctrl->explorer, "DeviceInfo", NULL,
				    &resp, MIDI_CI_DEFAULT_TIMEOUT_MS) == 0) {
		(void)json_extract_string(resp.body, "family",
					  family, sizeof(family));
		(void)json_extract_string(resp.body, "version",
					  version, sizeof(version));
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.connected = true;
	if (family[0] != '\0' && version[0] != '\0') {
		(void)snprintf(ctrl->view.synth_info,
			       sizeof(ctrl->view.synth_info),
			       "KORG %s  v%s", family, version);
	} else if (family[0] != '\0') {
		(void)snprintf(ctrl->view.synth_info,
			       sizeof(ctrl->view.synth_info),
			       "%s", family);
	} else {
		(void)snprintf(ctrl->view.synth_info,
			       sizeof(ctrl->view.synth_info),
			       "MUID 0x%07X", peer.muid);
	}
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);

	(void)fetch_channel_list(ctrl);
	sync_program_list_index(ctrl);
	fetch_parameter_list(ctrl);
	fetch_program_edit(ctrl);
	fetch_list_page(ctrl,
			(uint16_t)((ctrl->view.program_index /
				    PATCH_CTRL_LIST_PAGE_SIZE) *
				   PATCH_CTRL_LIST_PAGE_SIZE));

	if (midi_ci_explorer_pe_subscribe(ctrl->explorer, "ChannelList", NULL,
					  &resp,
					  MIDI_CI_DEFAULT_TIMEOUT_MS) == 0) {
		if (json_extract_string(resp.header, "subscribeId",
					sub_id, sizeof(sub_id))) {
			k_mutex_lock(&ctrl->lock, K_FOREVER);
			(void)snprintf(ctrl->chlst_sub_id,
				       sizeof(ctrl->chlst_sub_id),
				       "%s", sub_id);
			k_mutex_unlock(&ctrl->lock);
			LOG_INF("Subscribed to ChannelList (id=%s)", sub_id);
		}
	}

	if (midi_ci_explorer_pe_subscribe(ctrl->explorer, "X-ProgramEdit", NULL,
					  &resp,
					  MIDI_CI_DEFAULT_TIMEOUT_MS) == 0) {
		if (json_extract_string(resp.header, "subscribeId",
					sub_id, sizeof(sub_id))) {
			k_mutex_lock(&ctrl->lock, K_FOREVER);
			(void)snprintf(ctrl->param_sub_id,
				       sizeof(ctrl->param_sub_id),
				       "%s", sub_id);
			k_mutex_unlock(&ctrl->lock);
			LOG_INF("Subscribed to X-ProgramEdit (id=%s)", sub_id);
		}
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.busy = false;
	update_status_line_locked(ctrl);
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief Debounced work handler refreshing ChannelList after a notify push.
 */
static void refresh_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct patch_controller *ctrl =
		CONTAINER_OF(dwork, struct patch_controller, refresh_work);

	(void)fetch_channel_list(ctrl);
	fetch_parameter_list(ctrl);
	fetch_program_edit(ctrl);
}

/**
 * @brief Work handler stepping to the previous or next program via MIDI 1.0
 *        Bank Select + Program Change.
 */
static void step_work_handler(struct k_work *work)
{
	struct patch_controller *ctrl =
		CONTAINER_OF(work, struct patch_controller, step_work);
	struct midi_ci_pe_response resp;
	char extra[96];
	char next_title[PATCH_CTRL_NAME_TEXT_LEN];
	int32_t delta;
	int32_t next_idx;
	uint16_t count;
	uint8_t channel;
	uint8_t msb;
	uint8_t lsb;
	uint8_t pc;
	bool connected;
	bool got_entry = false;

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	delta = ctrl->pending_delta;
	ctrl->pending_delta = 0;
	connected = ctrl->view.connected;
	channel = ctrl->view.midi_channel;
	count = ctrl->view.program_count;
	msb = ctrl->bank_msb;
	lsb = ctrl->bank_lsb;
	pc = ctrl->program_num;

	if (count == 0U) {
		count = PATCH_CTRL_FALLBACK_PC_COUNT;
	}
	next_idx = ((int32_t)ctrl->view.program_index + delta) % (int32_t)count;
	if (next_idx < 0) {
		next_idx += (int32_t)count;
	}
	k_mutex_unlock(&ctrl->lock);

	if (delta == 0) {
		return;
	}

	if (!connected) {
		patch_controller_request_sync(ctrl);
		return;
	}

	next_title[0] = '\0';
	if (ctrl->view.program_count > 0U) {
		build_program_list_query(ctrl, (uint16_t)next_idx, 1U,
					 extra, sizeof(extra));
		if (midi_ci_explorer_pe_get(ctrl->explorer, "ProgramList",
					    extra, &resp,
					    MIDI_CI_DEFAULT_TIMEOUT_MS) == 0) {
			(void)json_extract_string(resp.body, "title",
						  next_title,
						  sizeof(next_title));
			if (json_extract_bank_pc(resp.body, &msb, &lsb, &pc)) {
				got_entry = true;
			}
		}
	}

	if (!got_entry) {
		pc = (uint8_t)(next_idx & MIDI_DATA_MASK);
	}

	(void)send_cc(ctrl, channel, MIDI_CC_BANK_SELECT_MSB, msb);
	(void)send_cc(ctrl, channel, MIDI_CC_BANK_SELECT_LSB, lsb);
	(void)send_program_change(ctrl, channel, pc);

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->view.program_index = (uint16_t)next_idx;
	ctrl->bank_msb = msb;
	ctrl->bank_lsb = lsb;
	ctrl->program_num = pc;
	if (next_title[0] != '\0') {
		(void)snprintf(ctrl->view.patch_name,
			       sizeof(ctrl->view.patch_name),
			       "%s", next_title);
	}
	update_status_line_locked(ctrl);
	ctrl->view.revision++;
	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief Apply an RFC 6901 JSON Pointer partial update for X-ProgramEdit.
 *
 * Parses keys of the form ``/currentValues/<0..3>/value``,
 * ``/currentValues/<0..3>/displayValue``, and
 * ``/currentValues/<0..3>/displayUnit`` directly from @p body.
 */
static void apply_partial_param_update(struct patch_controller *ctrl,
				       const char *body)
{
	uint8_t idx;
	uint8_t limit;
	bool updated = false;

	if (body == NULL || body[0] == '\0') {
		return;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);

	limit = ctrl->view.knob_count;
	if (limit == 0U || limit > PATCH_CTRL_MAX_KNOBS) {
		limit = PATCH_CTRL_MAX_KNOBS;
	}

	for (idx = 0U; idx < limit; idx++) {
		char key[40];
		char str_val[PATCH_CTRL_KNOB_DISP_LEN];
		char unit_val[PATCH_CTRL_KNOB_UNIT_LEN];
		uint32_t num_val = 0U;

		(void)snprintf(key, sizeof(key), "/currentValues/%u/value",
			       (unsigned int)idx);
		if (json_extract_uint(body, key, &num_val)) {
			ctrl->view.knobs[idx].value =
				(uint8_t)(num_val & MIDI_PORT_DATA_MASK);
			updated = true;
		}

		(void)snprintf(key, sizeof(key),
			       "/currentValues/%u/displayValue",
			       (unsigned int)idx);
		if (json_extract_string(body, key, str_val, sizeof(str_val))) {
			(void)snprintf(ctrl->view.knobs[idx].display_value,
				       sizeof(ctrl->view.knobs[idx].display_value),
				       "%s", str_val);
			updated = true;
		}

		(void)snprintf(key, sizeof(key),
			       "/currentValues/%u/displayUnit",
			       (unsigned int)idx);
		if (json_extract_string(body, key, unit_val,
					sizeof(unit_val))) {
			(void)snprintf(ctrl->view.knobs[idx].display_unit,
				       sizeof(ctrl->view.knobs[idx].display_unit),
				       "%s", unit_val);
			updated = true;
		}
	}

	if (updated) {
		ctrl->view.revision++;
	}

	k_mutex_unlock(&ctrl->lock);
}

/**
 * @brief RX-thread callback invoked when an unsolicited PE notification arrives.
 *
 * Handles live ``"command":"partial"`` JSON Pointer knob updates inline and
 * defers ``"command":"notify"`` invalidations to ``ctrl->work_q`` with a short
 * debounce so rapid patch turns coalesce cleanly.
 */
static void on_explorer_notify(const char *header, size_t header_len,
			       const char *body, size_t body_len,
			       void *user_data)
{
	struct patch_controller *ctrl = (struct patch_controller *)user_data;
	char sub_id[PATCH_CTRL_SUB_ID_LEN];
	char cmd[16];
	bool is_chlst = false;
	bool is_param = false;

	ARG_UNUSED(header_len);
	ARG_UNUSED(body_len);

	if (ctrl == NULL || header == NULL) {
		return;
	}

	if (!json_extract_string(header, "subscribeId",
				 sub_id, sizeof(sub_id))) {
		return;
	}

	cmd[0] = '\0';
	(void)json_extract_string(header, "command", cmd, sizeof(cmd));

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	if (ctrl->chlst_sub_id[0] != '\0' &&
	    strcmp(sub_id, ctrl->chlst_sub_id) == 0) {
		is_chlst = true;
	}
	if (ctrl->param_sub_id[0] != '\0' &&
	    strcmp(sub_id, ctrl->param_sub_id) == 0) {
		is_param = true;
	}
	k_mutex_unlock(&ctrl->lock);

	if (is_param && strcmp(cmd, "partial") == 0) {
		apply_partial_param_update(ctrl, body);
		return;
	}

	if (is_chlst || is_param) {
		(void)k_work_reschedule_for_queue(
			&ctrl->work_q, &ctrl->refresh_work,
			K_MSEC(PATCH_CTRL_NOTIFY_DEBOUNCE_MS));
	}
}

/**
 * @brief RX-thread callback invoked on incoming MIDI 1.0 Control Change.
 *
 * Matches incoming CCs on the active channel against the CC numbers advertised
 * by X-ParameterList so sliders track live physical knob turns even on synths
 * that send only displayValue in PE partial notifications.
 */
static void on_explorer_cc(uint8_t channel, uint8_t cc, uint8_t value,
			   void *user_data)
{
	struct patch_controller *ctrl = (struct patch_controller *)user_data;
	uint8_t idx;
	bool updated = false;

	if (ctrl == NULL) {
		return;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	if (ctrl->view.connected && channel == ctrl->view.midi_channel) {
		for (idx = 0U; idx < ctrl->view.knob_count; idx++) {
			if (ctrl->view.knobs[idx].valid &&
			    ctrl->view.knobs[idx].control_cc == cc) {
				if (ctrl->view.knobs[idx].value != value) {
					ctrl->view.knobs[idx].value = value;
					updated = true;
				}
			}
		}
	}
	if (updated) {
		ctrl->view.revision++;
	}
	k_mutex_unlock(&ctrl->lock);
}

int patch_controller_init(struct patch_controller *ctrl,
			  struct midi_ci_explorer *explorer)
{
	struct k_work_queue_config cfg = {
		.name = "patch_ctrl_wq",
	};
	int ret;

	if (ctrl == NULL || explorer == NULL) {
		return -EINVAL;
	}

	memset(ctrl, 0, sizeof(*ctrl));
	ctrl->explorer = explorer;
	k_mutex_init(&ctrl->lock);

	ctrl->view.midi_channel = PATCH_CTRL_DEFAULT_CHANNEL;
	(void)snprintf(ctrl->view.synth_info, sizeof(ctrl->view.synth_info),
		       "MIDI-CI Patch Display");
	(void)snprintf(ctrl->view.patch_name, sizeof(ctrl->view.patch_name),
		       "Connecting...");
	(void)snprintf(ctrl->view.status_line, sizeof(ctrl->view.status_line),
		       "Waiting for synth");
	ctrl->view.revision = 1U;

	k_work_queue_init(&ctrl->work_q);
	k_work_queue_start(&ctrl->work_q, patch_ctrl_workq_stack,
			   K_THREAD_STACK_SIZEOF(patch_ctrl_workq_stack),
			   PATCH_CTRL_WORKQ_PRIORITY, &cfg);

	k_work_init(&ctrl->sync_work, sync_work_handler);
	k_work_init_delayable(&ctrl->refresh_work, refresh_work_handler);
	k_work_init(&ctrl->step_work, step_work_handler);
	k_work_init(&ctrl->list_work, list_work_handler);

	ret = midi_ci_explorer_set_notify_cb(explorer, on_explorer_notify,
					     ctrl);
	if (ret != 0) {
		return ret;
	}

	return midi_ci_explorer_set_cc_cb(explorer, on_explorer_cc, ctrl);
}

void patch_controller_request_sync(struct patch_controller *ctrl)
{
	if (ctrl == NULL) {
		return;
	}

	(void)k_work_submit_to_queue(&ctrl->work_q, &ctrl->sync_work);
}

void patch_controller_step(struct patch_controller *ctrl, int32_t delta)
{
	if (ctrl == NULL || delta == 0) {
		return;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->pending_delta += delta;
	k_mutex_unlock(&ctrl->lock);

	(void)k_work_submit_to_queue(&ctrl->work_q, &ctrl->step_work);
}

bool patch_controller_get_view(struct patch_controller *ctrl,
			       uint32_t last_rev,
			       struct patch_view_state *out_view)
{
	bool changed = false;

	if (ctrl == NULL || out_view == NULL) {
		return false;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	if (ctrl->view.revision != last_rev) {
		*out_view = ctrl->view;
		changed = true;
	}
	k_mutex_unlock(&ctrl->lock);

	return changed;
}

int patch_controller_set_knob(struct patch_controller *ctrl,
			      uint8_t knob_index, uint8_t value)
{
	uint8_t channel;
	uint8_t cc;
	uint8_t val_7bit;
	bool can_send = false;

	if (ctrl == NULL || knob_index >= PATCH_CTRL_MAX_KNOBS) {
		return -EINVAL;
	}

	val_7bit = (uint8_t)(value & MIDI_DATA_MASK);

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	if (ctrl->view.connected && knob_index < ctrl->view.knob_count &&
	    ctrl->view.knobs[knob_index].valid) {
		channel = ctrl->view.midi_channel;
		cc = ctrl->view.knobs[knob_index].control_cc;
		ctrl->view.knobs[knob_index].value = val_7bit;
		can_send = true;
	}
	k_mutex_unlock(&ctrl->lock);

	if (!can_send) {
		return -ENOTCONN;
	}

	return send_cc(ctrl, channel, cc, val_7bit);
}

void patch_controller_request_list_page(struct patch_controller *ctrl,
					uint16_t offset)
{
	if (ctrl == NULL) {
		return;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	ctrl->requested_list_offset = offset;
	k_mutex_unlock(&ctrl->lock);

	(void)k_work_submit_to_queue(&ctrl->work_q, &ctrl->list_work);
}

int patch_controller_select_list_slot(struct patch_controller *ctrl,
				      uint8_t page_slot)
{
	struct patch_list_entry entry;
	uint8_t channel;
	bool can_send = false;

	if (ctrl == NULL || page_slot >= PATCH_CTRL_LIST_PAGE_SIZE) {
		return -EINVAL;
	}

	k_mutex_lock(&ctrl->lock, K_FOREVER);
	if (ctrl->view.connected && page_slot < ctrl->view.list_count &&
	    ctrl->view.list_entries[page_slot].valid) {
		entry = ctrl->view.list_entries[page_slot];
		channel = ctrl->view.midi_channel;
		ctrl->view.program_index = entry.index;
		ctrl->bank_msb = entry.bank_msb;
		ctrl->bank_lsb = entry.bank_lsb;
		ctrl->program_num = entry.program_num;
		(void)snprintf(ctrl->view.patch_name,
			       sizeof(ctrl->view.patch_name),
			       "%s", entry.title);
		update_status_line_locked(ctrl);
		ctrl->view.revision++;
		can_send = true;
	}
	k_mutex_unlock(&ctrl->lock);

	if (!can_send) {
		return -ENOTCONN;
	}

	(void)send_cc(ctrl, channel, MIDI_CC_BANK_SELECT_MSB, entry.bank_msb);
	(void)send_cc(ctrl, channel, MIDI_CC_BANK_SELECT_LSB, entry.bank_lsb);
	return send_program_change(ctrl, channel, entry.program_num);
}
