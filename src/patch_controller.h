/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file patch_controller.h
 * @brief Asynchronous MIDI-CI patch state controller for LCD display and navigation.
 *
 * Runs MIDI-CI Discovery, Property Exchange queries (``DeviceInfo``,
 * ``ChannelList``, ``ProgramList``), live ``ChannelList`` subscriptions, and
 * Bank Select + Program Change stepping on a dedicated Zephyr workqueue so the
 * LVGL display and touch thread never blocks on 31,250 baud serial I/O.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#ifndef PATCH_CONTROLLER_H_
#define PATCH_CONTROLLER_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>

#include "midi_ci_explorer.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Maximum length of formatted synth identity text. */
#define PATCH_CTRL_SYNTH_TEXT_LEN	64U

/** @brief Maximum length of displayed patch/program title. */
#define PATCH_CTRL_NAME_TEXT_LEN	64U

/** @brief Maximum length of bottom/header status text. */
#define PATCH_CTRL_STATUS_TEXT_LEN	64U

/** @brief Maximum length of cached ProgramList resource ID string. */
#define PATCH_CTRL_RES_ID_LEN		24U

/** @brief Maximum length of cached ChannelList subscribeId string. */
#define PATCH_CTRL_SUB_ID_LEN		24U

/** @brief Maximum number of synth parameters stored for the Knobs view. */
#define PATCH_CTRL_MAX_KNOBS		24U

/** @brief Number of patches loaded per page for the Patch List browser. */
#define PATCH_CTRL_LIST_PAGE_SIZE	8U

/** @brief Maximum length of a knob parameter name. */
#define PATCH_CTRL_KNOB_NAME_LEN	32U

/** @brief Maximum length of a knob formatted display value string. */
#define PATCH_CTRL_KNOB_DISP_LEN	24U

/** @brief Maximum length of a knob display unit string. */
#define PATCH_CTRL_KNOB_UNIT_LEN	12U

/** @brief Dedicated workqueue stack size in bytes for MIDI-CI operations. */
#define PATCH_CTRL_WORKQ_STACK_SIZE	4096U

/** @brief Priority of the dedicated MIDI-CI controller workqueue thread. */
#define PATCH_CTRL_WORKQ_PRIORITY	6

/**
 * @brief Snapshot of a single Mod Knob parameter (X-ParameterList + X-ProgramEdit).
 */
struct patch_knob_state {
	/** @brief True when populated from the connected synthesiser. */
	bool valid;
	/** @brief MIDI Control Change number (0..127) controlling this knob. */
	uint8_t control_cc;
	/** @brief Current 7-bit CC value (0..127). */
	uint8_t value;
	/** @brief Dynamic parameter name (e.g. "Chorus", "Speed"). */
	char name[PATCH_CTRL_KNOB_NAME_LEN];
	/** @brief Formatted UI value string (e.g. "+26.0"). */
	char display_value[PATCH_CTRL_KNOB_DISP_LEN];
	/** @brief Display unit suffix (e.g. "%", "Hz"). */
	char display_unit[PATCH_CTRL_KNOB_UNIT_LEN];
};

/**
 * @brief Single entry in the currently loaded ProgramList page.
 */
struct patch_list_entry {
	/** @brief True when this slot holds a valid ProgramList entry. */
	bool valid;
	/** @brief Absolute 0-based index within ProgramList. */
	uint16_t index;
	/** @brief Bank Select MSB (CC 0). */
	uint8_t bank_msb;
	/** @brief Bank Select LSB (CC 32). */
	uint8_t bank_lsb;
	/** @brief Program Change number (0..127). */
	uint8_t program_num;
	/** @brief Patch / performance title. */
	char title[PATCH_CTRL_NAME_TEXT_LEN];
};

/**
 * @brief Thread-safe snapshot of patch metadata consumed by the LVGL UI.
 */
struct patch_view_state {
	/** @brief Monotonically incremented revision counter for dirty detection. */
	uint32_t revision;
	/** @brief True when a MIDI-CI synthesiser has been discovered. */
	bool connected;
	/** @brief True while a MIDI-CI sync or step transaction is in progress. */
	bool busy;
	/** @brief Active 1-based MIDI channel (1..16). */
	uint8_t midi_channel;
	/** @brief Current 0-based index within ProgramList (or 0 if unknown). */
	uint16_t program_index;
	/** @brief Total number of entries reported by ProgramList (0 if unknown). */
	uint16_t program_count;
	/** @brief Formatted synthesiser name and firmware version. */
	char synth_info[PATCH_CTRL_SYNTH_TEXT_LEN];
	/** @brief Active patch / performance title for large-font display. */
	char patch_name[PATCH_CTRL_NAME_TEXT_LEN];
	/** @brief Auxiliary status line (channel, bank/PC, or error text). */
	char status_line[PATCH_CTRL_STATUS_TEXT_LEN];
	/** @brief Number of valid parameters populated in knobs[]. */
	uint8_t knob_count;
	/** @brief Live state of synth parameters (up to PATCH_CTRL_MAX_KNOBS). */
	struct patch_knob_state knobs[PATCH_CTRL_MAX_KNOBS];
	/** @brief Starting 0-based ProgramList offset of list_entries[]. */
	uint16_t list_offset;
	/** @brief Number of valid entries in list_entries[]. */
	uint8_t list_count;
	/** @brief True while a ProgramList page fetch is in progress. */
	bool list_loading;
	/** @brief Cached page of ProgramList entries for the Patch List screen. */
	struct patch_list_entry list_entries[PATCH_CTRL_LIST_PAGE_SIZE];
};

