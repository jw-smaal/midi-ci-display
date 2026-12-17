/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_ci_explorer.h
 * @brief MIDI-CI Property Exchange explorer engine over Zephyr MIDI UMP transport.
 *
 * Bridges the Zephyr MIDI UART driver (``<zephyr/drivers/midi.h>``) with the
 * ``sauloverissimo/midi2`` UMP SysEx7 reassembler and MIDI-CI dispatcher:
 *
 * @code
 *   TX: shell thread -> midi2_ci_build_*() -> midi2_proc_send_sysex7()
 *       -> midi_send() [zephyr-midi] -> 31,250 baud DIN5 MIDI OUT
 *
 *   RX: 31,250 baud DIN5 MIDI IN -> midi_uart ISR/RX thread
 *       -> midi2_proc_feed() -> midi2_ci_dispatch_feed()
 *       -> k_sem wake-up to shell thread (or async notification log)
 * @endcode
 *
 * All state and reassembly buffers are encapsulated in ``struct
 * midi_ci_explorer`` with no dynamic allocation on the MIDI RX or TX paths.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#ifndef MIDI_CI_EXPLORER_H_
#define MIDI_CI_EXPLORER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/audio/midi.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/usb/class/usbd_midi2.h>

#include <midi2_ci_dispatch.h>
#include <midi2_ci_msg.h>
#include <midi2_proc.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief UMP group index used for 5-pin DIN MIDI 1.0 transport. */
#define MIDI_CI_UMP_GROUP		0U

/** @brief Bitmask for valid 28-bit MIDI-CI MUID values. */
#define MIDI_CI_MUID_MASK		0x0FFFFFFFU

/** @brief Reserved zero MUID value (prohibited by M2-101-UM). */
#define MIDI_CI_MUID_RESERVED_ZERO	0x00000000U

/** @brief Educational / non-commercial SysEx manufacturer ID (0x7D). */
#define MIDI_CI_LOCAL_MFR_ID		0x7D0000U

/** @brief Local device family identifier advertised in Discovery messages. */
#define MIDI_CI_LOCAL_FAMILY_ID		0x0001U

/** @brief Local device model identifier advertised in Discovery messages. */
#define MIDI_CI_LOCAL_MODEL_ID		0x0001U

/** @brief Local software revision advertised in Discovery messages (0.1.0.0). */
#define MIDI_CI_LOCAL_SW_REV		0x00010000U

/** @brief Default synchronous reply timeout in milliseconds. */
#define MIDI_CI_DEFAULT_TIMEOUT_MS	3000U

/** @brief Maximum single incoming SysEx7 payload size (excluding F0/F7). */
#define MIDI_CI_SYSEX_RX_BUF_SIZE	2048U

/** @brief Maximum single outgoing MIDI-CI SysEx payload size (excluding F0/F7). */
#define MIDI_CI_SYSEX_TX_BUF_SIZE	1024U

/** @brief Maximum Property Exchange JSON header size in bytes (including NUL). */
#define MIDI_CI_PE_HEADER_BUF_SIZE	512U

/** @brief Maximum reassembled Property Exchange JSON body size in bytes. */
#define MIDI_CI_PE_BODY_BUF_SIZE	8192U

/** @brief Maximum reassembled unsolicited PE notification body size in bytes. */
#define MIDI_CI_NOTIFY_BODY_BUF_SIZE	4096U

/** @brief Maximum NAK diagnostic text buffer size in bytes. */
#define MIDI_CI_NAK_MSG_BUF_SIZE	128U

/** @brief Local Property Exchange simultaneous request capacity. */
#define MIDI_CI_LOCAL_PE_SIMULTANEOUS	1U

/** @brief Local Property Exchange protocol version major. */
#define MIDI_CI_LOCAL_PE_VER_MAJOR	0U

/** @brief Local Property Exchange protocol version minor. */
#define MIDI_CI_LOCAL_PE_VER_MINOR	0U

/**
 * @brief Traffic counters tracked by the MIDI-CI Explorer instance.
 */
struct midi_ci_traffic_stats {
	/** @brief Number of outgoing SysEx payloads submitted to transport. */
	uint32_t tx_sysex_count;
	/** @brief Number of incoming UMP packets received from midi_uart. */
	uint32_t rx_ump_count;
	/** @brief Number of complete incoming SysEx7 payloads reassembled. */
	uint32_t rx_sysex_count;
};

/**
 * @brief Discovered MIDI-CI peer identity and capability metadata.
 */
