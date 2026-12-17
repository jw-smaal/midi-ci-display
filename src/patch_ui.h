/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file patch_ui.h
 * @brief LVGL touchscreen interface for the MIDI-CI Patch Display (480x320).
 *
 * Provides three landscape screens on the NXP LCD-PAR-S035 display:
 *  - Patch screen: large Montserrat 48 px active patch name and status.
 *  - List screen: paginated 8-slot ProgramList browser with direct selection.
 *  - Knobs screen: 4-per-page bi-directional tap-to-jump parameter sliders
 *    (supporting all 22 opsix parameters across pages as well as 4-knob
 *    modwave / multi/poly synths).
 *
 * All functions in this module must be called from the LVGL thread only.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#ifndef PATCH_UI_H_
#define PATCH_UI_H_

#include <stdbool.h>
#include <stdint.h>

#include <lvgl.h>

#include "patch_controller.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Number of visible slider rows per page on the Knobs screen. */
#define PATCH_UI_KNOBS_PER_PAGE		4U

/**
 * @brief Active centre-card screen selection.
 */
enum patch_ui_screen {
	/** @brief Large-font active patch name view. */
	PATCH_UI_SCREEN_PATCH = 0,
	/** @brief Paginated ProgramList patch browser. */
	PATCH_UI_SCREEN_LIST,
	/** @brief Paginated Mod Knob / parameter slider view. */
	PATCH_UI_SCREEN_KNOBS,
};

/**
 * @brief Per-knob LVGL widget group for one visible row on the Knobs screen.
 */
struct patch_ui_knob_row {
	/** @brief Parameter name label (left-aligned). */
	lv_obj_t *name_label;
	/** @brief Formatted display value and unit label (right-aligned). */
	lv_obj_t *value_label;
	/** @brief Horizontal 0..127 capacitive touch slider. */
	lv_obj_t *slider;
	/** @brief Back-pointer to parent UI context for slider event callbacks. */
	struct patch_ui *ui;
	/** @brief Zero-based visible row index (0..PATCH_UI_KNOBS_PER_PAGE - 1). */
	uint8_t row_index;
};

/**
 * @brief Per-slot button context for one item on the Patch List screen.
 */
struct patch_ui_list_slot {
	/** @brief Touch button for this ProgramList slot. */
	lv_obj_t *btn;
	/** @brief Label inside the slot button. */
	lv_obj_t *label;
	/** @brief Back-pointer to parent UI context. */
	struct patch_ui *ui;
	/** @brief Zero-based slot index within the page (0..7). */
	uint8_t slot_index;
};

/**
 * @brief Encapsulated LVGL widget handles and state for the patch UI.
 */
struct patch_ui {
	/** @brief Bound asynchronous patch controller. */
	struct patch_controller *ctrl;
	/** @brief Last rendered view revision from patch_controller. */
	uint32_t rendered_rev;
	/** @brief Cached copy of the latest view state for local page flips. */
	struct patch_view_state last_view;
	/** @brief Currently visible centre screen. */
	enum patch_ui_screen active_screen;
	/** @brief Current 0-based page index on the Knobs screen. */
	uint8_t knob_page;
	/** @brief Guard flag preventing feedback loops during slider updates. */
	bool updating_sliders;
	/** @brief Active colour scheme flag (true = dark, false = light). */
	bool dark_mode;

	/** @brief Top header label showing synthesiser model and firmware. */
	lv_obj_t *synth_label;
	/** @brief Label inside the top-right USB / DIN transport toggle button. */
	lv_obj_t *transport_btn_label;
	/** @brief Label inside the top-right DARK / LIGHT theme toggle button. */
	lv_obj_t *theme_btn_label;

	/** @brief Patch screen centre card container. */
	lv_obj_t *patch_card;
	/** @brief Centre large-font label showing the active patch name. */
	lv_obj_t *patch_label;
	/** @brief Sub-label showing MIDI channel, list index, and PC number. */
	lv_obj_t *status_label;

	/** @brief List screen centre card container. */
	lv_obj_t *list_card;
	/** @brief Page indicator label at the bottom of the List card. */
	lv_obj_t *list_page_label;
	/** @brief 8 patch selection buttons in a 2x4 grid. */
	struct patch_ui_list_slot list_slots[PATCH_CTRL_LIST_PAGE_SIZE];

	/** @brief Knobs screen centre card container. */
	lv_obj_t *knobs_card;
	/** @brief Compact page navigation bar inside Knobs card (>4 params). */
	lv_obj_t *knobs_nav_bar;
	/** @brief Page indicator label inside Knobs card. */
	lv_obj_t *knobs_page_label;
	/** @brief 4 visible parameter slider rows. */
	struct patch_ui_knob_row knob_rows[PATCH_UI_KNOBS_PER_PAGE];

	/** @brief Label on the LIST / PATCH toggle button. */
	lv_obj_t *list_btn_label;
	/** @brief Label on the KNOBS / PATCH toggle button. */
	lv_obj_t *knobs_btn_label;
};

/**
 * @brief Build the LVGL screen layout and wire capacitive touch callbacks.
 *
 * @param ui   Caller-allocated UI context.
 * @param ctrl Initialised patch controller instance.
 * @return 0 on success, or ``-EINVAL`` on NULL arguments.
 */
int patch_ui_init(struct patch_ui *ui, struct patch_controller *ctrl);

/**
 * @brief Poll the patch controller for state updates and refresh LVGL widgets.
 *
 * Must be called periodically from the LVGL thread alongside
 * ``lv_timer_handler()``.
 *
 * @param ui Initialised UI context.
 */
void patch_ui_poll(struct patch_ui *ui);

/**
 * @brief Switch the LVGL default theme between dark and light colour schemes.
 *
 * Must be called from the LVGL thread.
 *
 * @param ui   Initialised UI context.
 * @param dark True to enable dark mode, false for light mode.
 */
void patch_ui_set_dark_mode(struct patch_ui *ui, bool dark);

#ifdef __cplusplus
}
#endif

#endif /* PATCH_UI_H_ */
