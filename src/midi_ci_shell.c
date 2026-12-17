/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_ci_shell.c
 * @brief Interactive Zephyr Shell commands for MIDI-CI Property Exchange.
 *
 * Presents the synchronous ``midi_ci`` CLI over the MCU-Link serial backend
 * (``flexcomm4_lpuart4``). Each command delegates transport and protocol
 * handling to ``midi_ci_explorer`` and formats returned Property Exchange JSON
 * payloads with a zero-allocation streaming pretty-printer.
 *
 * Registered subcommands:
 *  - ``discover [v1|v2]``: Broadcast Discovery and store peer MUID/limits.
 *  - ``pe_cap``: Query Property Exchange simultaneous request capacity.
 *  - ``get <resource> [extra_json]``: Multi-chunk PE Get with pretty JSON.
 *  - ``set <resource> <json_body>``: Chunked PE Set with status header reply.
 *  - ``subscribe`` / ``unsubscribe``: Manage live PE subscriptions.
 *  - ``debug <on|off>`` and ``status``: Wire-level diagnostics and counters.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include "midi_ci_shell.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/drivers/midi.h>
#include <zephyr/shell/shell.h>

/** @brief Number of spaces per indentation level in JSON output. */
#define JSON_INDENT_SPACES	2U

/** @brief Maximum indentation depth clamped to prevent runaway whitespace. */
#define JSON_MAX_INDENT_DEPTH	16U

/** @brief Settle delay after Invalidate MUID before broadcasting Discovery. */
#define MIDI_CI_MUID_SETTLE_MS	50U

/** @brief Bound explorer instance for Zephyr static shell command handlers. */
static struct midi_ci_explorer *shell_explorer;

/**
 * @brief Print indentation spaces for the given nesting depth.
 *
 * @param sh    Zephyr shell instance.
 * @param depth Nesting depth.
 */
static void print_indent(const struct shell *sh, uint32_t depth)
{
	uint32_t clamped = depth;
	uint32_t i;

	if (clamped > JSON_MAX_INDENT_DEPTH) {
		clamped = JSON_MAX_INDENT_DEPTH;
	}

	for (i = 0U; i < clamped * JSON_INDENT_SPACES; i++) {
		shell_fprintf_normal(sh, " ");
	}
}

/**
 * @brief Stream a JSON buffer to the Zephyr Shell with 2-space indentation.
 *
 * Performs no dynamic allocation and preserves quoted string contents verbatim.
 *
 * @param sh   Zephyr shell instance.
 * @param json Pointer to JSON text.
 * @param len  Length of @p json in bytes.
 */
static void print_pretty_json(const struct shell *sh, const char *json,
			      size_t len)
{
	uint32_t depth = 0U;
	bool in_string = false;
	bool escaped = false;
	size_t i;

	if (json == NULL || len == 0U) {
		return;
	}

	for (i = 0U; i < len; i++) {
		char c = json[i];

		if (in_string) {
			shell_fprintf_normal(sh, "%c", c);
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				in_string = false;
			}
			continue;
		}

		if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
			continue;
		}

		if (c == '"') {
			in_string = true;
			shell_fprintf_normal(sh, "\"");
		} else if (c == '{' || c == '[') {
			char close_ch;
			size_t next = i + 1U;

			if (c == '{') {
				close_ch = '}';
			} else {
				close_ch = ']';
			}

			while (next < len &&
			       (json[next] == ' ' || json[next] == '\t' ||
				json[next] == '\r' || json[next] == '\n')) {
				next++;
			}

			if (next < len && json[next] == close_ch) {
				shell_fprintf_normal(sh, "%c%c", c, close_ch);
				i = next;
			} else {
				depth++;
				shell_fprintf_normal(sh, "%c\n", c);
				print_indent(sh, depth);
			}
		} else if (c == '}' || c == ']') {
			if (depth > 0U) {
				depth--;
			}
			shell_fprintf_normal(sh, "\n");
			print_indent(sh, depth);
			shell_fprintf_normal(sh, "%c", c);
		} else if (c == ',') {
			shell_fprintf_normal(sh, ",\n");
			print_indent(sh, depth);
		} else if (c == ':') {
			shell_fprintf_normal(sh, ": ");
		} else {
			shell_fprintf_normal(sh, "%c", c);
		}
	}

	shell_fprintf_normal(sh, "\n");
}

