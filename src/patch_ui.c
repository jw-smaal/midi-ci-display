/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file patch_ui.c
 * @brief LVGL 9 touchscreen UI implementation for the 480x320 LCD-PAR-S035.
 *
 * Implements three default-themed screens:
 *  - Patch screen: Montserrat 48 px active patch title and channel/PC status.
 *  - List screen: 2x4 grid of ProgramList patches with page navigation.
 *  - Knobs screen: 4-per-page tap-to-jump parameter sliders with pagination
 *    when the synthesiser exposes more than 4 parameters (e.g. opsix).
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include "patch_ui.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/sys/util.h>

/** @brief Layout dimensions for 480x320 landscape LCD-PAR-S035. */
#define UI_HEADER_LABEL_WIDTH	324
#define UI_HEADER_LABEL_X	12
#define UI_HEADER_LABEL_Y	10
#define UI_TRANSPORT_BTN_WIDTH	56
#define UI_TRANSPORT_BTN_X	-80
#define UI_THEME_BTN_WIDTH	64
#define UI_THEME_BTN_HEIGHT	26
#define UI_THEME_BTN_X_OFFSET	-10
#define UI_THEME_BTN_Y_OFFSET	6
#define UI_CARD_WIDTH		460
#define UI_CARD_HEIGHT		214
#define UI_CARD_Y_OFFSET	38
#define UI_CARD_RADIUS		10
#define UI_PATCH_TEXT_WIDTH	440

/** @brief Bottom 5-button navigation bar dimensions (total width = 480 px). */
#define UI_BTN_NAV_WIDTH	90
#define UI_BTN_SYNC_WIDTH	72
#define UI_BTN_LIST_WIDTH	72
#define UI_BTN_KNOBS_WIDTH	84
#define UI_BTN_HEIGHT		40
#define UI_BTN_BOTTOM_MARGIN	12
#define UI_BTN_GAP		12
#define UI_BTN_SIDE_MARGIN	12
#define UI_BTN_RADIUS		8

/** @brief Layout dimensions for the Knobs card (4 visible rows + page bar). */
#define UI_KNOB_ROW_H_FULL	48
#define UI_KNOB_ROW_H_PAGED	42
#define UI_KNOB_SLIDER_WIDTH	424
#define UI_KNOB_SLIDER_HEIGHT	16
#define UI_KNOB_SLIDER_EXT_HIT	14
#define UI_KNOB_SLIDER_MAX	127

/** @brief Layout dimensions for the 2x4 Patch List grid inside list_card. */
#define UI_LIST_COLS		2U
#define UI_LIST_BTN_WIDTH	214
#define UI_LIST_BTN_HEIGHT	36
#define UI_LIST_COL_GAP		12
#define UI_LIST_ROW_GAP		6
#define UI_LIST_NAV_BTN_W	68
#define UI_LIST_NAV_BTN_H	26

/** @brief Forward declarations for local screen redraw helpers. */
static void render_knobs_page(struct patch_ui *ui);
static void render_list_page(struct patch_ui *ui);

static void set_active_screen(struct patch_ui *ui,
			      enum patch_ui_screen screen)
{
	ui->active_screen = screen;

	lv_obj_set_hidden(ui->patch_card, screen != PATCH_UI_SCREEN_PATCH);
	lv_obj_set_hidden(ui->list_card, screen != PATCH_UI_SCREEN_LIST);
	lv_obj_set_hidden(ui->knobs_card, screen != PATCH_UI_SCREEN_KNOBS);

	if (screen == PATCH_UI_SCREEN_LIST) {
		lv_label_set_text(ui->list_btn_label, "PATCH");
	} else {
		lv_label_set_text(ui->list_btn_label, "LIST");
	}

	if (screen == PATCH_UI_SCREEN_KNOBS) {
		lv_label_set_text(ui->knobs_btn_label, "PATCH");
	} else {
		lv_label_set_text(ui->knobs_btn_label, "KNOBS");
	}
}

static void on_prev_clicked(lv_event_t *e)
{
	struct patch_controller *ctrl =
		(struct patch_controller *)lv_event_get_user_data(e);

	patch_controller_step(ctrl, -1);
}

static void on_next_clicked(lv_event_t *e)
{
	struct patch_controller *ctrl =
		(struct patch_controller *)lv_event_get_user_data(e);

	patch_controller_step(ctrl, 1);
}