struct midi_ci_peer_info {
	/** @brief True when a peer has replied to Discovery. */
	bool valid;
	/** @brief Peer 28-bit MUID. */
	uint32_t muid;
	/** @brief Peer 3-byte SysEx Manufacturer ID packed as id1<<16|id2<<8|id3. */
	uint32_t mfr_id;
	/** @brief Peer 14-bit Device Family ID. */
	uint16_t family_id;
	/** @brief Peer 14-bit Device Model ID. */
	uint16_t model_id;
	/** @brief Peer 4-byte Software Revision Level. */
	uint32_t sw_rev;
	/** @brief Peer Capability Inquiry Category Supported bitmap. */
	uint8_t ci_category;
	/** @brief Peer maximum receivable SysEx size in bytes. */
	uint32_t max_sysex_size;
	/** @brief Peer MIDI-CI message format version. */
	uint8_t version;
	/** @brief Peer Output Path ID (MIDI-CI v2+). */
	uint8_t output_path_id;
	/** @brief Peer Function Block (MIDI-CI v2+). */
	uint8_t function_block;
};

/**
 * @brief Peer Property Exchange capabilities returned by Inquiry: PE Capabilities.
 */
struct midi_ci_pe_caps {
	/** @brief Maximum simultaneous Property Exchange requests supported by peer. */
	uint8_t num_simultaneous_requests;
	/** @brief Peer Property Exchange major version (MIDI-CI v2+). */
	uint8_t pe_ver_major;
	/** @brief Peer Property Exchange minor version (MIDI-CI v2+). */
	uint8_t pe_ver_minor;
};

/**
 * @brief MIDI-CI NAK details captured when a peer rejects a request.
 */
struct midi_ci_nak_info {
	/** @brief True if the pending transaction terminated with a NAK. */
	bool received;
	/** @brief Sub-ID#2 of the original request that was NAKed. */
	uint8_t orig_sub_id;
	/** @brief MIDI-CI NAK status code (Table 16). */
	uint8_t status_code;
	/** @brief MIDI-CI NAK status data byte. */
	uint8_t status_data;
	/** @brief Optional NUL-terminated ASCII diagnostic message from peer. */
	char message[MIDI_CI_NAK_MSG_BUF_SIZE];
};

/**
 * @brief Result view of a completed Property Exchange Get or Set transaction.
 */
struct midi_ci_pe_response {
	/** @brief Pointer to NUL-terminated JSON header buffer inside explorer state. */
	const char *header;
	/** @brief Byte length of the JSON header string. */
	size_t header_len;
	/** @brief Pointer to NUL-terminated reassembled JSON body buffer. */
	const char *body;
	/** @brief Byte length of the reassembled JSON body string. */
	size_t body_len;
	/** @brief Total number of chunks reported by the peer. */
	uint16_t num_chunks;
	/** @brief Number of chunks received for this transaction. */
	uint16_t chunks_received;
	/** @brief True if body data exceeded MIDI_CI_PE_BODY_BUF_SIZE and was truncated. */
	bool truncated;
	/** @brief Populated if the peer responded with a MIDI-CI NAK. */
	struct midi_ci_nak_info nak;
};

/**
 * @brief Selectable MIDI UMP transport backend.
 */
enum midi_ci_transport {
	/** @brief USB-MIDI 1.0 / 2.0 device class (Zephyr usbd_midi2). */
	MIDI_CI_TRANSPORT_USB = 0,
	/** @brief 5-pin DIN MIDI 1.0 serial UART (zephyr-midi). */
	MIDI_CI_TRANSPORT_UART,
};

/**
 * @brief Internal waiter state identifying the active synchronous transaction.
 */
enum midi_ci_wait_type {
	/** @brief No synchronous request is in progress. */
	MIDI_CI_WAIT_NONE = 0,
	/** @brief Awaiting Reply to Discovery (0x71). */
	MIDI_CI_WAIT_DISCOVERY,
	/** @brief Awaiting Reply to PE Capabilities (0x31). */
	MIDI_CI_WAIT_PE_CAP,
	/** @brief Awaiting Reply to PE Get Property Data (0x35). */
	MIDI_CI_WAIT_PE_GET,
	/** @brief Awaiting Reply to PE Set Property Data (0x37). */
	MIDI_CI_WAIT_PE_SET,
	/** @brief Awaiting Reply to PE Subscription (0x39). */
	MIDI_CI_WAIT_PE_SUBSCRIBE,
};

