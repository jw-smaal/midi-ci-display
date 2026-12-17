/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_ci_explorer.c
 * @brief MIDI-CI Property Exchange explorer implementation over Zephyr MIDI UART.
 *
 * Architecture and concurrency model:
 *  - **UMP Transport Bridge (TX)**: Outgoing MIDI-CI payloads are built into
 *    ``ctx->sysex_tx_buf`` without F0/F7 delimiters, fragmented into 6-byte
 *    ``UMP_MT_DATA_64`` (SysEx7) packets by ``midi2_proc_send_sysex7()``, and
 *    submitted to ``midi_send()`` with bounded ``-ENOBUFS`` backoff for the
 *    31,250 baud link.
 *  - **UMP Transport Bridge (RX)**: ``midi_uart_rx_cb()`` runs in the
 *    ``midi_uart`` RX thread (never ISR context), feeding incoming UMP words
 *    into ``midi2_proc_feed()``. Complete SysEx7 frames are passed to
 *    ``midi2_ci_dispatch_feed()`` for typed MIDI-CI parsing.
 *  - **Thread Synchronisation**: Shared transaction state is protected by
 *    ``ctx->lock`` (``k_mutex``). The shell thread arms ``ctx->wait_type`` and
 *    ``ctx->pending_req_id``, releases the mutex, transmits the request, and
 *    blocks on ``ctx->resp_sem`` (``k_sem``) with a timeout. RX callbacks
 *    collect multi-chunk replies into ``ctx->pe_body_buf`` (8192 bytes) and
 *    give ``ctx->resp_sem`` once the final chunk or a NAK arrives.
 *  - **Asynchronous Notifications**: Incoming subscription pushes (0x38 /
 *    0x3F) use dedicated ``notify_*`` buffers so they cannot overwrite an
 *    active synchronous Get/Set transaction.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#include "midi_ci_explorer.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/audio/midi.h>
#include <zephyr/drivers/midi.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>

LOG_MODULE_REGISTER(midi_ci_explorer, LOG_LEVEL_INF);

/** @brief Maximum retries when midi_send() returns -ENOBUFS at 31250 baud. */
#define MIDI_CI_TX_MAX_RETRIES		200U

/** @brief Delay in milliseconds between TX retries on -ENOBUFS. */
#define MIDI_CI_TX_RETRY_DELAY_MS	1U

/** @brief Maximum 7-bit Property Exchange Request ID value. */
#define MIDI_CI_MAX_REQUEST_ID		0x7FU

/** @brief Minimum SysEx size guaranteed by MIDI-CI M2-101-UM specification. */
#define MIDI_CI_MIN_SYSEX_SIZE		128U

/** @brief Fixed overhead bytes in a PE data SysEx payload (excluding F0/F7). */
#define MIDI_CI_PE_FRAME_OVERHEAD	22U

/** @brief Local stack buffer size for unsolicited Discovery Reply frames. */
#define MIDI_CI_DISCOVERY_REPLY_BUF_LEN	40U

/** @brief Local stack buffer size for PE Subscription notification ACK (0x39). */
#define MIDI_CI_SUB_ACK_BUF_LEN		48U

/** @brief JSON status header returned when acknowledging a PE notification. */
#define MIDI_CI_PE_STATUS_OK_JSON	"{\"status\":200}"

/** @brief Wire framing overhead for F0 and F7 delimiters. */
#define MIDI_CI_SYSEX_DELIM_BYTES	2U

/**
 * @brief Generate a valid random 28-bit MIDI-CI MUID.
 *
 * Excludes the reserved values 0x00000000 and 0x0FFFFFFF (broadcast).
 *
 * @return Valid 28-bit MUID.
 */
static uint32_t generate_random_muid(void)
{
	uint32_t muid;

	do {
		muid = sys_rand32_get() & MIDI_CI_MUID_MASK;
	} while (muid == MIDI_CI_MUID_RESERVED_ZERO ||
		 muid == MIDI2_CI_BROADCAST_MUID);

	return muid;
}

/**
 * @brief Return the negotiated MIDI-CI message format version for the peer.
 *
 * @param peer Discovered peer metadata.
 * @return MIDI2_CI_VERSION_1 or MIDI2_CI_VERSION_2.
 */
static uint8_t negotiated_ci_version(const struct midi_ci_peer_info *peer)
{
	if (peer->version >= MIDI2_CI_VERSION_2) {
		return MIDI2_CI_VERSION_2;
	}

	return MIDI2_CI_VERSION_1;
}