/**
 * @brief Print peer NAK details to the shell error stream.
 *
 * @param sh  Zephyr shell instance.
 * @param nak Captured NAK metadata.
 */
static void print_nak_info(const struct shell *sh,
			   const struct midi_ci_nak_info *nak)
{
	shell_error(sh, "Peer returned MIDI-CI NAK: orig_sub_id=0x%02X "
		    "status=0x%02X data=0x%02X",
		    nak->orig_sub_id, nak->status_code, nak->status_data);
	if (nak->message[0] != '\0') {
		shell_error(sh, "NAK message: %s", nak->message);
	}
}

/**
 * @brief Print formatted peer identity metadata.
 *
 * @param sh   Zephyr shell instance.
 * @param peer Peer metadata structure.
 */
static void print_peer_info(const struct shell *sh,
			    const struct midi_ci_peer_info *peer)
{
	uint8_t mfr0 = (uint8_t)((peer->mfr_id >> 16) & 0x7FU);
	uint8_t mfr1 = (uint8_t)((peer->mfr_id >> 8) & 0x7FU);
	uint8_t mfr2 = (uint8_t)(peer->mfr_id & 0x7FU);
	uint8_t rev0 = (uint8_t)((peer->sw_rev >> 24) & 0x7FU);
	uint8_t rev1 = (uint8_t)((peer->sw_rev >> 16) & 0x7FU);
	uint8_t rev2 = (uint8_t)((peer->sw_rev >> 8) & 0x7FU);
	uint8_t rev3 = (uint8_t)(peer->sw_rev & 0x7FU);

	shell_print(sh, "  Peer MUID:      0x%07X", peer->muid);
	shell_print(sh, "  Manufacturer:   %02X %02X %02X", mfr0, mfr1, mfr2);
	shell_print(sh, "  Family ID:      0x%04X", peer->family_id);
	shell_print(sh, "  Model ID:       0x%04X", peer->model_id);
	shell_print(sh, "  SW Revision:    %02X.%02X.%02X.%02X",
		    rev0, rev1, rev2, rev3);
	shell_print(sh, "  CI Version:     0x%02X", peer->version);
	shell_print(sh, "  CI Categories:  0x%02X (Profile=%u PE=%u PI=%u)",
		    peer->ci_category,
		    (unsigned int)((peer->ci_category &
				    MIDI2_CI_CAT_PROFILE_CONFIG) != 0U),
		    (unsigned int)((peer->ci_category &
				    MIDI2_CI_CAT_PROPERTY_EXCHANGE) != 0U),
		    (unsigned int)((peer->ci_category &
				    MIDI2_CI_CAT_PROCESS_INQUIRY) != 0U));
	shell_print(sh, "  Max SysEx Size: %u bytes", peer->max_sysex_size);
}

static int cmd_discover(const struct shell *sh, size_t argc, char **argv)
{
	struct midi_ci_peer_info peer;
	uint8_t ci_version = MIDI2_CI_VERSION_2;
	int ret;

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	if (argc >= 2U) {
		if (strcmp(argv[1], "v1") == 0) {
			ci_version = MIDI2_CI_VERSION_1;
		} else if (strcmp(argv[1], "v2") == 0) {
			ci_version = MIDI2_CI_VERSION_2;
		} else {
			shell_error(sh, "Usage: midi_ci discover [v1|v2]");
			return -EINVAL;
		}
	}

	if (midi_ci_explorer_get_peer(shell_explorer, &peer) == 0 &&
	    peer.valid) {
		(void)midi_ci_explorer_reset_muid(shell_explorer);
		k_sleep(K_MSEC(MIDI_CI_MUID_SETTLE_MS));
	}

	shell_print(sh, "Broadcasting MIDI-CI v1.%u Discovery (local MUID 0x%07X)...",
		    (unsigned int)ci_version,
		    midi_ci_explorer_get_local_muid(shell_explorer));

	ret = midi_ci_explorer_discover(shell_explorer, ci_version, &peer,
					MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "Discovery timed out after %u ms",
			    MIDI_CI_DEFAULT_TIMEOUT_MS);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "Discovery failed: %d", ret);
		return ret;
	}

	shell_print(sh, "Discovered MIDI-CI peer:");
	print_peer_info(sh, &peer);
	return 0;
}