/**
 * @brief Encapsulated runtime state for the MIDI-CI patch controller.
 */
struct patch_controller {
	/** @brief Underlying MIDI-CI Explorer transport and protocol engine. */
	struct midi_ci_explorer *explorer;
	/** @brief Mutex protecting view state and pending step delta. */
	struct k_mutex lock;
	/** @brief Current UI snapshot. */
	struct patch_view_state view;

	/** @brief Dedicated workqueue for non-blocking MIDI-CI transactions. */
	struct k_work_q work_q;
	/** @brief Work item performing full Discovery + PE sync + subscribe. */
	struct k_work sync_work;
	/** @brief Delayable work item debouncing incoming ChannelList notifies. */
	struct k_work_delayable refresh_work;
	/** @brief Work item executing Prev/Next Program Change navigation. */
	struct k_work step_work;
	/** @brief Work item fetching a ProgramList page for the List screen. */
	struct k_work list_work;

	/** @brief Accumulated signed step delta requested by Prev/Next touches. */
	int32_t pending_delta;
	/** @brief Requested starting offset for the next list_work fetch. */
	uint16_t requested_list_offset;
	/** @brief Cached Bank Select MSB (CC 0). */
	uint8_t bank_msb;
	/** @brief Cached Bank Select LSB (CC 32). */
	uint8_t bank_lsb;
	/** @brief Cached MIDI Program Change number (0..127). */
	uint8_t program_num;
	/** @brief Cached ProgramList resId (e.g. "setlist" or "program"). */
	char prog_res_id[PATCH_CTRL_RES_ID_LEN];
	/** @brief Cached ChannelList subscribeId (e.g. "chlst"). */
	char chlst_sub_id[PATCH_CTRL_SUB_ID_LEN];
	/** @brief Cached X-ProgramEdit subscribeId (e.g. "param"). */
	char param_sub_id[PATCH_CTRL_SUB_ID_LEN];
};

/**
 * @brief Initialise the patch controller and start its dedicated workqueue.
 *
 * Registers the live PE notification callback on @p explorer so incoming
 * ``ChannelList`` notifications trigger automatic LCD refreshes.
 *
 * @param ctrl     Caller-allocated controller instance.
 * @param explorer Initialised MIDI-CI Explorer instance.
 * @return 0 on success, or negative errno on failure.
 */
int patch_controller_init(struct patch_controller *ctrl,
			  struct midi_ci_explorer *explorer);

/**
 * @brief Schedule a full Discovery, Property Exchange sync, and subscription.
 *
 * Safe to call from the LVGL UI thread or ``main()``; returns immediately.
 *
 * @param ctrl Initialised controller instance.
 */
void patch_controller_request_sync(struct patch_controller *ctrl);

/**
 * @brief Schedule a Previous (-1) or Next (+1) Program Change step.
 *
 * Safe to call from an LVGL touch button callback; returns immediately.
 *
 * @param ctrl  Initialised controller instance.
 * @param delta Signed patch offset (e.g. -1 for previous, +1 for next).
 */
void patch_controller_step(struct patch_controller *ctrl, int32_t delta);

/**
 * @brief Copy the latest UI snapshot if its revision differs from @p last_rev.
 *
 * @param ctrl     Initialised controller instance.
 * @param last_rev Last revision already rendered by the caller.
 * @param out_view Destination snapshot buffer (populated when returning true).
 * @return true if @p out_view was updated with newer state, false otherwise.
 */
bool patch_controller_get_view(struct patch_controller *ctrl,
			       uint32_t last_rev,
			       struct patch_view_state *out_view);

/**
 * @brief Transmit a MIDI Control Change for one of the synth parameters.
 *
 * Safe to call directly from an LVGL slider touch callback.
 *
 * @param ctrl       Initialised controller instance.
 * @param knob_index Zero-based parameter index (0..knob_count - 1).
 * @param value      New 7-bit Control Change value (0..127).
 * @return 0 on success, or negative errno on invalid arguments or not connected.
 */
int patch_controller_set_knob(struct patch_controller *ctrl,
			      uint8_t knob_index, uint8_t value);

/**
 * @brief Schedule an asynchronous fetch of a ProgramList page for the List view.
 *
 * @param ctrl   Initialised controller instance.
 * @param offset Zero-based starting ProgramList index.
 */
void patch_controller_request_list_page(struct patch_controller *ctrl,
					uint16_t offset);

/**
 * @brief Select a patch directly from the currently cached List page.
 *
 * Transmits Bank Select MSB/LSB and Program Change immediately and updates
 * the displayed patch name and index.
 *
 * @param ctrl       Initialised controller instance.
 * @param page_slot  Zero-based slot within the current page (0..7).
 * @return 0 on success, or negative errno on invalid slot or not connected.
 */
int patch_controller_select_list_slot(struct patch_controller *ctrl,
				      uint8_t page_slot);

#ifdef __cplusplus
}
#endif

#endif /* PATCH_CONTROLLER_H_ */