static void on_sync_clicked(lv_event_t *e)
{
	struct patch_controller *ctrl =
		(struct patch_controller *)lv_event_get_user_data(e);

	patch_controller_request_sync(ctrl);
}

static void on_transport_toggle_clicked(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);
	enum midi_ci_transport next_t;

	if (ui == NULL || ui->ctrl == NULL || ui->ctrl->explorer == NULL) {
		return;
	}

	if (midi_ci_explorer_get_transport(ui->ctrl->explorer) ==
	    MIDI_CI_TRANSPORT_USB) {
		next_t = MIDI_CI_TRANSPORT_UART;
	} else {
		next_t = MIDI_CI_TRANSPORT_USB;
	}

	if (midi_ci_explorer_set_transport(ui->ctrl->explorer, next_t) == 0) {
		if (next_t == MIDI_CI_TRANSPORT_USB) {
			lv_label_set_text(ui->transport_btn_label, "USB");
		} else {
			lv_label_set_text(ui->transport_btn_label, "DIN");
		}
		patch_controller_request_sync(ui->ctrl);
	}
}

static void on_theme_toggle_clicked(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);

	if (ui == NULL) {
		return;
	}

	patch_ui_set_dark_mode(ui, !ui->dark_mode);
}

static void on_list_toggle_clicked(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);

	if (ui == NULL) {
		return;
	}

	if (ui->active_screen == PATCH_UI_SCREEN_LIST) {
		set_active_screen(ui, PATCH_UI_SCREEN_PATCH);
	} else {
		set_active_screen(ui, PATCH_UI_SCREEN_LIST);
		if (ui->last_view.list_count == 0U &&
		    ui->last_view.connected) {
			uint16_t page_off = (uint16_t)(
				(ui->last_view.program_index /
				 PATCH_CTRL_LIST_PAGE_SIZE) *
				PATCH_CTRL_LIST_PAGE_SIZE);
			patch_controller_request_list_page(ui->ctrl, page_off);
		}
		render_list_page(ui);
	}
}

static void on_knobs_toggle_clicked(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);

	if (ui == NULL) {
		return;
	}

	if (ui->active_screen == PATCH_UI_SCREEN_KNOBS) {
		set_active_screen(ui, PATCH_UI_SCREEN_PATCH);
	} else {
		set_active_screen(ui, PATCH_UI_SCREEN_KNOBS);
		render_knobs_page(ui);
	}
}

static void on_list_slot_clicked(lv_event_t *e)
{
	struct patch_ui_list_slot *slot =
		(struct patch_ui_list_slot *)lv_event_get_user_data(e);

	if (slot == NULL || slot->ui == NULL) {
		return;
	}

	(void)patch_controller_select_list_slot(slot->ui->ctrl,
						slot->slot_index);
}

static void on_list_prev_page(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);
	uint16_t total;
	uint16_t next_off;

	if (ui == NULL || !ui->last_view.connected) {
		return;
	}

	total = ui->last_view.program_count;
	if (total == 0U) {
		return;
	}

	if (ui->last_view.list_offset >= PATCH_CTRL_LIST_PAGE_SIZE) {
		next_off = (uint16_t)(ui->last_view.list_offset -
				      PATCH_CTRL_LIST_PAGE_SIZE);
	} else {
		next_off = (uint16_t)(((total - 1U) /
				       PATCH_CTRL_LIST_PAGE_SIZE) *
				      PATCH_CTRL_LIST_PAGE_SIZE);
	}

	patch_controller_request_list_page(ui->ctrl, next_off);
}

static void on_list_next_page(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);
	uint16_t total;
	uint16_t next_off;

	if (ui == NULL || !ui->last_view.connected) {
		return;
	}

	total = ui->last_view.program_count;
	if (total == 0U) {
		return;
	}

	next_off = (uint16_t)(ui->last_view.list_offset +
			      PATCH_CTRL_LIST_PAGE_SIZE);
	if (next_off >= total) {
		next_off = 0U;
	}

	patch_controller_request_list_page(ui->ctrl, next_off);
}