static int cmd_pe_cap(const struct shell *sh, size_t argc, char **argv)
{
	struct midi_ci_pe_caps caps;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	ret = midi_ci_explorer_pe_cap(shell_explorer, &caps,
				      MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ENOTCONN) {
		shell_error(sh, "No peer discovered; run 'midi_ci discover' first");
		return ret;
	}
	if (ret == -ENOTSUP) {
		shell_error(sh, "Discovered peer does not support Property Exchange (PE=0)");
		return ret;
	}
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "PE Capabilities inquiry timed out after %u ms",
			    MIDI_CI_DEFAULT_TIMEOUT_MS);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "PE Capabilities inquiry failed: %d", ret);
		return ret;
	}

	shell_print(sh, "Property Exchange Capabilities:");
	shell_print(sh, "  numSimultaneousRequests: %u",
		    caps.num_simultaneous_requests);
	shell_print(sh, "  PE Version:              %u.%u",
		    caps.pe_ver_major, caps.pe_ver_minor);
	return 0;
}

static int cmd_get(const struct shell *sh, size_t argc, char **argv)
{
	const char *resource;
	const char *extra_json = NULL;
	struct midi_ci_pe_response resp;
	int ret;

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	resource = argv[1];
	if (argc >= 3U) {
		extra_json = argv[2];
	}

	ret = midi_ci_explorer_pe_get(shell_explorer, resource, extra_json,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ENOTCONN) {
		shell_error(sh, "No peer discovered; run 'midi_ci discover' first");
		return ret;
	}
	if (ret == -ENOTSUP) {
		shell_error(sh, "Discovered peer does not support Property Exchange (PE=0)");
		return ret;
	}
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "PE Get '%s' timed out after %u ms "
			    "(received %u/%u chunks, %zu bytes)",
			    resource, MIDI_CI_DEFAULT_TIMEOUT_MS,
			    resp.chunks_received, resp.num_chunks,
			    resp.body_len);
		return ret;
	}
	if (ret == -EIO && resp.nak.received) {
		print_nak_info(sh, &resp.nak);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "PE Get '%s' failed: %d", resource, ret);
		return ret;
	}

	shell_print(sh, "PE Get '%s' (%u/%u chunks, %zu bytes):",
		    resource, resp.chunks_received, resp.num_chunks,
		    resp.body_len);

	if (resp.header_len > 0U) {
		shell_print(sh, "Header: %s", resp.header);
	}

	if (resp.truncated) {
		shell_warn(sh, "Response body truncated at %u bytes",
			   MIDI_CI_PE_BODY_BUF_SIZE - 1U);
	}

	if (resp.body_len > 0U) {
		print_pretty_json(sh, resp.body, resp.body_len);
	} else {
		shell_print(sh, "(empty body)");
	}

	return 0;
}

static int cmd_set(const struct shell *sh, size_t argc, char **argv)
{
	const char *resource;
	const char *json_body;
	struct midi_ci_pe_response resp;
	int ret;

	ARG_UNUSED(argc);

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	resource = argv[1];
	json_body = argv[2];

	ret = midi_ci_explorer_pe_set(shell_explorer, resource, json_body,
				      &resp, MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ENOTCONN) {
		shell_error(sh, "No peer discovered; run 'midi_ci discover' first");
		return ret;
	}
	if (ret == -ENOTSUP) {
		shell_error(sh, "Discovered peer does not support Property Exchange (PE=0)");
		return ret;
	}
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "PE Set '%s' timed out after %u ms",
			    resource, MIDI_CI_DEFAULT_TIMEOUT_MS);
		return ret;
	}
	if (ret == -EIO && resp.nak.received) {
		print_nak_info(sh, &resp.nak);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "PE Set '%s' failed: %d", resource, ret);
		return ret;
	}

	shell_print(sh, "PE Set '%s' reply:", resource);
	if (resp.header_len > 0U) {
		print_pretty_json(sh, resp.header, resp.header_len);
	} else {
		shell_print(sh, "(empty status header)");
	}

	if (resp.body_len > 0U) {
		print_pretty_json(sh, resp.body, resp.body_len);
	}

	return 0;
}

