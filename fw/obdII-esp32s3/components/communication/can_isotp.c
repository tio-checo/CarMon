/*********************************************************************
 *
 * Synchronous ISO-TP transport shared by the tester and ECU simulator.
 *
 * Sending and receiving support Single Frames and segmented messages.
 * Message length is limited to 4095 payload bytes.
 *
 *********************************************************************/

#include <errno.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "can_isotp.h"
#include "can_twai.h"

#define	CAN_ISOTP_PCI_MASK	0xf0
#define	CAN_ISOTP_PCI_SF		0x00
#define	CAN_ISOTP_PCI_FF		0x10
#define	CAN_ISOTP_PCI_CF		0x20
#define	CAN_ISOTP_PCI_FC		0x30

#define	CAN_ISOTP_SF_MAX_DATA	7

#define	CAN_ISOTP_FC_CTS	0x00
#define	CAN_ISOTP_FC_WAIT	0x01
#define	CAN_ISOTP_FC_OVFLW	0x02

#define	CAN_ISOTP_MAX_DATA	4095
#define	CAN_ISOTP_FF_DATA	6
#define	CAN_ISOTP_CF_DATA	7
#define	CAN_ISOTP_WFT_MAX	3

#define	CAN_ISOTP_RX_BS		128
#define	CAN_ISOTP_RX_STMIN	0

/* Validate identifiers before accessing the CAN backend. */
static int
can_isotp_addr_valid(const can_isotp_addr_t *addr)
{
	return (addr != NULL && addr->tx_id <= 0x7ff &&
	    addr->rx_id <= 0x7ff && addr->rx_mask <= 0x7ff);
}

/*
 * Wait for permission to send the next block of Consecutive Frames.
 * WAIT restarts the FC timeout; unrelated traffic does not.
 * Limit consecutive WAIT frames to bound an unresponsive peer.
 */
static int
can_isotp_wait_fc(const can_isotp_addr_t *addr, int *bs,
    uint32_t *stmin_us, int timeout_ms)
{
	can_frame_t frame;
	int64_t deadline, remaining;
	int err, wait_ms, waits = 0;
	uint8_t stmin;

	deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

	for (;;) {
		remaining = deadline - esp_timer_get_time();
		if (remaining <= 0) {
			return (ETIMEDOUT);
		}
		wait_ms = (int)((remaining + 999) / 1000);

		err = can_twai_receive(&frame, wait_ms);
		if (err != 0) {
			return (err);
		}

		if (frame.msgEID.IDE || frame.msgEID.RTR ||
		    frame.msgSID.SID != addr->rx_id) {
			continue;
		}

		if (frame.msgEID.DLC < 3 ||
		    frame.msgEID.DLC > sizeof (frame.data) ||
		    (frame.data[0] & CAN_ISOTP_PCI_MASK) != CAN_ISOTP_PCI_FC) {
			return (EPROTO);
		}

		switch (frame.data[0] & 0x0f) {
		case CAN_ISOTP_FC_CTS:
			*bs = frame.data[1];
			stmin = frame.data[2];

			if (stmin <= 0x7f) {
				*stmin_us = (uint32_t)stmin * 1000;
			} else if (stmin >= 0xf1 && stmin <= 0xf9) {
				*stmin_us = (uint32_t)(stmin - 0xf0) * 100;
			} else {
				/* Use 127 ms for reserved STmin values. */
				*stmin_us = 127000;
			}
			return (0);

		case CAN_ISOTP_FC_WAIT:
			if (++waits > CAN_ISOTP_WFT_MAX) {
				return (ECANCELED);
			}

			/* BS and STmin are ignored in WAIT frames. */
			deadline = esp_timer_get_time() +
			    (int64_t)timeout_ms * 1000;
			break;

		case CAN_ISOTP_FC_OVFLW:
			return (EMSGSIZE);

		default:
			return (EPROTO);
		}
	}
}

/*
 * Enforce a minimum gap from completion of the preceding CF.
 * Yield during longer waits; busy-wait only for the sub-ms remainder.
 */
static void
can_isotp_wait_stmin(int64_t last_cf, uint32_t stmin_us)
{
	int64_t remaining;

	/* Short path for zero STmin */
	if (stmin_us == 0) {
		return;
	}

	for (;;) {
		remaining = last_cf + stmin_us - esp_timer_get_time();
		if (remaining <= 0) {
			return;
		}

		if (remaining >= 1000) {
			vTaskDelay(1);
		} else {
			esp_rom_delay_us((uint32_t)remaining);
		}
	}
}

