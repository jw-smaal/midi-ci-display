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

#include <sample_usbd.h>
#include <ump_stream_responder.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/usb/class/usbd_midi2.h>

#include <lvgl.h>

#include "midi_ci_explorer.h"
#include "midi_ci_shell.h"
#include "patch_controller.h"
#include "patch_ui.h"

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

/** @brief LVGL timer and UI polling interval in milliseconds. */
#define UI_LOOP_PERIOD_MS	10U

/** @brief USB-MIDI Devicetree node label. */
#define USB_MIDI_DT_NODE	DT_NODELABEL(usb_midi)

/** @brief Statically allocated MIDI-CI explorer state (kept out of stack). */
static struct midi_ci_explorer explorer;

/** @brief Statically allocated asynchronous patch controller state. */
static struct patch_controller controller;

/** @brief Statically allocated LVGL UI context. */
static struct patch_ui ui;

/** @brief UMP Endpoint descriptor for USB-MIDI 2.0 Stream negotiation. */
static const struct ump_endpoint_dt_spec ump_ep_dt =
	UMP_ENDPOINT_DT_SPEC_GET(USB_MIDI_DT_NODE);

/** @brief USB-MIDI device handle for stream responder and callbacks. */
static const struct device *const usb_midi_dev = DEVICE_DT_GET(USB_MIDI_DT_NODE);

/** @brief UMP Stream Responder config for MIDI 2.0 hosts. */
static const struct ump_stream_responder_cfg responder_cfg =
	UMP_STREAM_RESPONDER(usb_midi_dev, usbd_midi_send, &ump_ep_dt);

static void on_usb_midi_packet(const struct device *dev,
			       const struct midi_ump ump)
{
	ARG_UNUSED(dev);

	if (UMP_MT(ump) == UMP_MT_UMP_STREAM) {
		ump_stream_respond(&responder_cfg, ump);
		return;
	}

	midi_ci_explorer_feed_ump(&explorer, MIDI_CI_TRANSPORT_USB, ump);
}

static void on_usb_midi_status(const struct device *dev,
			       enum usbd_midi_status status)
{
	ARG_UNUSED(dev);

	switch (status) {
	case USBD_MIDI_STATUS_DISABLED:
		LOG_INF("USB-MIDI interface disabled");
		break;
	case USBD_MIDI_STATUS_MIDI1:
		LOG_INF("USB-MIDI host selected MIDI 1.0 (alt 0)");
		if (midi_ci_explorer_get_transport(&explorer) ==
		    MIDI_CI_TRANSPORT_USB) {
			patch_controller_request_sync(&controller);
		}
		break;
	case USBD_MIDI_STATUS_MIDI2:
		LOG_INF("USB-MIDI host selected MIDI 2.0 (alt 1)");
		if (midi_ci_explorer_get_transport(&explorer) ==
		    MIDI_CI_TRANSPORT_USB) {
			patch_controller_request_sync(&controller);
		}
		break;
	default:
		break;
	}
}

static const struct usbd_midi_ops usb_midi_ops = {
	.rx_packet_cb = on_usb_midi_packet,
	.status_changed_cb = on_usb_midi_status,
};

int main(void)
{
	const struct device *midi_dev = DEVICE_DT_GET(DT_NODELABEL(midi0));
	const struct device *display_dev =
		DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	struct usbd_context *sample_usbd;
	int ret;

	if (!device_is_ready(midi_dev)) {
		LOG_ERR("MIDI UART device %s is not ready", midi_dev->name);
		return -ENODEV;
	}

	if (!device_is_ready(usb_midi_dev)) {
		LOG_ERR("USB-MIDI device %s is not ready", usb_midi_dev->name);
		return -ENODEV;
	}

	if (!device_is_ready(display_dev)) {
		LOG_ERR("Display device %s is not ready", display_dev->name);
		return -ENODEV;
	}

	ret = midi_ci_explorer_init(&explorer, midi_dev, usb_midi_dev);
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

	usbd_midi_set_ops(usb_midi_dev, &usb_midi_ops);
	sample_usbd = sample_usbd_init_device(NULL);
	if (sample_usbd == NULL) {
		LOG_ERR("Failed to initialize USB device");
		return -ENODEV;
	}

	ret = usbd_enable(sample_usbd);
	if (ret != 0) {
		LOG_ERR("Failed to enable USB device: %d", ret);
		return ret;
	}

	lv_timer_handler();
	ret = display_blanking_off(display_dev);
	if (ret < 0 && ret != -ENOSYS) {
		LOG_ERR("display_blanking_off failed: %d", ret);
		return ret;
	}

	LOG_INF("MIDI-CI Patch Display ready (USB + DIN5, MUID 0x%07X)",
		midi_ci_explorer_get_local_muid(&explorer));

	while (true) {
		patch_ui_poll(&ui);
		lv_timer_handler();
		k_sleep(K_MSEC(UI_LOOP_PERIOD_MS));
	}

	return 0;
}