static int cmd_subscribe(const struct shell *sh, size_t argc, char **argv)
{
	const char *resource;
	const char *extra_json = NULL;
	struct midi_ci_pe_response resp;
	int ret;

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	resource = argv[1];
	if (argc >= 3U) {
		extra_json = argv[2];
	}

	ret = midi_ci_explorer_pe_subscribe(shell_explorer, resource,
					    extra_json, &resp,
					    MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ENOTCONN) {
		shell_error(sh, "No peer discovered; run 'midi_ci discover' first");
		return ret;
	}
	if (ret == -ENOTSUP) {
		shell_error(sh, "Discovered peer does not support Property Exchange (PE=0)");
		return ret;
	}
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "PE Subscribe '%s' timed out after %u ms",
			    resource, MIDI_CI_DEFAULT_TIMEOUT_MS);
		return ret;
	}
	if (ret == -EIO && resp.nak.received) {
		print_nak_info(sh, &resp.nak);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "PE Subscribe '%s' failed: %d", resource, ret);
		return ret;
	}

	shell_print(sh, "PE Subscribe '%s' reply:", resource);
	if (resp.header_len > 0U) {
		print_pretty_json(sh, resp.header, resp.header_len);
	} else {
		shell_print(sh, "(empty reply header)");
	}

	if (resp.body_len > 0U) {
		print_pretty_json(sh, resp.body, resp.body_len);
	}

	return 0;
}

static int cmd_unsubscribe(const struct shell *sh, size_t argc, char **argv)
{
	const char *resource;
	const char *subscribe_id;
	struct midi_ci_pe_response resp;
	int ret;

	ARG_UNUSED(argc);

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	resource = argv[1];
	subscribe_id = argv[2];

	ret = midi_ci_explorer_pe_unsubscribe(shell_explorer, resource,
					      subscribe_id, &resp,
					      MIDI_CI_DEFAULT_TIMEOUT_MS);
	if (ret == -ENOTCONN) {
		shell_error(sh, "No peer discovered; run 'midi_ci discover' first");
		return ret;
	}
	if (ret == -ENOTSUP) {
		shell_error(sh, "Discovered peer does not support Property Exchange (PE=0)");
		return ret;
	}
	if (ret == -ETIMEDOUT) {
		shell_error(sh, "PE Unsubscribe '%s' timed out after %u ms",
			    resource, MIDI_CI_DEFAULT_TIMEOUT_MS);
		return ret;
	}
	if (ret == -EIO && resp.nak.received) {
		print_nak_info(sh, &resp.nak);
		return ret;
	}
	if (ret != 0) {
		shell_error(sh, "PE Unsubscribe '%s' failed: %d",
			    resource, ret);
		return ret;
	}

	shell_print(sh, "PE Unsubscribe '%s' reply:", resource);
	if (resp.header_len > 0U) {
		print_pretty_json(sh, resp.header, resp.header_len);
	} else {
		shell_print(sh, "(empty reply header)");
	}

	return 0;
}

static int cmd_debug(const struct shell *sh, size_t argc, char **argv)
{
	bool enable;
	int ret;

	ARG_UNUSED(argc);

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	if (strcmp(argv[1], "on") == 0) {
		enable = true;
	} else if (strcmp(argv[1], "off") == 0) {
		enable = false;
	} else {
		shell_error(sh, "Usage: midi_ci debug <on|off>");
		return -EINVAL;
	}

	ret = midi_ci_explorer_set_debug(shell_explorer, enable);
	if (ret != 0) {
		shell_error(sh, "Failed to update debug mode: %d", ret);
		return ret;
	}

	if (enable) {
		shell_print(sh, "MIDI-CI TX/RX hex debug logging enabled");
	} else {
		shell_print(sh, "MIDI-CI TX/RX hex debug logging disabled");
	}

	return 0;
}

static const char *usb_status_str(enum usbd_midi_status status)
{
	switch (status) {
	case USBD_MIDI_STATUS_MIDI1:
		return "MIDI 1.0 (alt 0)";
	case USBD_MIDI_STATUS_MIDI2:
		return "MIDI 2.0 (alt 1)";
	default:
		return "DISABLED";
	}
}