/**
 * @brief Callback invoked when an asynchronous PE notification completes.
 *
 * Called from the ``midi_uart`` RX thread context with NUL-terminated header
 * and body JSON strings. Implementations must not call synchronous
 * ``midi_ci_explorer_*()`` request functions directly from this callback;
 * defer follow-up queries to a workqueue instead.
 *
 * @param header     NUL-terminated JSON header string.
 * @param header_len Byte length of @p header.
 * @param body       NUL-terminated JSON body string (may be empty).
 * @param body_len   Byte length of @p body.
 * @param user_data  Opaque pointer passed to midi_ci_explorer_set_notify_cb().
 */
typedef void (*midi_ci_notify_cb_t)(const char *header, size_t header_len,
				    const char *body, size_t body_len,
				    void *user_data);

/**
 * @brief Callback invoked when a MIDI 1.0 Control Change UMP arrives.
 *
 * Called from the ``midi_uart`` RX thread context.
 *
 * @param channel   1-based MIDI channel (1..16).
 * @param cc        7-bit Control Change number (0..127).
 * @param value     7-bit Control Change value (0..127).
 * @param user_data Opaque pointer passed to midi_ci_explorer_set_cc_cb().
 */
typedef void (*midi_ci_cc_cb_t)(uint8_t channel, uint8_t cc, uint8_t value,
				void *user_data);

/**
 * @brief Encapsulated runtime state for a MIDI-CI Explorer instance.
 *
 * All buffers are statically sized within this structure; no dynamic allocation
 * is performed on the MIDI receive or transmit paths.
 */
struct midi_ci_explorer {
	/** @brief Underlying Zephyr MIDI UART device (e.g. midi0). */
	const struct device *midi_dev;
	/** @brief Underlying Zephyr USB-MIDI device (e.g. usb_midi). */
	const struct device *usb_dev;
	/** @brief Currently active MIDI UMP transport backend. */
	enum midi_ci_transport transport;
	/** @brief Locally generated random 28-bit MUID. */
	uint32_t local_muid;
	/** @brief Monotonically incrementing 7-bit PE Request ID (0..127). */
	uint8_t next_request_id;

	/** @brief UMP stream processor and SysEx7 reassembler state. */
	midi2_proc_state proc;
	/** @brief Typed MIDI-CI message dispatcher state. */
	midi2_ci_dispatch ci_dp;

	/** @brief Mutex protecting shared state between RX thread and shell thread. */
	struct k_mutex lock;
	/** @brief Semaphore signaled by RX callbacks when a reply completes. */
	struct k_sem resp_sem;

	/** @brief Currently awaited reply category. */
	enum midi_ci_wait_type wait_type;
	/** @brief Request ID expected for an active PE Get/Set transaction. */
	uint8_t pending_req_id;
	/** @brief True once the active synchronous transaction has completed. */
	bool resp_ready;

	/** @brief Most recently discovered MIDI-CI peer information. */
	struct midi_ci_peer_info peer;
	/** @brief Most recently queried peer Property Exchange capabilities. */
	struct midi_ci_pe_caps pe_caps;
	/** @brief Most recent NAK details received during a transaction. */
	struct midi_ci_nak_info nak;

	/** @brief Single-SysEx7 reassembly buffer for midi2_proc. */
	uint8_t sysex_rx_buf[MIDI_CI_SYSEX_RX_BUF_SIZE];
	/** @brief Outgoing MIDI-CI SysEx construction buffer. */
	uint8_t sysex_tx_buf[MIDI_CI_SYSEX_TX_BUF_SIZE];

	/** @brief NUL-terminated Property Exchange reply header buffer. */
	char pe_header_buf[MIDI_CI_PE_HEADER_BUF_SIZE];
	/** @brief Byte length of valid header data in pe_header_buf. */
	size_t pe_header_len;

	/** @brief NUL-terminated multi-chunk Property Exchange reply body buffer. */
	char pe_body_buf[MIDI_CI_PE_BODY_BUF_SIZE];
	/** @brief Byte length of valid body data in pe_body_buf. */
	size_t pe_body_len;
	/** @brief Total chunks announced by peer for the active PE transaction. */
	uint16_t pe_num_chunks;
	/** @brief Count of chunks received for the active PE transaction. */
	uint16_t pe_chunks_received;
	/** @brief True if incoming PE body bytes were truncated at buffer limit. */
	bool pe_truncated;

