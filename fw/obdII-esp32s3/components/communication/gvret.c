/*********************************************************************
 *
 * GVRET binary framing for a passive Classical CAN adapter.
 * Wire format follows M2RET/CommProtocol.txt and SavvyCAN gvretserial.cpp.
 * All multibyte integers are little endian. No CAN transmit API is used.
 *
 *********************************************************************/

#include <string.h>

#include "gvret.h"

#define	GVRET_IDLE	0
#define	GVRET_COMMAND	1
#define	GVRET_PAYLOAD	2

static void
gvret_put32(uint8_t *data, uint32_t value)
{
	data[0] = value;
	data[1] = value >> 8;
	data[2] = value >> 16;
	data[3] = value >> 24;
}

void
gvret_init(gvret_t *gvret, uint32_t bitrate)
{
	memset(gvret, 0, sizeof (*gvret));
	gvret->bitrate = bitrate;
}

bool
gvret_pending(const gvret_t *gvret)
{
	return (gvret->state != GVRET_IDLE);
}

size_t
gvret_process(gvret_t *gvret, uint8_t byte, uint32_t now_us,
    uint8_t *reply)
{
	if (gvret->state == GVRET_IDLE) {
		if (byte == 0xf1)
			gvret->state = GVRET_COMMAND;
		else if (byte == 0xe7)
			gvret->binary = true;
		return (0);
	}

	/* Payload may contain 0xf1: do not interpret it as a new command. */
	if (gvret->state == GVRET_PAYLOAD) {
		gvret->remaining--;
		gvret->step++;
		if ((gvret->command == 0 || gvret->command == 11 ||
		    gvret->command == 20) && gvret->step == 6) {
			/* ID[4], bus, length, data[length], trailing byte. */
			gvret->remaining = (gvret->command == 20 ?
			    byte & 0x7f : byte) + 1;
		}
		if (gvret->remaining == 0) {
			gvret->state = GVRET_IDLE;
			if (gvret->command == 0 || gvret->command == 11 ||
			    gvret->command == 20)
				gvret->ignored_tx++;
			else
				gvret->ignored_config++;
		}
		return (0);
	}

	gvret->state = GVRET_IDLE;
	gvret->command = byte;
	gvret->step = 0;
	memset(reply, 0, GVRET_REPLY_MAX);
	reply[0] = 0xf1;
	reply[1] = byte;

	switch (byte) {
	case 0:		/* Transmit: consume and discard the entire frame. */
	case 11:	/* Echo is also deliberately unsupported. */
	case 20:	/* CAN FD transmit, ignored in the same way. */
		gvret->remaining = 6;
		break;
	case 1:
		gvret_put32(reply + 2, now_us);
		return (6);
	case 4:		/* Set outputs, single-wire mode, system type. */
	case 8:
	case 10:
		gvret->remaining = 1;
		break;
	case 5:		/* Fixed bitrate and listen-only mode. */
		gvret->remaining = 8;
		break;
	case 6:
		reply[2] = 0x11;	/* Bus zero: enabled, listen-only. */
		gvret_put32(reply + 3, gvret->bitrate);
		return (12);	/* Bus one is absent/disabled. */
	case 7:
		/* Build 1; no logging or single-wire CAN. */
		reply[2] = 1;
		return (8);
	case 9:
		reply[2] = 0xde;
		reply[3] = 0xad;
		return (4);
	case 12:
		reply[2] = 1;	/* Exactly one CAN bus. */
		return (3);
	case 13:
		return (17);	/* SWCAN and both LIN buses are absent. */
	case 14:
		gvret->remaining = 12;
		break;
	case 21:
		gvret->remaining = 6;
		break;
	case 22:
		/* One bus; FD capability and data rate are zero. */
		reply[2] = 1;
		return (8);
	default:
		/* Unknown opcode: wait for the next prefix, without a reply. */
		return (0);
	}

	gvret->state = GVRET_PAYLOAD;
	return (0);
}

size_t
gvret_encode_frame(const can_frame_t *frame, uint32_t timestamp_us,
    uint8_t *data)
{
	uint32_t id;
	size_t length;

	if (frame == NULL || frame->msgEID.RTR || frame->msgEID.DLC > 8 ||
	    frame->msgSID.SID > 0x7ff || frame->msgEID.EID > 0x3ffff)
		return (0);

	id = CAN_GET_ID(frame);
	if (frame->msgEID.IDE)
		id |= UINT32_C(0x80000000);
	length = frame->msgEID.DLC;
	data[0] = 0xf1;
	data[1] = 0;
	gvret_put32(data + 2, timestamp_us);
	gvret_put32(data + 6, id);
	data[10] = length;	/* Bus zero occupies the upper nibble. */
	memcpy(data + 11, frame->data, length);
	data[11 + length] = 0;
	return (12 + length);
}