static int cmd_transport(const struct shell *sh, size_t argc, char **argv)
{
	enum midi_ci_transport target;
	int ret;

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	if (argc == 1U) {
		target = midi_ci_explorer_get_transport(shell_explorer);
		if (target == MIDI_CI_TRANSPORT_USB) {
			shell_print(sh, "Active transport: usb");
		} else {
			shell_print(sh, "Active transport: uart");
		}
		return 0;
	}

	if (strcmp(argv[1], "usb") == 0) {
		target = MIDI_CI_TRANSPORT_USB;
	} else if (strcmp(argv[1], "uart") == 0) {
		target = MIDI_CI_TRANSPORT_UART;
	} else {
		shell_error(sh, "Usage: midi_ci transport [usb|uart]");
		return -EINVAL;
	}

	ret = midi_ci_explorer_set_transport(shell_explorer, target);
	if (ret != 0) {
		shell_error(sh, "Failed to switch transport: %d", ret);
		return ret;
	}

	shell_print(sh, "Switched transport to %s (new MUID 0x%07X)",
		    argv[1], midi_ci_explorer_get_local_muid(shell_explorer));
	return 0;
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	struct midi_ci_peer_info peer;
	struct midi_ci_traffic_stats traffic;
	struct midi_stats stats;
	const struct device *midi_dev;
	const struct device *usb_dev;
	enum midi_ci_transport transport;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (shell_explorer == NULL) {
		shell_error(sh, "MIDI-CI explorer not initialized");
		return -ENODEV;
	}

	transport = midi_ci_explorer_get_transport(shell_explorer);
	if (transport == MIDI_CI_TRANSPORT_USB) {
		shell_print(sh, "Transport:  USB-MIDI");
	} else {
		shell_print(sh, "Transport:  DIN5 UART");
	}

	usb_dev = midi_ci_explorer_get_usb_device(shell_explorer);
	if (usb_dev != NULL) {
		shell_print(sh, "USB status: %s",
			    usb_status_str(usbd_midi_get_status(usb_dev)));
	}

	shell_print(sh, "Local MUID: 0x%07X",
		    midi_ci_explorer_get_local_muid(shell_explorer));

	ret = midi_ci_explorer_get_peer(shell_explorer, &peer);
	if (ret == 0 && peer.valid) {
		shell_print(sh, "Discovered peer:");
		print_peer_info(sh, &peer);
	} else {
		shell_print(sh, "Discovered peer: none");
	}

	if (midi_ci_explorer_get_traffic_stats(shell_explorer, &traffic) == 0) {
		shell_print(sh, "Traffic: tx_sysex=%u rx_ump=%u rx_sysex=%u",
			    traffic.tx_sysex_count, traffic.rx_ump_count,
			    traffic.rx_sysex_count);
	}

	midi_dev = midi_ci_explorer_get_device(shell_explorer);
	if (midi_dev != NULL && midi_get_stats(midi_dev, &stats) == 0) {
		shell_print(sh, "MIDI UART overruns: rx=%u tx=%u tx_rt=%u",
			    stats.rx_overruns, stats.tx_overruns,
			    stats.tx_rt_overruns);
	}

	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_midi_ci,
	SHELL_CMD_ARG(discover, NULL,
		      "Broadcast MIDI-CI Discovery: discover [v1|v2]",
		      cmd_discover, 1, 1),
	SHELL_CMD_ARG(pe_cap, NULL,
		      "Query Property Exchange Capabilities from discovered peer.",
		      cmd_pe_cap, 1, 0),
	SHELL_CMD_ARG(get, NULL,
		      "Get PE resource: get <resource> [extra_json]",
		      cmd_get, 2, 1),
	SHELL_CMD_ARG(set, NULL,
		      "Set PE resource: set <resource> <json_body>",
		      cmd_set, 3, 0),
	SHELL_CMD_ARG(subscribe, NULL,
		      "Subscribe to PE resource: subscribe <resource> [extra_json]",
		      cmd_subscribe, 2, 1),
	SHELL_CMD_ARG(unsubscribe, NULL,
		      "End PE subscription: unsubscribe <resource> <subscribe_id>",
		      cmd_unsubscribe, 3, 0),
	SHELL_CMD_ARG(debug, NULL,
		      "Toggle TX/RX hex dump logging: debug <on|off>",
		      cmd_debug, 2, 0),
	SHELL_CMD_ARG(transport, NULL,
		      "Get or set transport: transport [usb|uart]",
		      cmd_transport, 1, 1),
	SHELL_CMD_ARG(status, NULL,
		      "Show local MUID, discovered peer, and transport stats.",
		      cmd_status, 1, 0),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(midi_ci, &sub_midi_ci,
		   "MIDI-CI Property Exchange Explorer commands", NULL);

int midi_ci_shell_bind(struct midi_ci_explorer *ctx)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	shell_explorer = ctx;
	return 0;
}