	/** @brief NUL-terminated buffer for incoming PE notification header. */
	char notify_header_buf[MIDI_CI_PE_HEADER_BUF_SIZE];
	/** @brief Byte length of valid header in notify_header_buf. */
	size_t notify_header_len;
	/** @brief NUL-terminated buffer for incoming multi-chunk PE notification body. */
	char notify_body_buf[MIDI_CI_NOTIFY_BODY_BUF_SIZE];
	/** @brief Byte length of valid body in notify_body_buf. */
	size_t notify_body_len;
	/** @brief True if incoming PE notification body exceeded buffer limit. */
	bool notify_truncated;
	/** @brief Optional application callback for completed PE notifications. */
	midi_ci_notify_cb_t notify_cb;
	/** @brief Opaque user context forwarded to notify_cb. */
	void *notify_user_data;
	/** @brief Optional application callback for incoming MIDI 1.0 CC packets. */
	midi_ci_cc_cb_t cc_cb;
	/** @brief Opaque user context forwarded to cc_cb. */
	void *cc_user_data;

	/** @brief When true, log TX/RX SysEx hex dumps and incoming UMP packets. */
	bool debug_enabled;
	/** @brief Cumulative TX/RX packet counters. */
	struct midi_ci_traffic_stats traffic;
};

/**
 * @brief Initialize a MIDI-CI Explorer instance and attach MIDI transports.
 *
 * Generates a valid random 28-bit MUID, initializes synchronization primitives,
 * configures ``midi2_proc`` and ``midi2_ci_dispatch``, and registers the UART
 * UMP RX callback with ``midi_set_ops()``. Defaults active transport to USB
 * when @p usb_dev is provided, otherwise UART.
 *
 * @param ctx      Caller-allocated explorer state structure.
 * @param uart_dev Ready Zephyr MIDI UART device instance (or NULL).
 * @param usb_dev  Ready Zephyr USB-MIDI device instance (or NULL).
 * @return 0 on success, or negative errno on failure.
 */
int midi_ci_explorer_init(struct midi_ci_explorer *ctx,
			  const struct device *uart_dev,
			  const struct device *usb_dev);

/**
 * @brief Transmit a single Universal MIDI Packet over the active transport.
 *
 * Retries briefly on ``-ENOBUFS`` back-pressure.
 *
 * @param ctx Initialized explorer instance.
 * @param ump Universal MIDI Packet to transmit.
 * @return 0 on success, or negative errno on failure.
 */
int midi_ci_explorer_send_ump(struct midi_ci_explorer *ctx,
			      const struct midi_ump ump);

/**
 * @brief Feed an incoming Universal MIDI Packet from a transport RX callback.
 *
 * Packets arriving on a non-active transport are ignored.
 *
 * @param ctx Initialized explorer instance.
 * @param src Transport from which @p ump was received.
 * @param ump Received Universal MIDI Packet.
 */
void midi_ci_explorer_feed_ump(struct midi_ci_explorer *ctx,
			       enum midi_ci_transport src,
			       const struct midi_ump ump);

/**
 * @brief Switch the active MIDI UMP transport at runtime.
 *
 * Clears cached peer state and resets the SysEx7 reassembler.
 *
 * @param ctx       Initialized explorer instance.
 * @param transport Desired transport backend.
 * @return 0 on success, ``-ENODEV`` if the requested transport is unbound,
 *         or ``-EINVAL`` on NULL arguments.
 */
int midi_ci_explorer_set_transport(struct midi_ci_explorer *ctx,
				   enum midi_ci_transport transport);

/**
 * @brief Query the currently active MIDI UMP transport backend.
 *
 * @param ctx Initialized explorer instance.
 * @return Active transport (defaults to ``MIDI_CI_TRANSPORT_UART`` if NULL).
 */
enum midi_ci_transport midi_ci_explorer_get_transport(
	struct midi_ci_explorer *ctx);

/**
 * @brief Retrieve the underlying Zephyr USB-MIDI device bound to this explorer.
 *
 * @param ctx Initialized explorer instance.
 * @return Pointer to the bound USB-MIDI ``struct device``, or NULL.
 */
const struct device *midi_ci_explorer_get_usb_device(
	const struct midi_ci_explorer *ctx);