static void on_knobs_prev_page(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);
	uint8_t num_pages;

	if (ui == NULL || ui->last_view.knob_count <= PATCH_UI_KNOBS_PER_PAGE) {
		return;
	}

	num_pages = (uint8_t)((ui->last_view.knob_count +
			       PATCH_UI_KNOBS_PER_PAGE - 1U) /
			      PATCH_UI_KNOBS_PER_PAGE);
	if (ui->knob_page > 0U) {
		ui->knob_page--;
	} else {
		ui->knob_page = (uint8_t)(num_pages - 1U);
	}

	render_knobs_page(ui);
}

static void on_knobs_next_page(lv_event_t *e)
{
	struct patch_ui *ui = (struct patch_ui *)lv_event_get_user_data(e);
	uint8_t num_pages;

	if (ui == NULL || ui->last_view.knob_count <= PATCH_UI_KNOBS_PER_PAGE) {
		return;
	}

	num_pages = (uint8_t)((ui->last_view.knob_count +
			       PATCH_UI_KNOBS_PER_PAGE - 1U) /
			      PATCH_UI_KNOBS_PER_PAGE);
	ui->knob_page++;
	if (ui->knob_page >= num_pages) {
		ui->knob_page = 0U;
	}

	render_knobs_page(ui);
}

/**
 * @brief Jump slider immediately to touch X coordinate on press or drag.
 */
static void on_knob_slider_touch(lv_event_t *e)
{
	struct patch_ui_knob_row *row =
		(struct patch_ui_knob_row *)lv_event_get_user_data(e);
	lv_indev_t *indev;
	lv_point_t pt;
	lv_area_t coords;
	int32_t width;
	int32_t rel_x;
	int32_t val;
	uint8_t abs_idx;

	if (row == NULL || row->ui == NULL || row->ui->updating_sliders) {
		return;
	}

	abs_idx = (uint8_t)((row->ui->knob_page * PATCH_UI_KNOBS_PER_PAGE) +
			    row->row_index);
	if (abs_idx >= row->ui->last_view.knob_count) {
		return;
	}

	indev = lv_indev_active();
	if (indev == NULL) {
		return;
	}

	lv_indev_get_point(indev, &pt);
	lv_obj_get_coords(row->slider, &coords);

	width = coords.x2 - coords.x1;
	if (width <= 0) {
		return;
	}

	rel_x = pt.x - coords.x1;
	if (rel_x < 0) {
		rel_x = 0;
	} else if (rel_x > width) {
		rel_x = width;
	}

	val = (rel_x * UI_KNOB_SLIDER_MAX + (width / 2)) / width;
	if (val < 0) {
		val = 0;
	} else if (val > UI_KNOB_SLIDER_MAX) {
		val = UI_KNOB_SLIDER_MAX;
	}

	if (val != lv_slider_get_value(row->slider)) {
		row->ui->updating_sliders = true;
		lv_slider_set_value(row->slider, val, LV_ANIM_OFF);
		row->ui->updating_sliders = false;
		row->ui->last_view.knobs[abs_idx].value = (uint8_t)val;
		(void)patch_controller_set_knob(row->ui->ctrl, abs_idx,
						(uint8_t)val);
	}
}

/**
 * @brief Create a default-themed capacitive touch button with centred text.
 */
static lv_obj_t *create_touch_button(lv_obj_t *parent, int32_t width,
				     int32_t height, const char *text,
				     const lv_font_t *font, lv_event_cb_t cb,
				     void *user_data, lv_obj_t **out_label)
{
	lv_obj_t *btn;
	lv_obj_t *lbl;

	btn = lv_button_create(parent);
	lv_obj_set_size(btn, width, height);
	lv_obj_set_style_radius(btn, UI_BTN_RADIUS, LV_PART_MAIN);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

	lbl = lv_label_create(btn);
	lv_label_set_text(lbl, text);
	lv_obj_set_style_text_font(lbl, font, LV_PART_MAIN);
	lv_obj_center(lbl);

	if (out_label != NULL) {
		*out_label = lbl;
	}

	return btn;
}

/**
 * @brief Build the 2x4 paginated Patch List browser card.
 */
