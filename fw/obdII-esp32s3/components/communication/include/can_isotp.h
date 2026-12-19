#ifndef CARMON_CAN_ISOTP_H
#define	CARMON_CAN_ISOTP_H

#include <stdint.h>

/*
 * Local TX and peer RX identifiers, viewed from the caller.
 * Only normal addressing with 11-bit CAN identifiers is supported.
 * A zero receive mask defaults to an exact identifier match.
 */
typedef struct {
	uint32_t	tx_id;
	uint32_t	rx_id;
	uint32_t	rx_mask;
} can_isotp_addr_t;

/*
 * Both functions require task context and exclusive access to CAN.
 * They do not initialize or configure the controller.
 * timeout_ms must be positive. Waits have FreeRTOS tick resolution;
 * scheduling may delay return beyond the requested timeout.
 *
 * Sending and receiving support Single Frames and segmented messages.
 * Message length is limited to 4095 payload bytes.
 */

/*
 * Send one ISO-TP message containing 1 to 4095 payload bytes.
 * Uses SF, or FF/CF with peer Flow Control.
 * Segmented transfers require physical addressing.
 *
 * timeout_ms specifies each CAN completion wait and each FC wait,
 * not the duration of the whole message. WAIT restarts the FC wait.
 * At most CAN_ISOTP_WFT_MAX consecutive WAIT frames are accepted.
 * Frames from other CAN identifiers are consumed and discarded.
 *
 * Returns:
 *   0          All message frames were transmitted successfully.
 *   EINVAL     Invalid address, data pointer, length, or timeout.
 *   EMSGSIZE   Payload exceeds 4095 bytes, or peer reports overflow.
 *   EPROTO     Invalid or unexpected protocol frame from the peer.
 *   ECANCELED  The consecutive WAIT limit was exceeded.
 *   ENODEV     The CAN node or receive queue is unavailable.
 *   EBUSY      The backend cannot accept a new transmission.
 *   ENOTSUP    Transmission is unsupported in the current CAN mode.
 *   ETIMEDOUT  A CAN completion wait or FC wait expired.
 *   EIO        CAN transmission failed.
 *
 * A CAN completion timeout does not cancel the pending frame.
 * An incomplete ISO-TP message is not resumed by subsequent calls.
 */
extern int can_isotp_send(const can_isotp_addr_t *,
    const uint8_t *, int, int);

/*
 * Receive one ISO-TP message containing 1 to 4095 payload bytes.
 * Uses SF, or FF/CF with outgoing CTS and Overflow Flow Control.
 * Segmented transfers require physical addressing.
 *
 * capacity specifies the output buffer size.
 * *ln receives the payload length on success and is zero on failure.
 * The buffer may contain partial data on failure; use it only on success.
 *
 * timeout_ms specifies the initial receive wait, each subsequent CF wait,
 * and each FC transmission wait, not the duration of the whole message.
 * Unrelated frames do not restart the receive timeout.
 * The receive mask applies to initial SF and FF reception.
 * A zero mask selects an exact identifier match.
 * After receiving an FF, only frames from the same CAN identifier
 * are accepted until this function returns.
 * Unrelated frames are consumed and discarded.
 *
 * A new SF or FF replaces any unfinished message.
 * Received FC and CF frames without an active message are ignored.
 *
 * Returns:
 *   0          A complete message was received.
 *   EINVAL     Invalid address, pointer, capacity, or timeout.
 *   EMSGSIZE   The message exceeds capacity or the 4095-byte limit.
 *   EPROTO     Invalid protocol data, frame length, or CF sequence number.
 *   ENODEV     The CAN node or receive queue is unavailable.
 *   EBUSY      The backend cannot accept an outgoing FC.
 *   ENOTSUP    FC transmission is unsupported in the current CAN mode.
 *   ETIMEDOUT  A receive wait or FC completion wait expired.
 *   EIO        FC transmission failed.
 *
 * If sending Overflow fails, its backend error is returned.
 * A CAN completion timeout does not cancel the pending FC frame.
 * An incomplete message is not resumed by subsequent calls.
 */
extern int can_isotp_recv(const can_isotp_addr_t *,
    uint8_t *, int, int *, int);

#endif /* CARMON_CAN_ISOTP_H */