/**
 * @brief Broadcast a MIDI-CI Discovery Request and wait for a Discovery Reply.
 *
 * Stores the responding peer's MUID and capabilities inside @p ctx.
 *
 * @param ctx        Initialized explorer instance.
 * @param ci_version MIDI-CI message format version (MIDI2_CI_VERSION_1 or
 *                   MIDI2_CI_VERSION_2).
 * @param out_peer   Optional output pointer receiving discovered peer metadata.
 * @param timeout_ms Maximum time to wait for a reply in milliseconds.
 * @return 0 on success, ``-ETIMEDOUT`` if no peer replied, ``-EIO`` on NAK,
 *         or negative errno on transport or argument error.
 */
int midi_ci_explorer_discover(struct midi_ci_explorer *ctx,
			      uint8_t ci_version,
			      struct midi_ci_peer_info *out_peer,
			      uint32_t timeout_ms);

/**
 * @brief Query Property Exchange Capabilities from the discovered peer.
 *
 * @param ctx        Initialized explorer instance with a discovered peer.
 * @param out_caps   Output structure receiving PE capabilities.
 * @param timeout_ms Maximum time to wait for a reply in milliseconds.
 * @return 0 on success, ``-ENOTCONN`` if no peer has been discovered,
 *         ``-ENOTSUP`` if the peer does not advertise Property Exchange,
 *         ``-ETIMEDOUT`` on timeout, ``-EIO`` on NAK, or negative errno.
 */
int midi_ci_explorer_pe_cap(struct midi_ci_explorer *ctx,
			    struct midi_ci_pe_caps *out_caps,
			    uint32_t timeout_ms);

/**
 * @brief Send a Property Exchange Get Property Data inquiry and collect all chunks.
 *
 * @param ctx        Initialized explorer instance with a discovered peer.
 * @param resource   Property Exchange resource name (e.g. ``ResourceList``).
 * @param extra_json Optional extra JSON fields (e.g. ``{"offset":0,"limit":16}``)
 *                   or NULL if none.
 * @param out_resp   Output structure populated with header/body pointers and lengths.
 * @param timeout_ms Maximum time to wait for all chunks in milliseconds.
 * @return 0 on success, ``-ENOTCONN`` if no peer has been discovered,
 *         ``-ENOTSUP`` if the peer does not advertise Property Exchange,
 *         ``-ETIMEDOUT`` on timeout, ``-EIO`` on NAK, or negative errno.
 */
int midi_ci_explorer_pe_get(struct midi_ci_explorer *ctx,
			    const char *resource,
			    const char *extra_json,
			    struct midi_ci_pe_response *out_resp,
			    uint32_t timeout_ms);

/**
 * @brief Send a Property Exchange Set Property Data inquiry and wait for status reply.
 *
 * @param ctx        Initialized explorer instance with a discovered peer.
 * @param resource   Property Exchange resource name.
 * @param json_body  JSON payload body to send.
 * @param out_resp   Output structure populated with status header/body pointers.
 * @param timeout_ms Maximum time to wait for reply in milliseconds.
 * @return 0 on success, ``-ENOTCONN`` if no peer has been discovered,
 *         ``-ENOTSUP`` if the peer does not advertise Property Exchange,
 *         ``-ETIMEDOUT`` on timeout, ``-EIO`` on NAK, or negative errno.
 */
int midi_ci_explorer_pe_set(struct midi_ci_explorer *ctx,
			    const char *resource,
			    const char *json_body,
			    struct midi_ci_pe_response *out_resp,
			    uint32_t timeout_ms);

/**
 * @brief Subscribe to Property Exchange updates for a resource.
 *
 * Sends a PE Subscription (0x38) with ``"command":"start"`` and waits for the
 * peer's Subscription Reply (0x39) containing ``subscribeId``.
 *
 * @param ctx        Initialized explorer instance with a discovered peer.
 * @param resource   Property Exchange resource name (e.g. ``ChannelList``).
 * @param extra_json Optional extra JSON fields, or NULL.
 * @param out_resp   Output structure populated with reply header/body pointers.
 * @param timeout_ms Maximum time to wait for reply in milliseconds.
 * @return 0 on success, ``-ENOTCONN`` if no peer has been discovered,
 *         ``-ENOTSUP`` if the peer does not advertise Property Exchange,
 *         ``-ETIMEDOUT`` on timeout, ``-EIO`` on NAK, or negative errno.
 */
int midi_ci_explorer_pe_subscribe(struct midi_ci_explorer *ctx,
				  const char *resource,
				  const char *extra_json,
				  struct midi_ci_pe_response *out_resp,
				  uint32_t timeout_ms);

