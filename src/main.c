/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Entry point for the MIDI-CI Patch Display application.
 *
 * Combines four layers on the NXP FRDM-MCXN947 with the LCD-PAR-S035 shield:
 *  - Transport (zephyr-midi): ``midi0`` on Flexcomm2 LPUART2 (31,250 baud).
 *  - Protocol (sauloverissimo/midi2): ``midi_ci_explorer`` UMP SysEx7 bridge.
 *  - Controller: ``patch_controller`` running Discovery, Property Exchange,
 *    live ``ChannelList`` subscriptions, and Program Change stepping on a
 *    dedicated workqueue.
 *  - Presentation: ``patch_ui`` (LVGL 9 on LCD-PAR-S035 with GT911 touch)
 *    plus ``midi_ci_shell`` on the MCU-Link serial console.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <lvgl.h>

#include "midi_ci_explorer.h"
#include "midi_ci_shell.h"
#include "patch_controller.h"
#include "patch_ui.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/** @brief LVGL timer and UI polling interval in milliseconds. */
#define UI_LOOP_PERIOD_MS	10U

/** @brief Statically allocated MIDI-CI explorer state (kept out of stack). */
static struct midi_ci_explorer explorer;

/** @brief Statically allocated asynchronous patch controller state. */
static struct patch_controller controller;

/** @brief Statically allocated LVGL UI context. */
static struct patch_ui ui;

int main(void)
{
	const struct device *midi_dev = DEVICE_DT_GET(DT_NODELABEL(midi0));
	const struct device *display_dev =
		DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	int ret;

	if (!device_is_ready(midi_dev)) {
		LOG_ERR("MIDI device %s is not ready", midi_dev->name);
		return -ENODEV;
	}

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device %s is not ready", display_dev->name);
		return -ENODEV;
	}

	ret = midi_ci_explorer_init(&explorer, midi_dev);
	if (ret != 0) {
		LOG_ERR("midi_ci_explorer_init failed: %d", ret);
		return ret;
	}

	ret = midi_ci_shell_bind(&explorer);
	if (ret != 0) {
		LOG_ERR("midi_ci_shell_bind failed: %d", ret);
		return ret;
	}

	ret = patch_controller_init(&controller, &explorer);
	if (ret != 0) {
		LOG_ERR("patch_controller_init failed: %d", ret);
		return ret;
	}

	ret = patch_ui_init(&ui, &controller);
	if (ret != 0) {
		LOG_ERR("patch_ui_init failed: %d", ret);
		return ret;
	}

	lv_timer_handler();
	ret = display_blanking_off(display_dev);
	if (ret < 0 && ret != -ENOSYS) {
		LOG_ERR("display_blanking_off failed: %d", ret);
		return ret;
	}

	LOG_INF("MIDI-CI Patch Display ready on %s (MUID 0x%07X)",
		midi_dev->name, midi_ci_explorer_get_local_muid(&explorer));

	/* Trigger initial Discovery, PE sync, and ChannelList subscription */
	patch_controller_request_sync(&controller);

	while (true) {
		patch_ui_poll(&ui);
		lv_timer_handler();
		k_sleep(K_MSEC(UI_LOOP_PERIOD_MS));
	}

	return 0;
}