static void build_list_card(struct patch_ui *ui, lv_obj_t *scr)
{
	lv_obj_t *card;
	lv_obj_t *prev_pg;
	lv_obj_t *next_pg;
	uint8_t i;

	card = lv_obj_create(scr);
	lv_obj_set_size(card, UI_CARD_WIDTH, UI_CARD_HEIGHT);
	lv_obj_align(card, LV_ALIGN_TOP_MID, 0, UI_CARD_Y_OFFSET);
	lv_obj_set_style_radius(card, UI_CARD_RADIUS, LV_PART_MAIN);
	lv_obj_set_style_pad_all(card, 8, LV_PART_MAIN);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_hidden(card, true);
	ui->list_card = card;

	for (i = 0U; i < PATCH_CTRL_LIST_PAGE_SIZE; i++) {
		struct patch_ui_list_slot *slot = &ui->list_slots[i];
		uint8_t col = (uint8_t)(i % UI_LIST_COLS);
		uint8_t row = (uint8_t)(i / UI_LIST_COLS);
		int32_t x = (int32_t)col * (UI_LIST_BTN_WIDTH + UI_LIST_COL_GAP);
		int32_t y = (int32_t)row * (UI_LIST_BTN_HEIGHT + UI_LIST_ROW_GAP);

		slot->ui = ui;
		slot->slot_index = i;

		slot->btn = lv_button_create(card);
		lv_obj_set_size(slot->btn, UI_LIST_BTN_WIDTH,
				UI_LIST_BTN_HEIGHT);
		lv_obj_set_style_radius(slot->btn, 6, LV_PART_MAIN);
		lv_obj_set_style_pad_hor(slot->btn, 8, LV_PART_MAIN);
		lv_obj_align(slot->btn, LV_ALIGN_TOP_LEFT, x, y);
		lv_obj_add_event_cb(slot->btn, on_list_slot_clicked,
				    LV_EVENT_CLICKED, slot);

		slot->label = lv_label_create(slot->btn);
		lv_obj_set_width(slot->label, UI_LIST_BTN_WIDTH - 16);
		lv_label_set_long_mode(slot->label, LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_font(slot->label, &lv_font_montserrat_16,
					   LV_PART_MAIN);
		lv_label_set_text(slot->label, "--");
		lv_obj_align(slot->label, LV_ALIGN_LEFT_MID, 0, 0);
	}

	prev_pg = create_touch_button(card, UI_LIST_NAV_BTN_W,
				      UI_LIST_NAV_BTN_H, "< PG",
				      &lv_font_montserrat_16,
				      on_list_prev_page, ui, NULL);
	lv_obj_align(prev_pg, LV_ALIGN_BOTTOM_LEFT, 0, 0);

	ui->list_page_label = lv_label_create(card);
	lv_obj_set_style_text_font(ui->list_page_label,
				   &lv_font_montserrat_16, LV_PART_MAIN);
	lv_label_set_text(ui->list_page_label, "Loading...");
	lv_obj_align(ui->list_page_label, LV_ALIGN_BOTTOM_MID, 0, -4);

	next_pg = create_touch_button(card, UI_LIST_NAV_BTN_W,
				      UI_LIST_NAV_BTN_H, "PG >",
				      &lv_font_montserrat_16,
				      on_list_next_page, ui, NULL);
	lv_obj_align(next_pg, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
}

/**
 * @brief Build the 4-row Mod Knob / parameter slider card with optional paging.
 */
static void build_knobs_card(struct patch_ui *ui, lv_obj_t *scr)
{
	lv_obj_t *card;
	lv_obj_t *nav;
	lv_obj_t *prev_pg;
	lv_obj_t *next_pg;
	uint8_t i;

	card = lv_obj_create(scr);
	lv_obj_set_size(card, UI_CARD_WIDTH, UI_CARD_HEIGHT);
	lv_obj_align(card, LV_ALIGN_TOP_MID, 0, UI_CARD_Y_OFFSET);
	lv_obj_set_style_radius(card, UI_CARD_RADIUS, LV_PART_MAIN);
	lv_obj_set_style_pad_all(card, 8, LV_PART_MAIN);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_hidden(card, true);
	ui->knobs_card = card;

	for (i = 0U; i < PATCH_UI_KNOBS_PER_PAGE; i++) {
		struct patch_ui_knob_row *row = &ui->knob_rows[i];
		int32_t row_y = 2 + ((int32_t)i * UI_KNOB_ROW_H_FULL);

		row->ui = ui;
		row->row_index = i;

		row->name_label = lv_label_create(card);
		lv_label_set_text(row->name_label, "Mod Knob");
		lv_obj_set_style_text_font(row->name_label,
					   &lv_font_montserrat_16,
					   LV_PART_MAIN);
		lv_obj_align(row->name_label, LV_ALIGN_TOP_LEFT, 8, row_y);

		row->value_label = lv_label_create(card);
		lv_label_set_text(row->value_label, "--");
		lv_obj_set_style_text_font(row->value_label,
					   &lv_font_montserrat_16,
					   LV_PART_MAIN);
		lv_obj_align(row->value_label, LV_ALIGN_TOP_RIGHT, -8, row_y);

		row->slider = lv_slider_create(card);
		lv_slider_set_range(row->slider, 0, UI_KNOB_SLIDER_MAX);
		lv_slider_set_value(row->slider, 0, LV_ANIM_OFF);
		lv_obj_set_size(row->slider, UI_KNOB_SLIDER_WIDTH,
				UI_KNOB_SLIDER_HEIGHT);
		lv_obj_set_ext_click_area(row->slider, UI_KNOB_SLIDER_EXT_HIT);
		lv_obj_align(row->slider, LV_ALIGN_TOP_MID, 0, row_y + 20);
		lv_obj_add_event_cb(row->slider, on_knob_slider_touch,
				    LV_EVENT_PRESSED, row);
		lv_obj_add_event_cb(row->slider, on_knob_slider_touch,
				    LV_EVENT_PRESSING, row);
	}

	/* Compact page bar shown only when synth exposes > 4 parameters */
	nav = lv_obj_create(card);
	lv_obj_set_size(nav, UI_CARD_WIDTH - 20, UI_LIST_NAV_BTN_H);
	lv_obj_align(nav, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_pad_all(nav, 0, LV_PART_MAIN);
	lv_obj_set_style_border_width(nav, 0, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(nav, LV_OPA_TRANSP, LV_PART_MAIN);
	lv_obj_set_scrollable(nav, false);
	lv_obj_set_hidden(nav, true);
	ui->knobs_nav_bar = nav;

	prev_pg = create_touch_button(nav, UI_LIST_NAV_BTN_W,
				      UI_LIST_NAV_BTN_H, "< PG",
				      &lv_font_montserrat_16,
				      on_knobs_prev_page, ui, NULL);
	lv_obj_align(prev_pg, LV_ALIGN_LEFT_MID, 0, 0);

	ui->knobs_page_label = lv_label_create(nav);
	lv_obj_set_style_text_font(ui->knobs_page_label,
				   &lv_font_montserrat_16, LV_PART_MAIN);
	lv_label_set_text(ui->knobs_page_label, "1-4 / 22");
	lv_obj_align(ui->knobs_page_label, LV_ALIGN_CENTER, 0, 0);

	next_pg = create_touch_button(nav, UI_LIST_NAV_BTN_W,
				      UI_LIST_NAV_BTN_H, "PG >",
				      &lv_font_montserrat_16,
				      on_knobs_next_page, ui, NULL);
	lv_obj_align(next_pg, LV_ALIGN_RIGHT_MID, 0, 0);
}

/**
 * @brief Render the currently selected 4-parameter page onto knobs_card.
 */
static void render_knobs_page(struct patch_ui *ui)
{
	const struct patch_view_state *view = &ui->last_view;
	bool paged;
	int32_t row_h;
	uint8_t base_idx;
	uint8_t num_pages = 1U;
	uint8_t i;

	paged = (view->knob_count > PATCH_UI_KNOBS_PER_PAGE);
	if (paged) {
		row_h = UI_KNOB_ROW_H_PAGED;
		num_pages = (uint8_t)((view->knob_count +
				       PATCH_UI_KNOBS_PER_PAGE - 1U) /
				      PATCH_UI_KNOBS_PER_PAGE);
		if (ui->knob_page >= num_pages) {
			ui->knob_page = 0U;
		}
	} else {
		row_h = UI_KNOB_ROW_H_FULL;
		ui->knob_page = 0U;
	}

	lv_obj_set_hidden(ui->knobs_nav_bar, !paged);
	base_idx = (uint8_t)(ui->knob_page * PATCH_UI_KNOBS_PER_PAGE);

	if (paged) {
		char pg_txt[32];
		uint8_t end_idx = (uint8_t)(base_idx + PATCH_UI_KNOBS_PER_PAGE);

		if (end_idx > view->knob_count) {
			end_idx = view->knob_count;
		}
		(void)snprintf(pg_txt, sizeof(pg_txt), "Params %u-%u / %u",
			       (unsigned int)(base_idx + 1U),
			       (unsigned int)end_idx,
			       (unsigned int)view->knob_count);
		lv_label_set_text(ui->knobs_page_label, pg_txt);
	}

	ui->updating_sliders = true;
	for (i = 0U; i < PATCH_UI_KNOBS_PER_PAGE; i++) {
		struct patch_ui_knob_row *row = &ui->knob_rows[i];
		uint8_t abs_idx = (uint8_t)(base_idx + i);
		int32_t row_y = 2 + ((int32_t)i * row_h);

		lv_obj_align(row->name_label, LV_ALIGN_TOP_LEFT, 8, row_y);
		lv_obj_align(row->value_label, LV_ALIGN_TOP_RIGHT, -8, row_y);
		lv_obj_align(row->slider, LV_ALIGN_TOP_MID, 0, row_y + 20);

		if (abs_idx < view->knob_count) {
			const struct patch_knob_state *k =
				&view->knobs[abs_idx];
			char val_text[48];

			lv_obj_set_hidden(row->name_label, false);
			lv_obj_set_hidden(row->value_label, false);
			lv_obj_set_hidden(row->slider, false);

			if (k->name[0] != '\0') {
				lv_label_set_text(row->name_label, k->name);
			} else {
				(void)snprintf(val_text, sizeof(val_text),
					       "Param %u",
					       (unsigned int)(abs_idx + 1U));
				lv_label_set_text(row->name_label, val_text);
			}

			if (k->display_value[0] != '\0' &&
			    k->display_unit[0] != '\0') {
				(void)snprintf(val_text, sizeof(val_text),
					       "%s %s", k->display_value,
					       k->display_unit);
			} else if (k->display_value[0] != '\0') {
				(void)snprintf(val_text, sizeof(val_text),
					       "%s", k->display_value);
			} else {
				(void)snprintf(val_text, sizeof(val_text),
					       "%u", (unsigned int)k->value);
			}
			lv_label_set_text(row->value_label, val_text);

			if (!lv_obj_has_state(row->slider, LV_STATE_PRESSED)) {
				lv_slider_set_value(row->slider,
						    (int32_t)k->value,
						    LV_ANIM_OFF);
			}
		} else {
			lv_obj_set_hidden(row->name_label, true);
			lv_obj_set_hidden(row->value_label, true);
			lv_obj_set_hidden(row->slider, true);
		}
	}
	ui->updating_sliders = false;
}

/**
 * @brief Render the cached ProgramList page onto list_card.
 */
static void render_list_page(struct patch_ui *ui)
{
	const struct patch_view_state *view = &ui->last_view;
	char txt[72];
	uint8_t i;

	for (i = 0U; i < PATCH_CTRL_LIST_PAGE_SIZE; i++) {
		struct patch_ui_list_slot *slot = &ui->list_slots[i];

		if (i < view->list_count && view->list_entries[i].valid) {
			const struct patch_list_entry *e =
				&view->list_entries[i];

			lv_obj_set_hidden(slot->btn, false);
			(void)snprintf(txt, sizeof(txt), "%u %s",
				       (unsigned int)(e->index + 1U), e->title);
			lv_label_set_text(slot->label, txt);

			if (e->index == view->program_index) {
				lv_obj_add_state(slot->btn, LV_STATE_CHECKED);
			} else {
				lv_obj_remove_state(slot->btn,
						    LV_STATE_CHECKED);
			}
		} else {
			lv_obj_set_hidden(slot->btn, true);
		}
	}

	if (view->list_loading) {
		lv_label_set_text(ui->list_page_label, "Loading page...");
	} else if (view->program_count > 0U && view->list_count > 0U) {
		uint16_t page_num = (uint16_t)((view->list_offset /
						PATCH_CTRL_LIST_PAGE_SIZE) + 1U);
		uint16_t total_pages = (uint16_t)((view->program_count +
						   PATCH_CTRL_LIST_PAGE_SIZE -
						   1U) /
						  PATCH_CTRL_LIST_PAGE_SIZE);
		(void)snprintf(txt, sizeof(txt), "Page %u / %u  (%u-%u)",
			       (unsigned int)page_num,
			       (unsigned int)total_pages,
			       (unsigned int)(view->list_offset + 1U),
			       (unsigned int)(view->list_offset +
					      view->list_count));
		lv_label_set_text(ui->list_page_label, txt);
	} else {
		lv_label_set_text(ui->list_page_label, "No ProgramList");
	}
}

int patch_ui_init(struct patch_ui *ui, struct patch_controller *ctrl)
{
	lv_obj_t *scr;
	lv_obj_t *card;
	lv_obj_t *transport_btn;
	lv_obj_t *theme_btn;
	lv_obj_t *prev_btn;
	lv_obj_t *sync_btn;
	lv_obj_t *list_btn;
	lv_obj_t *knobs_btn;
	lv_obj_t *next_btn;
	const char *transport_txt;
	const char *theme_txt;
	int32_t x_pos;

	if (ui == NULL || ctrl == NULL) {
		return -EINVAL;
	}

	memset(ui, 0, sizeof(*ui));
	ui->ctrl = ctrl;
	ui->dark_mode = IS_ENABLED(CONFIG_LV_THEME_DEFAULT_DARK);

	scr = lv_screen_active();

	/* Top header: synthesizer identity (left) and theme toggle (right) */
	ui->synth_label = lv_label_create(scr);
	lv_obj_set_width(ui->synth_label, UI_HEADER_LABEL_WIDTH);
	lv_label_set_long_mode(ui->synth_label, LV_LABEL_LONG_DOT);
	lv_label_set_text(ui->synth_label, "MIDI-CI Patch Display");
	lv_obj_set_style_text_font(ui->synth_label, &lv_font_montserrat_16,
				   LV_PART_MAIN);
	lv_obj_align(ui->synth_label, LV_ALIGN_TOP_LEFT,
		     UI_HEADER_LABEL_X, UI_HEADER_LABEL_Y);

	if (midi_ci_explorer_get_transport(ctrl->explorer) ==
	    MIDI_CI_TRANSPORT_USB) {
		transport_txt = "USB";
	} else {
		transport_txt = "DIN";
	}
	transport_btn = create_touch_button(scr, UI_TRANSPORT_BTN_WIDTH,
					    UI_THEME_BTN_HEIGHT, transport_txt,
					    &lv_font_montserrat_16,
					    on_transport_toggle_clicked, ui,
					    &ui->transport_btn_label);
	lv_obj_align(transport_btn, LV_ALIGN_TOP_RIGHT,
		     UI_TRANSPORT_BTN_X, UI_THEME_BTN_Y_OFFSET);

	if (ui->dark_mode) {
		theme_txt = "LIGHT";
	} else {
		theme_txt = "DARK";
	}
	theme_btn = create_touch_button(scr, UI_THEME_BTN_WIDTH,
					UI_THEME_BTN_HEIGHT, theme_txt,
					&lv_font_montserrat_16,
					on_theme_toggle_clicked, ui,
					&ui->theme_btn_label);
	lv_obj_align(theme_btn, LV_ALIGN_TOP_RIGHT,
		     UI_THEME_BTN_X_OFFSET, UI_THEME_BTN_Y_OFFSET);

	/* Screen 1: large-font patch name + channel/index status */
	card = lv_obj_create(scr);
	lv_obj_set_size(card, UI_CARD_WIDTH, UI_CARD_HEIGHT);
	lv_obj_align(card, LV_ALIGN_TOP_MID, 0, UI_CARD_Y_OFFSET);
	lv_obj_set_style_radius(card, UI_CARD_RADIUS, LV_PART_MAIN);
	lv_obj_set_scrollable(card, false);
	ui->patch_card = card;

	ui->patch_label = lv_label_create(card);
	lv_obj_set_width(ui->patch_label, UI_PATCH_TEXT_WIDTH);
	lv_label_set_long_mode(ui->patch_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_text_align(ui->patch_label, LV_TEXT_ALIGN_CENTER,
				    LV_PART_MAIN);
	lv_obj_set_style_text_font(ui->patch_label, &lv_font_montserrat_48,
				   LV_PART_MAIN);
	lv_label_set_text(ui->patch_label, "Connecting...");
	lv_obj_align(ui->patch_label, LV_ALIGN_CENTER, 0, -14);

	ui->status_label = lv_label_create(card);
	lv_obj_set_style_text_font(ui->status_label, &lv_font_montserrat_16,
				   LV_PART_MAIN);
	lv_label_set_text(ui->status_label, "Waiting for synth");
	lv_obj_align(ui->status_label, LV_ALIGN_BOTTOM_MID, 0, -2);

	/* Screen 2: paginated 2x4 Patch List browser */
	build_list_card(ui, scr);

	/* Screen 3: paginated 4-row Knobs / parameters slider view */
	build_knobs_card(ui, scr);

	/* Bottom compact 5-button touch bar */
	x_pos = UI_BTN_SIDE_MARGIN;
	prev_btn = create_touch_button(scr, UI_BTN_NAV_WIDTH, UI_BTN_HEIGHT,
				       "< PREV", &lv_font_montserrat_16,
				       on_prev_clicked, ctrl, NULL);
	lv_obj_align(prev_btn, LV_ALIGN_BOTTOM_LEFT,
		     x_pos, -UI_BTN_BOTTOM_MARGIN);

	x_pos += UI_BTN_NAV_WIDTH + UI_BTN_GAP;
	sync_btn = create_touch_button(scr, UI_BTN_SYNC_WIDTH, UI_BTN_HEIGHT,
				       "SYNC", &lv_font_montserrat_16,
				       on_sync_clicked, ctrl, NULL);
	lv_obj_align(sync_btn, LV_ALIGN_BOTTOM_LEFT,
		     x_pos, -UI_BTN_BOTTOM_MARGIN);

	x_pos += UI_BTN_SYNC_WIDTH + UI_BTN_GAP;
	list_btn = create_touch_button(scr, UI_BTN_LIST_WIDTH, UI_BTN_HEIGHT,
				       "LIST", &lv_font_montserrat_16,
				       on_list_toggle_clicked, ui,
				       &ui->list_btn_label);
	lv_obj_align(list_btn, LV_ALIGN_BOTTOM_LEFT,
		     x_pos, -UI_BTN_BOTTOM_MARGIN);

	x_pos += UI_BTN_LIST_WIDTH + UI_BTN_GAP;
	knobs_btn = create_touch_button(scr, UI_BTN_KNOBS_WIDTH, UI_BTN_HEIGHT,
					"KNOBS", &lv_font_montserrat_16,
					on_knobs_toggle_clicked, ui,
					&ui->knobs_btn_label);
	lv_obj_align(knobs_btn, LV_ALIGN_BOTTOM_LEFT,
		     x_pos, -UI_BTN_BOTTOM_MARGIN);

	x_pos += UI_BTN_KNOBS_WIDTH + UI_BTN_GAP;
	next_btn = create_touch_button(scr, UI_BTN_NAV_WIDTH, UI_BTN_HEIGHT,
				       "NEXT >", &lv_font_montserrat_16,
				       on_next_clicked, ctrl, NULL);
	lv_obj_align(next_btn, LV_ALIGN_BOTTOM_LEFT,
		     x_pos, -UI_BTN_BOTTOM_MARGIN);

	return 0;
}

void patch_ui_poll(struct patch_ui *ui)
{
	if (ui == NULL || ui->ctrl == NULL) {
		return;
	}

	if (!patch_controller_get_view(ui->ctrl, ui->rendered_rev,
				       &ui->last_view)) {
		return;
	}

	lv_label_set_text(ui->synth_label, ui->last_view.synth_info);
	lv_label_set_text(ui->patch_label, ui->last_view.patch_name);
	lv_label_set_text(ui->status_label, ui->last_view.status_line);

	render_list_page(ui);
	render_knobs_page(ui);

	ui->rendered_rev = ui->last_view.revision;
}

void patch_ui_set_dark_mode(struct patch_ui *ui, bool dark)
{
	lv_display_t *disp;

	if (ui == NULL) {
		return;
	}

	ui->dark_mode = dark;
	disp = lv_display_get_default();
	if (disp != NULL) {
		(void)lv_theme_default_init(disp,
					    lv_palette_main(LV_PALETTE_BLUE),
					    lv_palette_main(LV_PALETTE_RED),
					    dark,
					    LV_FONT_DEFAULT);
	}

	if (ui->theme_btn_label != NULL) {
		if (dark) {
			lv_label_set_text(ui->theme_btn_label, "LIGHT");
		} else {
			lv_label_set_text(ui->theme_btn_label, "DARK");
		}
	}
}