/**
 * @brief Cancel an active Property Exchange subscription.
 *
 * Sends a PE Subscription (0x38) with ``"command":"end"`` and the given
 * ``subscribeId``, then waits for the peer's Subscription Reply (0x39).
 *
 * @param ctx          Initialized explorer instance with a discovered peer.
 * @param resource     Property Exchange resource name.
 * @param subscribe_id Subscription identifier returned by subscribe.
 * @param out_resp     Output structure populated with reply header/body pointers.
 * @param timeout_ms   Maximum time to wait for reply in milliseconds.
 * @return 0 on success, ``-ENOTCONN`` if no peer has been discovered,
 *         ``-ENOTSUP`` if the peer does not advertise Property Exchange,
 *         ``-ETIMEDOUT`` on timeout, ``-EIO`` on NAK, or negative errno.
 */
int midi_ci_explorer_pe_unsubscribe(struct midi_ci_explorer *ctx,
				    const char *resource,
				    const char *subscribe_id,
				    struct midi_ci_pe_response *out_resp,
				    uint32_t timeout_ms);

/**
 * @brief Retrieve the locally generated 28-bit MUID.
 *
 * @param ctx Initialized explorer instance.
 * @return Local 28-bit MUID, or 0 if @p ctx is NULL.
 */
uint32_t midi_ci_explorer_get_local_muid(const struct midi_ci_explorer *ctx);

/**
 * @brief Retrieve a snapshot of the currently discovered peer metadata.
 *
 * @param ctx      Initialized explorer instance.
 * @param out_peer Destination structure for peer metadata.
 * @return 0 on success, or ``-EINVAL`` on NULL arguments.
 */
int midi_ci_explorer_get_peer(struct midi_ci_explorer *ctx,
			      struct midi_ci_peer_info *out_peer);

/**
 * @brief Retrieve the underlying Zephyr MIDI device bound to this explorer.
 *
 * @param ctx Initialized explorer instance.
 * @return Pointer to the bound ``struct device``, or NULL if @p ctx is NULL.
 */
const struct device *midi_ci_explorer_get_device(const struct midi_ci_explorer *ctx);

/**
 * @brief Enable or disable verbose TX/RX SysEx and UMP hex logging.
 *
 * @param ctx     Initialized explorer instance.
 * @param enabled True to enable debug logging, false to disable.
 * @return 0 on success, or ``-EINVAL`` if @p ctx is NULL.
 */
int midi_ci_explorer_set_debug(struct midi_ci_explorer *ctx, bool enabled);

/**
 * @brief Retrieve cumulative TX/RX packet counters.
 *
 * @param ctx       Initialized explorer instance.
 * @param out_stats Destination structure for traffic counters.
 * @return 0 on success, or ``-EINVAL`` on NULL arguments.
 */
int midi_ci_explorer_get_traffic_stats(struct midi_ci_explorer *ctx,
				       struct midi_ci_traffic_stats *out_stats);

/**
 * @brief Register an application callback for incoming PE notifications.
 *
 * @param ctx       Initialized explorer instance.
 * @param cb        Callback function, or NULL to unregister.
 * @param user_data Opaque pointer passed to @p cb.
 * @return 0 on success, or ``-EINVAL`` if @p ctx is NULL.
 */
int midi_ci_explorer_set_notify_cb(struct midi_ci_explorer *ctx,
				   midi_ci_notify_cb_t cb, void *user_data);

/**
 * @brief Register an application callback for incoming MIDI 1.0 Control Change.
 *
 * @param ctx       Initialized explorer instance.
 * @param cb        Callback function, or NULL to unregister.
 * @param user_data Opaque pointer passed to @p cb.
 * @return 0 on success, or ``-EINVAL`` if @p ctx is NULL.
 */
int midi_ci_explorer_set_cc_cb(struct midi_ci_explorer *ctx,
			       midi_ci_cc_cb_t cb, void *user_data);

/**
 * @brief Invalidate the current local MUID and generate a fresh random MUID.
 *
 * Broadcasts MIDI-CI Invalidate MUID (0x7E) for the previous MUID so any
 * connected peer releases active subscriptions, then selects a new 28-bit
 * MUID and clears cached peer state.
 *
 * @param ctx Initialized explorer instance.
 * @return 0 on success, or ``-EINVAL`` if @p ctx is NULL.
 */
int midi_ci_explorer_reset_muid(struct midi_ci_explorer *ctx);

#ifdef __cplusplus
}
#endif

#endif /* MIDI_CI_EXPLORER_H_ */