int midi_ci_explorer_send_ump(struct midi_ci_explorer *ctx,
			      const struct midi_ump ump)
{
	enum midi_ci_transport transport;
	const struct device *dev;
	uint32_t attempt;
	int ret;

	if (ctx == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	transport = ctx->transport;
	if (transport == MIDI_CI_TRANSPORT_USB) {
		dev = ctx->usb_dev;
	} else {
		dev = ctx->midi_dev;
	}
	k_mutex_unlock(&ctx->lock);

	if (dev == NULL) {
		return -ENODEV;
	}

	for (attempt = 0U; attempt < MIDI_CI_TX_MAX_RETRIES; attempt++) {
		if (transport == MIDI_CI_TRANSPORT_USB) {
			ret = usbd_midi_send(dev, ump);
		} else {
			ret = midi_send(dev, ump);
		}
		if (ret == 0) {
			return 0;
		}
		if (ret != -ENOBUFS) {
			const char *name;

			if (transport == MIDI_CI_TRANSPORT_USB) {
				name = "USB";
			} else {
				name = "UART";
			}
			LOG_ERR("MIDI TX failed (%s): %d", name, ret);
			return ret;
		}
		k_sleep(K_MSEC(MIDI_CI_TX_RETRY_DELAY_MS));
	}

	LOG_ERR("MIDI TX timed out waiting for TX buffer space");
	return -ETIMEDOUT;
}

/**
 * @brief Transport write callback passed to midi2_proc_send_sysex7().
 *
 * Packs UMP words into ``struct midi_ump`` and transmits via the active
 * transport (USB-MIDI or DIN5 UART).
 *
 * @param words   Pointer to UMP words (expected 2 words for UMP_MT_DATA_64).
 * @param count   Number of 32-bit words in @p words.
 * @param context Pointer to ``struct midi_ci_explorer``.
 * @return Number of words transmitted, or 0 on error.
 */
static uint32_t midi_ci_ump_write_cb(const uint32_t *words, uint32_t count,
				     void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	struct midi_ump ump;
	uint32_t i;

	if (ctx == NULL || words == NULL) {
		return 0U;
	}

	if (count == 0U || count > ARRAY_SIZE(ump.data)) {
		return 0U;
	}

	memset(&ump, 0, sizeof(ump));
	for (i = 0U; i < count; i++) {
		ump.data[i] = words[i];
	}

	if (midi_ci_explorer_send_ump(ctx, ump) != 0) {
		return 0U;
	}

	return count;
}

/**
 * @brief Transmit a raw MIDI-CI SysEx payload (without F0/F7) as UMP SysEx7.
 *
 * @param ctx  Explorer instance.
 * @param data SysEx payload bytes (without F0/F7).
 * @param len  Payload byte count.
 * @return 0 on success, or negative errno on invalid arguments.
 */
static int midi_ci_send_sysex(struct midi_ci_explorer *ctx,
			      const uint8_t *data, uint16_t len)
{
	bool debug_on;

	if (ctx == NULL || data == NULL || len == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->traffic.tx_sysex_count++;
	debug_on = ctx->debug_enabled;
	k_mutex_unlock(&ctx->lock);

	if (debug_on) {
		LOG_HEXDUMP_INF(data, len, "TX SysEx (no F0/F7):");
	}

	midi2_proc_send_sysex7(MIDI_CI_UMP_GROUP, data, len,
			       midi_ci_ump_write_cb, ctx);
	return 0;
}

/**
 * @brief Callback for incoming Discovery Request (0x70) from a peer.
 *
 * Replies with our local MUID and Property Exchange capability so the peer
 * recognizes this explorer as a valid MIDI-CI initiator/responder.
 */
static void on_ci_discovery(midi2_ci_header hdr, uint32_t mfr_id,
			    uint16_t family, uint16_t model, uint32_t sw_rev,
			    uint8_t ci_category, uint32_t max_sysex,
			    uint8_t output_path_id, void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	uint8_t reply_buf[MIDI_CI_DISCOVERY_REPLY_BUF_LEN];
	uint16_t reply_len;
	uint8_t ver;

	ARG_UNUSED(mfr_id);
	ARG_UNUSED(family);
	ARG_UNUSED(model);
	ARG_UNUSED(sw_rev);
	ARG_UNUSED(ci_category);
	ARG_UNUSED(max_sysex);
	ARG_UNUSED(output_path_id);

	if (ctx == NULL) {
		return;
	}

	if (hdr.version >= MIDI2_CI_VERSION_2) {
		ver = MIDI2_CI_VERSION_2;
	} else {
		ver = MIDI2_CI_VERSION_1;
	}

	reply_len = midi2_ci_build_discovery_reply(
		reply_buf, ver, ctx->local_muid, hdr.src_muid,
		MIDI_CI_LOCAL_MFR_ID, MIDI_CI_LOCAL_FAMILY_ID,
		MIDI_CI_LOCAL_MODEL_ID, MIDI_CI_LOCAL_SW_REV,
		MIDI2_CI_CAT_PROPERTY_EXCHANGE, MIDI_CI_SYSEX_RX_BUF_SIZE,
		0U, 0x7FU);

	(void)midi_ci_send_sysex(ctx, reply_buf, reply_len);
}

/**
 * @brief Callback for incoming Reply to Discovery (0x71).
 */
static void on_ci_discovery_reply(midi2_ci_header hdr, uint32_t mfr_id,
				  uint16_t family, uint16_t model,
				  uint32_t sw_rev, uint8_t ci_category,
				  uint32_t max_sysex, uint8_t output_path_id,
				  uint8_t function_block, void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;

	if (ctx == NULL) {
		return;
	}

	if (hdr.dst_muid != ctx->local_muid &&
	    hdr.dst_muid != MIDI2_CI_BROADCAST_MUID) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	ctx->peer.valid = true;
	ctx->peer.muid = hdr.src_muid;
	ctx->peer.mfr_id = mfr_id;
	ctx->peer.family_id = family;
	ctx->peer.model_id = model;
	ctx->peer.sw_rev = sw_rev;
	ctx->peer.ci_category = ci_category;
	ctx->peer.max_sysex_size = max_sysex;
	ctx->peer.version = hdr.version;
	ctx->peer.output_path_id = output_path_id;
	ctx->peer.function_block = function_block;

	if (ctx->wait_type == MIDI_CI_WAIT_DISCOVERY) {
		ctx->resp_ready = true;
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		should_signal = true;
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Callback for incoming Reply to Inquiry: PE Capabilities (0x31).
 */
static void on_ci_pe_capability_reply(midi2_ci_header hdr,
				      uint8_t max_simultaneous,
				      uint8_t pe_ver_major,
				      uint8_t pe_ver_minor,
				      void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	ctx->pe_caps.num_simultaneous_requests = max_simultaneous;
	ctx->pe_caps.pe_ver_major = pe_ver_major;
	ctx->pe_caps.pe_ver_minor = pe_ver_minor;

	if (ctx->wait_type == MIDI_CI_WAIT_PE_CAP) {
		ctx->resp_ready = true;
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		should_signal = true;
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Copy header and append body data for an incoming PE reply chunk.
 *
 * Caller must hold ``ctx->lock``.
 */
static void store_pe_reply_chunk_locked(struct midi_ci_explorer *ctx,
					const uint8_t *header_data,
					uint16_t header_len,
					uint16_t num_chunks,
					uint16_t this_chunk,
					const uint8_t *body_data,
					uint16_t body_len)
{
	size_t copy_len;
	size_t avail;

	if (header_data != NULL && header_len > 0U) {
		copy_len = header_len;
		if (copy_len >= sizeof(ctx->pe_header_buf)) {
			copy_len = sizeof(ctx->pe_header_buf) - 1U;
		}
		memcpy(ctx->pe_header_buf, header_data, copy_len);
		ctx->pe_header_buf[copy_len] = '\0';
		ctx->pe_header_len = copy_len;
	}

	if (body_data != NULL && body_len > 0U) {
		avail = (sizeof(ctx->pe_body_buf) - 1U) - ctx->pe_body_len;
		if (body_len > avail) {
			copy_len = avail;
			ctx->pe_truncated = true;
		} else {
			copy_len = body_len;
		}
		if (copy_len > 0U) {
			memcpy(&ctx->pe_body_buf[ctx->pe_body_len],
			       body_data, copy_len);
			ctx->pe_body_len += copy_len;
			ctx->pe_body_buf[ctx->pe_body_len] = '\0';
		}
	}

	ctx->pe_num_chunks = num_chunks;
	ctx->pe_chunks_received++;

	ARG_UNUSED(this_chunk);
}

/**
 * @brief Callback for incoming Reply to Get Property Data (0x35).
 */
static void on_ci_pe_get_reply(midi2_ci_header hdr, uint8_t request_id,
			       const uint8_t *header_data, uint16_t header_len,
			       uint16_t num_chunks, uint16_t this_chunk,
			       const uint8_t *body_data, uint16_t body_len,
			       void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->wait_type == MIDI_CI_WAIT_PE_GET &&
	    request_id == ctx->pending_req_id) {
		store_pe_reply_chunk_locked(ctx, header_data, header_len,
					    num_chunks, this_chunk,
					    body_data, body_len);

		if (num_chunks == 0U || this_chunk >= num_chunks) {
			ctx->resp_ready = true;
			ctx->wait_type = MIDI_CI_WAIT_NONE;
			should_signal = true;
		}
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Callback for incoming Reply to Set Property Data (0x37).
 */
static void on_ci_pe_set_reply(midi2_ci_header hdr, uint8_t request_id,
			       const uint8_t *header_data, uint16_t header_len,
			       uint16_t num_chunks, uint16_t this_chunk,
			       const uint8_t *body_data, uint16_t body_len,
			       void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->wait_type == MIDI_CI_WAIT_PE_SET &&
	    request_id == ctx->pending_req_id) {
		store_pe_reply_chunk_locked(ctx, header_data, header_len,
					    num_chunks, this_chunk,
					    body_data, body_len);

		if (num_chunks == 0U || this_chunk >= num_chunks) {
			ctx->resp_ready = true;
			ctx->wait_type = MIDI_CI_WAIT_NONE;
			should_signal = true;
		}
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Callback for incoming Reply to PE Subscription (0x39).
 */
static void on_ci_pe_subscribe_reply(midi2_ci_header hdr, uint8_t request_id,
				     const uint8_t *header_data,
				     uint16_t header_len,
				     uint16_t num_chunks, uint16_t this_chunk,
				     const uint8_t *body_data,
				     uint16_t body_len, void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->wait_type == MIDI_CI_WAIT_PE_SUBSCRIBE &&
	    request_id == ctx->pending_req_id) {
		store_pe_reply_chunk_locked(ctx, header_data, header_len,
					    num_chunks, this_chunk,
					    body_data, body_len);

		if (num_chunks == 0U || this_chunk >= num_chunks) {
			ctx->resp_ready = true;
			ctx->wait_type = MIDI_CI_WAIT_NONE;
			should_signal = true;
		}
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Reassemble and log an incoming asynchronous PE notification.
 *
 * Handles both Subscription pushes (0x38, sending a 0x39 status-200 reply on
 * completion) and PE Notify frames (0x3F).
 */
static void handle_incoming_pe_notification(struct midi_ci_explorer *ctx,
					    midi2_ci_header hdr,
					    uint8_t request_id,
					    const uint8_t *header_data,
					    uint16_t header_len,
					    uint16_t num_chunks,
					    uint16_t this_chunk,
					    const uint8_t *body_data,
					    uint16_t body_len,
					    bool send_sub_reply)
{
	size_t copy_len;
	size_t avail;

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	if (this_chunk <= 1U) {
		ctx->notify_header_buf[0] = '\0';
		ctx->notify_header_len = 0U;
		ctx->notify_body_buf[0] = '\0';
		ctx->notify_body_len = 0U;
		ctx->notify_truncated = false;
	}

	if (header_data != NULL && header_len > 0U) {
		copy_len = header_len;
		if (copy_len >= sizeof(ctx->notify_header_buf)) {
			copy_len = sizeof(ctx->notify_header_buf) - 1U;
		}
		memcpy(ctx->notify_header_buf, header_data, copy_len);
		ctx->notify_header_buf[copy_len] = '\0';
		ctx->notify_header_len = copy_len;
	}

	if (body_data != NULL && body_len > 0U) {
		avail = (sizeof(ctx->notify_body_buf) - 1U) -
			ctx->notify_body_len;
		if (body_len > avail) {
			copy_len = avail;
			ctx->notify_truncated = true;
		} else {
			copy_len = body_len;
		}
		if (copy_len > 0U) {
			memcpy(&ctx->notify_body_buf[ctx->notify_body_len],
			       body_data, copy_len);
			ctx->notify_body_len += copy_len;
			ctx->notify_body_buf[ctx->notify_body_len] = '\0';
		}
	}

	if (num_chunks == 0U || this_chunk >= num_chunks) {
		if (send_sub_reply) {
			uint8_t ack_buf[MIDI_CI_SUB_ACK_BUF_LEN];
			const uint8_t *ok_hdr =
				(const uint8_t *)MIDI_CI_PE_STATUS_OK_JSON;
			uint16_t ok_len =
				(uint16_t)(sizeof(MIDI_CI_PE_STATUS_OK_JSON) - 1U);
			uint16_t ack_len;

			ack_len = midi2_ci_build_pe_subscribe_reply(
				ack_buf, hdr.version, ctx->local_muid,
				hdr.src_muid, request_id, ok_hdr, ok_len,
				1U, 1U, NULL, 0U);
			(void)midi_ci_send_sysex(ctx, ack_buf, ack_len);
		}

		LOG_INF("PE Notify (chunks=%u, %zuB) hdr=%s",
			(unsigned int)num_chunks, ctx->notify_body_len,
			ctx->notify_header_buf);
		if (ctx->notify_truncated) {
			LOG_WRN("PE Notify body truncated at %u bytes",
				MIDI_CI_NOTIFY_BODY_BUF_SIZE - 1U);
		}
		if (ctx->notify_body_len > 0U) {
			LOG_INF("PE Notify body: %s", ctx->notify_body_buf);
		}

		if (ctx->notify_cb != NULL) {
			ctx->notify_cb(ctx->notify_header_buf,
				       ctx->notify_header_len,
				       ctx->notify_body_buf,
				       ctx->notify_body_len,
				       ctx->notify_user_data);
		}
	}
}

/**
 * @brief Callback for incoming PE Subscription push (0x38) from peer.
 */
static void on_ci_pe_subscribe(midi2_ci_header hdr, uint8_t request_id,
			       const uint8_t *header_data, uint16_t header_len,
			       uint16_t num_chunks, uint16_t this_chunk,
			       const uint8_t *body_data, uint16_t body_len,
			       void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;

	handle_incoming_pe_notification(ctx, hdr, request_id, header_data,
					header_len, num_chunks, this_chunk,
					body_data, body_len, true);
}

/**
 * @brief Callback for incoming PE Notify (0x3F) from peer.
 */
static void on_ci_pe_notify(midi2_ci_header hdr, uint8_t request_id,
			    const uint8_t *header_data, uint16_t header_len,
			    uint16_t num_chunks, uint16_t this_chunk,
			    const uint8_t *body_data, uint16_t body_len,
			    void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;

	handle_incoming_pe_notification(ctx, hdr, request_id, header_data,
					header_len, num_chunks, this_chunk,
					body_data, body_len, false);
}

/**
 * @brief Callback for incoming MIDI-CI NAK (0x7F).
 */
static void on_ci_nak(midi2_ci_header hdr, uint8_t orig_sub_id,
		      uint8_t status_code, uint8_t status_data,
		      const uint8_t *details, uint16_t msg_len,
		      const uint8_t *msg_text, void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool should_signal = false;
	size_t copy_len;

	ARG_UNUSED(details);

	if (ctx == NULL || hdr.dst_muid != ctx->local_muid) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->wait_type != MIDI_CI_WAIT_NONE) {
		ctx->nak.received = true;
		ctx->nak.orig_sub_id = orig_sub_id;
		ctx->nak.status_code = status_code;
		ctx->nak.status_data = status_data;
		ctx->nak.message[0] = '\0';

		if (msg_text != NULL && msg_len > 0U) {
			copy_len = msg_len;
			if (copy_len >= sizeof(ctx->nak.message)) {
				copy_len = sizeof(ctx->nak.message) - 1U;
			}
			memcpy(ctx->nak.message, msg_text, copy_len);
			ctx->nak.message[copy_len] = '\0';
		}

		ctx->resp_ready = true;
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		should_signal = true;
	}

	k_mutex_unlock(&ctx->lock);

	if (should_signal) {
		k_sem_give(&ctx->resp_sem);
	}
}

/**
 * @brief Callback invoked by midi2_proc when a complete SysEx7 message arrives.
 */
static void on_sysex7_reassembled(uint8_t group, const uint8_t *data,
				  uint16_t length, void *context)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)context;
	bool debug_on;

	if (ctx == NULL) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->traffic.rx_sysex_count++;
	debug_on = ctx->debug_enabled;
	k_mutex_unlock(&ctx->lock);

	if (debug_on) {
		LOG_HEXDUMP_INF(data, length, "RX SysEx (no F0/F7):");
	}

	(void)midi2_ci_dispatch_feed(&ctx->ci_dp, group, data, length);
}

void midi_ci_explorer_feed_ump(struct midi_ci_explorer *ctx,
			       enum midi_ci_transport src,
			       const struct midi_ump ump)
{
	midi_ci_cc_cb_t cc_cb;
	void *cc_user_data;
	uint8_t word_count;
	bool debug_on;
	bool active;

	if (ctx == NULL) {
		return;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	active = (ctx->transport == src);
	if (active) {
		ctx->traffic.rx_ump_count++;
	}
	debug_on = ctx->debug_enabled;
	cc_cb = ctx->cc_cb;
	cc_user_data = ctx->cc_user_data;
	k_mutex_unlock(&ctx->lock);

	if (!active) {
		return;
	}

	/*
	 * Convert the Zephyr UMP packet length from the message type nibble
	 * and pass raw words directly into midi2_proc_feed(). Interleaved
	 * System Real-Time packets (e.g. 0xF8 Timing Clock) are ignored by
	 * SysEx7 reassembly without disrupting an in-progress SysEx frame.
	 */
	word_count = (uint8_t)UMP_NUM_WORDS(ump);
	if (debug_on && UMP_MT(ump) != UMP_MT_DATA_64) {
		LOG_INF("RX UMP MT=0x%X w0=0x%08X", UMP_MT(ump), ump.data[0]);
	}

	if (cc_cb != NULL && UMP_MT(ump) == UMP_MT_MIDI1_CHANNEL_VOICE &&
	    UMP_MIDI_COMMAND(ump) == UMP_MIDI_CONTROL_CHANGE) {
		uint8_t channel = (uint8_t)(UMP_MIDI_CHANNEL(ump) + 1U);
		uint8_t cc = (uint8_t)(UMP_MIDI1_P1(ump) & 0x7FU);
		uint8_t val = (uint8_t)(UMP_MIDI1_P2(ump) & 0x7FU);

		cc_cb(channel, cc, val, cc_user_data);
	}

	midi2_proc_feed(&ctx->proc, ump.data, word_count);
}

/**
 * @brief UMP receive callback registered with the Zephyr MIDI UART driver.
 */
static void midi_uart_rx_cb(const struct device *dev, const struct midi_ump ump,
			    void *user_data)
{
	struct midi_ci_explorer *ctx = (struct midi_ci_explorer *)user_data;

	ARG_UNUSED(dev);
	midi_ci_explorer_feed_ump(ctx, MIDI_CI_TRANSPORT_UART, ump);
}

static const struct midi_ops midi_ci_uart_ops = {
	.rx_packet_cb = midi_uart_rx_cb,
};

/**
 * @brief Build a Property Exchange JSON header string with optional extra fields.
 *
 * Accepts @p extra_json either wrapped in braces (e.g. ``{"offset":0,"limit":16}``)
 * or as bare key/value pairs (e.g. ``"offset":0,"limit":16``).
 *
 * @param dst        Destination buffer.
 * @param dst_size   Capacity of @p dst in bytes.
 * @param resource   Resource name string.
 * @param extra_json Optional extra JSON fields, or NULL.
 * @return Length of formatted JSON string, or negative errno on error.
 */
static int build_pe_header_json(char *dst, size_t dst_size,
				const char *resource, const char *extra_json)
{
	const char *inner_start;
	size_t inner_len;
	int written;

	if (dst == NULL || dst_size == 0U || resource == NULL) {
		return -EINVAL;
	}

	if (extra_json == NULL || extra_json[0] == '\0') {
		written = snprintf(dst, dst_size, "{\"resource\":\"%s\"}",
				   resource);
	} else {
		inner_start = extra_json;
		inner_len = strlen(extra_json);

		while (inner_len > 0U &&
		       (*inner_start == ' ' || *inner_start == '\t')) {
			inner_start++;
			inner_len--;
		}
		while (inner_len > 0U &&
		       (inner_start[inner_len - 1U] == ' ' ||
			inner_start[inner_len - 1U] == '\t')) {
			inner_len--;
		}

		if (inner_len >= 2U && inner_start[0] == '{' &&
		    inner_start[inner_len - 1U] == '}') {
			inner_start++;
			inner_len -= 2U;
		}

		if (inner_len == 0U) {
			written = snprintf(dst, dst_size,
					   "{\"resource\":\"%s\"}", resource);
		} else {
			written = snprintf(dst, dst_size,
					   "{\"resource\":\"%s\",%.*s}",
					   resource, (int)inner_len,
					   inner_start);
		}
	}

	if (written < 0 || (size_t)written >= dst_size) {
		return -ENOMEM;
	}

	return written;
}

/**
 * @brief Prepare shared transaction state before sending a synchronous request.
 *
 * Caller must hold ``ctx->lock``.
 */
static void prepare_wait_locked(struct midi_ci_explorer *ctx,
				enum midi_ci_wait_type wait_type,
				uint8_t req_id)
{
	ctx->wait_type = wait_type;
	ctx->pending_req_id = req_id;
	ctx->resp_ready = false;

	memset(&ctx->nak, 0, sizeof(ctx->nak));

	ctx->pe_header_buf[0] = '\0';
	ctx->pe_header_len = 0U;
	ctx->pe_body_buf[0] = '\0';
	ctx->pe_body_len = 0U;
	ctx->pe_num_chunks = 0U;
	ctx->pe_chunks_received = 0U;
	ctx->pe_truncated = false;

	k_sem_reset(&ctx->resp_sem);
}

/**
 * @brief Allocate the next 7-bit Property Exchange Request ID.
 *
 * Caller must hold ``ctx->lock``.
 */
static uint8_t alloc_request_id_locked(struct midi_ci_explorer *ctx)
{
	uint8_t req_id = ctx->next_request_id;

	ctx->next_request_id = (uint8_t)((ctx->next_request_id + 1U) &
					 MIDI_CI_MAX_REQUEST_ID);
	return req_id;
}

/**
 * @brief Verify that a discovered peer exists and advertises Property Exchange.
 *
 * Caller must hold ``ctx->lock``.
 *
 * @param ctx Explorer instance.
 * @return 0 if ready, ``-ENOTCONN`` if no peer is discovered, or ``-ENOTSUP``
 *         if the peer cleared ``MIDI2_CI_CAT_PROPERTY_EXCHANGE`` in Discovery.
 */
static int check_pe_peer_locked(const struct midi_ci_explorer *ctx)
{
	if (!ctx->peer.valid) {
		return -ENOTCONN;
	}

	if ((ctx->peer.ci_category & MIDI2_CI_CAT_PROPERTY_EXCHANGE) == 0U) {
		return -ENOTSUP;
	}

	return 0;
}

/**
 * @brief Populate caller's PE response descriptor from explorer state.
 *
 * Caller must hold ``ctx->lock``.
 */
static void fill_pe_response_locked(const struct midi_ci_explorer *ctx,
				    struct midi_ci_pe_response *out_resp)
{
	out_resp->header = ctx->pe_header_buf;
	out_resp->header_len = ctx->pe_header_len;
	out_resp->body = ctx->pe_body_buf;
	out_resp->body_len = ctx->pe_body_len;
	out_resp->num_chunks = ctx->pe_num_chunks;
	out_resp->chunks_received = ctx->pe_chunks_received;
	out_resp->truncated = ctx->pe_truncated;
	out_resp->nak = ctx->nak;
}

int midi_ci_explorer_init(struct midi_ci_explorer *ctx,
			  const struct device *uart_dev,
			  const struct device *usb_dev)
{
	int ret;

	if (ctx == NULL || (uart_dev == NULL && usb_dev == NULL)) {
		return -EINVAL;
	}

	if (uart_dev != NULL && !device_is_ready(uart_dev)) {
		return -ENODEV;
	}

	if (usb_dev != NULL && !device_is_ready(usb_dev)) {
		return -ENODEV;
	}

	memset(ctx, 0, sizeof(*ctx));
	ctx->midi_dev = uart_dev;
	ctx->usb_dev = usb_dev;
	if (usb_dev != NULL) {
		ctx->transport = MIDI_CI_TRANSPORT_USB;
	} else {
		ctx->transport = MIDI_CI_TRANSPORT_UART;
	}
	ctx->local_muid = generate_random_muid();

	k_mutex_init(&ctx->lock);
	k_sem_init(&ctx->resp_sem, 0U, 1U);

	/*
	 * Initialise the UMP processor with our static SysEx7 reassembly
	 * buffer and wire the typed MIDI-CI callbacks before registering.
	 */
	midi2_proc_init(&ctx->proc, ctx->sysex_rx_buf,
			(uint16_t)sizeof(ctx->sysex_rx_buf), NULL, 0U);
	ctx->proc.on_sysex7 = on_sysex7_reassembled;
	ctx->proc.context = ctx;

	midi2_ci_dispatch_init(&ctx->ci_dp);
	ctx->ci_dp.context = ctx;
	ctx->ci_dp.on_discovery = on_ci_discovery;
	ctx->ci_dp.on_discovery_reply = on_ci_discovery_reply;
	ctx->ci_dp.on_pe_capability_reply = on_ci_pe_capability_reply;
	ctx->ci_dp.on_pe_get_reply = on_ci_pe_get_reply;
	ctx->ci_dp.on_pe_set_reply = on_ci_pe_set_reply;
	ctx->ci_dp.on_pe_subscribe = on_ci_pe_subscribe;
	ctx->ci_dp.on_pe_subscribe_reply = on_ci_pe_subscribe_reply;
	ctx->ci_dp.on_pe_notify = on_ci_pe_notify;
	ctx->ci_dp.on_nak = on_ci_nak;

	if (uart_dev != NULL) {
		ret = midi_set_ops(uart_dev, &midi_ci_uart_ops, ctx);
		if (ret != 0) {
			LOG_ERR("midi_set_ops failed: %d", ret);
			return ret;
		}
	}

	return 0;
}

int midi_ci_explorer_discover(struct midi_ci_explorer *ctx,
			      uint8_t ci_version,
			      struct midi_ci_peer_info *out_peer,
			      uint32_t timeout_ms)
{
	uint16_t tx_len;
	uint8_t ver;
	int ret;

	if (ctx == NULL) {
		return -EINVAL;
	}

	if (ci_version == MIDI2_CI_VERSION_1) {
		ver = MIDI2_CI_VERSION_1;
	} else {
		ver = MIDI2_CI_VERSION_2;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	prepare_wait_locked(ctx, MIDI_CI_WAIT_DISCOVERY, 0U);
	tx_len = midi2_ci_build_discovery(
		ctx->sysex_tx_buf, ver, ctx->local_muid,
		MIDI_CI_LOCAL_MFR_ID, MIDI_CI_LOCAL_FAMILY_ID,
		MIDI_CI_LOCAL_MODEL_ID, MIDI_CI_LOCAL_SW_REV,
		MIDI2_CI_CAT_PROPERTY_EXCHANGE, MIDI_CI_SYSEX_RX_BUF_SIZE, 0U);
	k_mutex_unlock(&ctx->lock);

	ret = midi_ci_send_sysex(ctx, ctx->sysex_tx_buf, tx_len);
	if (ret != 0) {
		k_mutex_lock(&ctx->lock, K_FOREVER);
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	ret = k_sem_take(&ctx->resp_sem, K_MSEC(timeout_ms));

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->wait_type = MIDI_CI_WAIT_NONE;

	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return -ETIMEDOUT;
	}

	if (ctx->nak.received) {
		k_mutex_unlock(&ctx->lock);
		return -EIO;
	}

	if (out_peer != NULL) {
		*out_peer = ctx->peer;
	}
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_pe_cap(struct midi_ci_explorer *ctx,
			    struct midi_ci_pe_caps *out_caps,
			    uint32_t timeout_ms)
{
	uint16_t tx_len;
	uint8_t ver;
	int ret;

	if (ctx == NULL || out_caps == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = check_pe_peer_locked(ctx);
	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	prepare_wait_locked(ctx, MIDI_CI_WAIT_PE_CAP, 0U);
	ver = negotiated_ci_version(&ctx->peer);
	tx_len = midi2_ci_build_pe_capability(
		ctx->sysex_tx_buf, ver, ctx->local_muid, ctx->peer.muid,
		MIDI_CI_LOCAL_PE_SIMULTANEOUS, MIDI_CI_LOCAL_PE_VER_MAJOR,
		MIDI_CI_LOCAL_PE_VER_MINOR);
	k_mutex_unlock(&ctx->lock);

	ret = midi_ci_send_sysex(ctx, ctx->sysex_tx_buf, tx_len);
	if (ret != 0) {
		k_mutex_lock(&ctx->lock, K_FOREVER);
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	ret = k_sem_take(&ctx->resp_sem, K_MSEC(timeout_ms));

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->wait_type = MIDI_CI_WAIT_NONE;

	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return -ETIMEDOUT;
	}

	if (ctx->nak.received) {
		k_mutex_unlock(&ctx->lock);
		return -EIO;
	}

	*out_caps = ctx->pe_caps;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_pe_get(struct midi_ci_explorer *ctx,
			    const char *resource,
			    const char *extra_json,
			    struct midi_ci_pe_response *out_resp,
			    uint32_t timeout_ms)
{
	char hdr_json[MIDI_CI_PE_HEADER_BUF_SIZE];
	int hdr_len;
	uint16_t tx_len;
	uint8_t req_id;
	uint8_t ver;
	int ret;

	if (ctx == NULL || resource == NULL || out_resp == NULL) {
		return -EINVAL;
	}

	hdr_len = build_pe_header_json(hdr_json, sizeof(hdr_json),
				       resource, extra_json);
	if (hdr_len < 0) {
		return hdr_len;
	}

	if ((size_t)hdr_len + MIDI_CI_PE_FRAME_OVERHEAD >
	    sizeof(ctx->sysex_tx_buf)) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = check_pe_peer_locked(ctx);
	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	req_id = alloc_request_id_locked(ctx);
	prepare_wait_locked(ctx, MIDI_CI_WAIT_PE_GET, req_id);
	ver = negotiated_ci_version(&ctx->peer);

	tx_len = midi2_ci_build_pe_get(ctx->sysex_tx_buf, ver,
				       ctx->local_muid, ctx->peer.muid,
				       req_id, (const uint8_t *)hdr_json,
				       (uint16_t)hdr_len);
	k_mutex_unlock(&ctx->lock);

	ret = midi_ci_send_sysex(ctx, ctx->sysex_tx_buf, tx_len);
	if (ret != 0) {
		k_mutex_lock(&ctx->lock, K_FOREVER);
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	ret = k_sem_take(&ctx->resp_sem, K_MSEC(timeout_ms));

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->wait_type = MIDI_CI_WAIT_NONE;
	fill_pe_response_locked(ctx, out_resp);

	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return -ETIMEDOUT;
	}

	if (ctx->nak.received) {
		k_mutex_unlock(&ctx->lock);
		return -EIO;
	}

	k_mutex_unlock(&ctx->lock);
	return 0;
}

int midi_ci_explorer_pe_set(struct midi_ci_explorer *ctx,
			    const char *resource,
			    const char *json_body,
			    struct midi_ci_pe_response *out_resp,
			    uint32_t timeout_ms)
{
	char hdr_json[MIDI_CI_PE_HEADER_BUF_SIZE];
	int hdr_len;
	size_t body_total;
	size_t max_frame;
	size_t chunk_cap;
	uint16_t num_chunks;
	uint16_t chunk_idx;
	size_t offset;
	uint8_t req_id;
	uint8_t ver;
	uint32_t peer_muid;
	int ret;

	if (ctx == NULL || resource == NULL || json_body == NULL ||
	    out_resp == NULL) {
		return -EINVAL;
	}

	hdr_len = build_pe_header_json(hdr_json, sizeof(hdr_json),
				       resource, NULL);
	if (hdr_len < 0) {
		return hdr_len;
	}

	body_total = strlen(json_body);

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = check_pe_peer_locked(ctx);
	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	max_frame = ctx->peer.max_sysex_size;
	if (max_frame < MIDI_CI_MIN_SYSEX_SIZE) {
		max_frame = MIDI_CI_MIN_SYSEX_SIZE;
	}
	if (max_frame > sizeof(ctx->sysex_tx_buf)) {
		max_frame = sizeof(ctx->sysex_tx_buf);
	}
	if (max_frame <= (size_t)hdr_len + MIDI_CI_PE_FRAME_OVERHEAD +
			 MIDI_CI_SYSEX_DELIM_BYTES) {
		k_mutex_unlock(&ctx->lock);
		return -EMSGSIZE;
	}

	chunk_cap = max_frame - (size_t)hdr_len - MIDI_CI_PE_FRAME_OVERHEAD -
		    MIDI_CI_SYSEX_DELIM_BYTES;

	if (body_total == 0U) {
		num_chunks = 1U;
	} else {
		num_chunks = (uint16_t)((body_total + chunk_cap - 1U) /
					chunk_cap);
	}

	req_id = alloc_request_id_locked(ctx);
	prepare_wait_locked(ctx, MIDI_CI_WAIT_PE_SET, req_id);
	ver = negotiated_ci_version(&ctx->peer);
	peer_muid = ctx->peer.muid;
	k_mutex_unlock(&ctx->lock);

	offset = 0U;
	for (chunk_idx = 1U; chunk_idx <= num_chunks; chunk_idx++) {
		const uint8_t *chunk_hdr;
		uint16_t chunk_hdr_len;
		size_t remaining;
		uint16_t chunk_body_len;
		uint16_t tx_len;

		if (chunk_idx == 1U) {
			chunk_hdr = (const uint8_t *)hdr_json;
			chunk_hdr_len = (uint16_t)hdr_len;
		} else {
			chunk_hdr = NULL;
			chunk_hdr_len = 0U;
		}

		remaining = body_total - offset;
		if (remaining > chunk_cap) {
			chunk_body_len = (uint16_t)chunk_cap;
		} else {
			chunk_body_len = (uint16_t)remaining;
		}

		tx_len = midi2_ci_build_pe_set(
			ctx->sysex_tx_buf, ver, ctx->local_muid, peer_muid,
			req_id, chunk_hdr, chunk_hdr_len, num_chunks,
			chunk_idx, (const uint8_t *)&json_body[offset],
			chunk_body_len);

		ret = midi_ci_send_sysex(ctx, ctx->sysex_tx_buf, tx_len);
		if (ret != 0) {
			k_mutex_lock(&ctx->lock, K_FOREVER);
			ctx->wait_type = MIDI_CI_WAIT_NONE;
			k_mutex_unlock(&ctx->lock);
			return ret;
		}

		offset += chunk_body_len;
	}

	ret = k_sem_take(&ctx->resp_sem, K_MSEC(timeout_ms));

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->wait_type = MIDI_CI_WAIT_NONE;
	fill_pe_response_locked(ctx, out_resp);

	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return -ETIMEDOUT;
	}

	if (ctx->nak.received) {
		k_mutex_unlock(&ctx->lock);
		return -EIO;
	}

	k_mutex_unlock(&ctx->lock);
	return 0;
}

/**
 * @brief Internal helper to send a PE Subscription (0x38) and await 0x39 reply.
 */
static int send_pe_subscribe_hdr(struct midi_ci_explorer *ctx,
				 const char *hdr_json,
				 uint16_t hdr_len,
				 struct midi_ci_pe_response *out_resp,
				 uint32_t timeout_ms)
{
	uint16_t tx_len;
	uint8_t req_id;
	uint8_t ver;
	int ret;

	if ((size_t)hdr_len + MIDI_CI_PE_FRAME_OVERHEAD >
	    sizeof(ctx->sysex_tx_buf)) {
		return -EMSGSIZE;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = check_pe_peer_locked(ctx);
	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	req_id = alloc_request_id_locked(ctx);
	prepare_wait_locked(ctx, MIDI_CI_WAIT_PE_SUBSCRIBE, req_id);
	ver = negotiated_ci_version(&ctx->peer);

	tx_len = midi2_ci_build_pe_subscribe(
		ctx->sysex_tx_buf, ver, ctx->local_muid, ctx->peer.muid,
		req_id, (const uint8_t *)hdr_json, hdr_len, 1U, 1U, NULL, 0U);
	k_mutex_unlock(&ctx->lock);

	ret = midi_ci_send_sysex(ctx, ctx->sysex_tx_buf, tx_len);
	if (ret != 0) {
		k_mutex_lock(&ctx->lock, K_FOREVER);
		ctx->wait_type = MIDI_CI_WAIT_NONE;
		k_mutex_unlock(&ctx->lock);
		return ret;
	}

	ret = k_sem_take(&ctx->resp_sem, K_MSEC(timeout_ms));

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->wait_type = MIDI_CI_WAIT_NONE;
	fill_pe_response_locked(ctx, out_resp);

	if (ret != 0) {
		k_mutex_unlock(&ctx->lock);
		return -ETIMEDOUT;
	}

	if (ctx->nak.received) {
		k_mutex_unlock(&ctx->lock);
		return -EIO;
	}

	k_mutex_unlock(&ctx->lock);
	return 0;
}

int midi_ci_explorer_pe_subscribe(struct midi_ci_explorer *ctx,
				  const char *resource,
				  const char *extra_json,
				  struct midi_ci_pe_response *out_resp,
				  uint32_t timeout_ms)
{
	char combined_extra[MIDI_CI_PE_HEADER_BUF_SIZE];
	char hdr_json[MIDI_CI_PE_HEADER_BUF_SIZE];
	const char *inner_start;
	size_t inner_len;
	int written;
	int hdr_len;

	if (ctx == NULL || resource == NULL || out_resp == NULL) {
		return -EINVAL;
	}

	if (extra_json == NULL || extra_json[0] == '\0') {
		written = snprintf(combined_extra, sizeof(combined_extra),
				   "\"command\":\"start\"");
	} else {
		inner_start = extra_json;
		inner_len = strlen(extra_json);
		if (inner_len >= 2U && inner_start[0] == '{' &&
		    inner_start[inner_len - 1U] == '}') {
			inner_start++;
			inner_len -= 2U;
		}
		if (inner_len == 0U) {
			written = snprintf(combined_extra,
					   sizeof(combined_extra),
					   "\"command\":\"start\"");
		} else {
			written = snprintf(combined_extra,
					   sizeof(combined_extra),
					   "\"command\":\"start\",%.*s",
					   (int)inner_len, inner_start);
		}
	}

	if (written < 0 || (size_t)written >= sizeof(combined_extra)) {
		return -ENOMEM;
	}

	hdr_len = build_pe_header_json(hdr_json, sizeof(hdr_json),
				       resource, combined_extra);
	if (hdr_len < 0) {
		return hdr_len;
	}

	return send_pe_subscribe_hdr(ctx, hdr_json, (uint16_t)hdr_len,
				     out_resp, timeout_ms);
}

int midi_ci_explorer_pe_unsubscribe(struct midi_ci_explorer *ctx,
				    const char *resource,
				    const char *subscribe_id,
				    struct midi_ci_pe_response *out_resp,
				    uint32_t timeout_ms)
{
	char extra[MIDI_CI_PE_HEADER_BUF_SIZE];
	char hdr_json[MIDI_CI_PE_HEADER_BUF_SIZE];
	int written;
	int hdr_len;

	if (ctx == NULL || resource == NULL || subscribe_id == NULL ||
	    out_resp == NULL) {
		return -EINVAL;
	}

	written = snprintf(extra, sizeof(extra),
			   "\"command\":\"end\",\"subscribeId\":\"%s\"",
			   subscribe_id);
	if (written < 0 || (size_t)written >= sizeof(extra)) {
		return -ENOMEM;
	}

	hdr_len = build_pe_header_json(hdr_json, sizeof(hdr_json),
				       resource, extra);
	if (hdr_len < 0) {
		return hdr_len;
	}

	return send_pe_subscribe_hdr(ctx, hdr_json, (uint16_t)hdr_len,
				     out_resp, timeout_ms);
}

uint32_t midi_ci_explorer_get_local_muid(const struct midi_ci_explorer *ctx)
{
	if (ctx == NULL) {
		return 0U;
	}

	return ctx->local_muid;
}

int midi_ci_explorer_get_peer(struct midi_ci_explorer *ctx,
			      struct midi_ci_peer_info *out_peer)
{
	if (ctx == NULL || out_peer == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	*out_peer = ctx->peer;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

const struct device *midi_ci_explorer_get_device(const struct midi_ci_explorer *ctx)
{
	if (ctx == NULL) {
		return NULL;
	}

	return ctx->midi_dev;
}

const struct device *midi_ci_explorer_get_usb_device(
	const struct midi_ci_explorer *ctx)
{
	if (ctx == NULL) {
		return NULL;
	}

	return ctx->usb_dev;
}

int midi_ci_explorer_set_transport(struct midi_ci_explorer *ctx,
				   enum midi_ci_transport transport)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	if (transport == MIDI_CI_TRANSPORT_USB && ctx->usb_dev == NULL) {
		return -ENODEV;
	}

	if (transport == MIDI_CI_TRANSPORT_UART && ctx->midi_dev == NULL) {
		return -ENODEV;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->transport = transport;
	midi2_proc_init(&ctx->proc, ctx->sysex_rx_buf,
			(uint16_t)sizeof(ctx->sysex_rx_buf), NULL, 0U);
	ctx->proc.on_sysex7 = on_sysex7_reassembled;
	ctx->proc.context = ctx;
	memset(&ctx->peer, 0, sizeof(ctx->peer));
	ctx->local_muid = generate_random_muid();
	k_mutex_unlock(&ctx->lock);

	return 0;
}

enum midi_ci_transport midi_ci_explorer_get_transport(
	struct midi_ci_explorer *ctx)
{
	enum midi_ci_transport transport;

	if (ctx == NULL) {
		return MIDI_CI_TRANSPORT_UART;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	transport = ctx->transport;
	k_mutex_unlock(&ctx->lock);

	return transport;
}

int midi_ci_explorer_set_debug(struct midi_ci_explorer *ctx, bool enabled)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->debug_enabled = enabled;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_get_traffic_stats(struct midi_ci_explorer *ctx,
				       struct midi_ci_traffic_stats *out_stats)
{
	if (ctx == NULL || out_stats == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	*out_stats = ctx->traffic;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_set_notify_cb(struct midi_ci_explorer *ctx,
				   midi_ci_notify_cb_t cb, void *user_data)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->notify_cb = cb;
	ctx->notify_user_data = user_data;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_set_cc_cb(struct midi_ci_explorer *ctx,
			       midi_ci_cc_cb_t cb, void *user_data)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ctx->cc_cb = cb;
	ctx->cc_user_data = user_data;
	k_mutex_unlock(&ctx->lock);

	return 0;
}

int midi_ci_explorer_reset_muid(struct midi_ci_explorer *ctx)
{
	uint8_t inv_buf[MIDI_CI_DISCOVERY_REPLY_BUF_LEN];
	uint16_t inv_len;
	uint32_t old_muid;
	uint32_t new_muid;
	uint8_t ver = MIDI2_CI_VERSION_1;

	if (ctx == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	old_muid = ctx->local_muid;
	if (ctx->peer.valid) {
		ver = negotiated_ci_version(&ctx->peer);
	}
	do {
		new_muid = generate_random_muid();
	} while (new_muid == old_muid);

	ctx->local_muid = new_muid;
	ctx->next_request_id = 0U;
	memset(&ctx->peer, 0, sizeof(ctx->peer));
	k_mutex_unlock(&ctx->lock);

	inv_len = midi2_ci_build_invalidate_muid(inv_buf, ver, old_muid,
						 old_muid);
	(void)midi_ci_send_sysex(ctx, inv_buf, inv_len);

	LOG_INF("Rotated local MUID 0x%07X -> 0x%07X", old_muid, new_muid);
	return 0;
}