/* Send CTS or Overflow using the local physical CAN identifier. */
static int
can_isotp_send_fc(const can_isotp_addr_t *addr, int status, int timeout_ms)
{
	can_frame_t frame = { 0 };

	frame.msgSID.SID = addr->tx_id;
	frame.msgEID.DLC = sizeof (frame.data);
	frame.data[0] = CAN_ISOTP_PCI_FC | status;

	if (status == CAN_ISOTP_FC_CTS) {
		frame.data[1] = CAN_ISOTP_RX_BS;
		frame.data[2] = CAN_ISOTP_RX_STMIN;
	}

	return (can_twai_send(&frame, timeout_ms));
}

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
int
can_isotp_send(const can_isotp_addr_t *addr,
    const uint8_t *data, int ln, int timeout_ms)
{
	can_frame_t frame = { 0 };
	int64_t last_cf = 0;
	uint32_t stmin_us;
	int err, offset, count, sn = 1;
	int bs, sent;

	if (!can_isotp_addr_valid(addr) || data == NULL ||
	    ln <= 0 || timeout_ms <= 0) {
		return (EINVAL);
	}
	if (ln > CAN_ISOTP_MAX_DATA) {
		return (EMSGSIZE);
	}

	frame.msgSID.SID = addr->tx_id;
	frame.msgEID.DLC = sizeof (frame.data);

	/* Packet is small enough, send it as ISO-TP Single Frame */
	if (ln <= CAN_ISOTP_SF_MAX_DATA) {
		frame.data[0] = CAN_ISOTP_PCI_SF | ln;
		(void)memcpy(&frame.data[1], data, ln);

		return (can_twai_send(&frame, timeout_ms));
	}

	/* First Frame: 12-bit payload length followed by six data bytes. */
	frame.data[0] = CAN_ISOTP_PCI_FF | ((ln >> 8) & 0x0f);
	frame.data[1] = ln & 0xff;
	(void)memcpy(&frame.data[2], data, CAN_ISOTP_FF_DATA);

	err = can_twai_send(&frame, timeout_ms);
	if (err != 0) {
		return (err);
	}
	offset = CAN_ISOTP_FF_DATA;

	while (offset < ln) {
		/* Always wait for the initial FC, even when its BS is zero. */
		err = can_isotp_wait_fc(addr, &bs, &stmin_us, timeout_ms);
		if (err != 0) {
			return (err);
		}

		sent = 0;
		do {
			/* Time spent waiting for FC also counts toward STmin. */
			if (offset > CAN_ISOTP_FF_DATA) {
				can_isotp_wait_stmin(last_cf, stmin_us);
			}

			count = ln - offset;
			if (count > CAN_ISOTP_CF_DATA) {
				count = CAN_ISOTP_CF_DATA;
			}

			/* Clear padding left over from the preceding frame. */
			(void)memset(frame.data, 0, sizeof (frame.data));
			frame.data[0] = CAN_ISOTP_PCI_CF | sn;
			(void)memcpy(&frame.data[1], &data[offset], count);

			err = can_twai_send(&frame, timeout_ms);
			if (err != 0) {
				/* Do not advance or retry a timed-out transmission. */
				return (err);
			}

			last_cf = esp_timer_get_time();
			offset += count;
			sn = (sn + 1) & 0x0f;
			sent++;
		} while (offset < ln && (bs == 0 || sent < bs));
	}

	return (0);
}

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
int
can_isotp_recv(const can_isotp_addr_t *addr,
    uint8_t *data, int capacity, int *ln, int timeout_ms)
{
	can_frame_t frame;
	int64_t deadline, remaining;
	uint32_t ff_ln, rx_id, rx_mask;
	int err, wait_ms, count, total = 0, offset = 0;
	int sn = 1, received = 0;

	if (ln == NULL) {
		return (EINVAL);
	}
	*ln = 0;

	if (!can_isotp_addr_valid(addr) || data == NULL ||
	    capacity <= 0 || timeout_ms <= 0) {
		return (EINVAL);
	}

	/* Default to an exact CAN identifier match. */
	rx_mask = addr->rx_mask != 0 ? addr->rx_mask : 0x7ff;
	rx_id = addr->rx_id & rx_mask;

	deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

	for (;;) {
		remaining = deadline - esp_timer_get_time();
		if (remaining <= 0) {
			return (ETIMEDOUT);
		}
		wait_ms = (int)((remaining + 999) / 1000);

		err = can_twai_receive(&frame, wait_ms);
		if (err != 0) {
			return (err);
		}

		if (frame.msgEID.IDE || frame.msgEID.RTR ||
		    (frame.msgSID.SID & rx_mask) != rx_id) {
			continue;
		}

		if (frame.msgEID.DLC == 0 ||
		    frame.msgEID.DLC > sizeof (frame.data)) {
			return (EPROTO);
		}

		switch (frame.data[0] & CAN_ISOTP_PCI_MASK) {
		case CAN_ISOTP_PCI_SF:
			count = frame.data[0] & 0x0f;
			if (count == 0 || count > CAN_ISOTP_SF_MAX_DATA ||
			    count + 1 > (int)frame.msgEID.DLC) {
				return (EPROTO);
			}
			if (count > capacity) {
				return (EMSGSIZE);
			}

			/* A new SF replaces any unfinished segmented message. */
			(void)memcpy(data, &frame.data[1], count);
			*ln = count;
			return (0);

		case CAN_ISOTP_PCI_FF:
			/* Classical CAN First Frames must contain eight bytes. */
			if (frame.msgEID.DLC != sizeof (frame.data)) {
				return (EPROTO);
			}

			ff_ln = ((uint32_t)(frame.data[0] & 0x0f) << 8) |
			    frame.data[1];
			if (ff_ln == 0) {
				/* Decode the extended length only to reject it. */
				ff_ln = ((uint32_t)frame.data[2] << 24) |
				    ((uint32_t)frame.data[3] << 16) |
				    ((uint32_t)frame.data[4] << 8) |
				    frame.data[5];
				if (ff_ln <= CAN_ISOTP_MAX_DATA) {
					return (EPROTO);
				}
			} else if (ff_ln <= CAN_ISOTP_SF_MAX_DATA) {
				return (EPROTO);
			}

			if (ff_ln > CAN_ISOTP_MAX_DATA ||
			    ff_ln > (uint32_t)capacity) {
				err = can_isotp_send_fc(addr,
				    CAN_ISOTP_FC_OVFLW, timeout_ms);
				return (err != 0 ? err : EMSGSIZE);
			}

			/*
			 * Accept subsequent frames only from the ECU
			 * which sent the First Frame.
			 */
			rx_id = frame.msgSID.SID;
			rx_mask = 0x7ff;

			/* A new FF starts or replaces a segmented message. */
			total = (int)ff_ln;
			offset = CAN_ISOTP_FF_DATA;
			sn = 1;
			received = 0;

			(void)memcpy(data, &frame.data[2], offset);

			err = can_isotp_send_fc(addr, CAN_ISOTP_FC_CTS,
			    timeout_ms);
			if (err != 0) {
				return (err);
			}
			break;

		case CAN_ISOTP_PCI_CF:
			if (offset == 0) {
				/* Ignore CF frames before the first FF. */
				continue;
			}
			if ((frame.data[0] & 0x0f) != sn) {
				return (EPROTO);
			}

			count = total - offset;
			if (count > CAN_ISOTP_CF_DATA) {
				count = CAN_ISOTP_CF_DATA;
			}
			if (count + 1 > (int)frame.msgEID.DLC) {
				return (EPROTO);
			}

			/* Ignore padding after the final payload byte. */
			(void)memcpy(&data[offset], &frame.data[1], count);
			offset += count;
			sn = (sn + 1) & 0x0f;

			if (offset == total) {
				*ln = total;
				return (0);
			}

			/* Do not send another FC after the final CF. */
			if (CAN_ISOTP_RX_BS != 0 &&
			    ++received == CAN_ISOTP_RX_BS) {
				err = can_isotp_send_fc(addr, CAN_ISOTP_FC_CTS,
				    timeout_ms);
				if (err != 0) {
					return (err);
				}
				received = 0;
			}
			break;

		case CAN_ISOTP_PCI_FC:
			/* FC belongs to a sender, not to this receive operation. */
			continue;

		default:
			return (EPROTO);
		}

		/* Only a valid FF or CF starts a fresh receive interval. */
		deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
	}
}
