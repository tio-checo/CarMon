/*********************************************************************
 *
 * Passive, single-bus GVRET protocol used by the SavvyCAN adapter.
 * The codec has no socket, RTOS or CAN hardware dependencies.
 *
 *********************************************************************/

#ifndef __GVRET_H
#define	__GVRET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "can_hal.h"

#define	GVRET_FRAME_MAX	20
#define	GVRET_REPLY_MAX	17

typedef struct {
	uint32_t bitrate;
	uint32_t ignored_tx;
	uint32_t ignored_config;
	uint16_t remaining;
	uint16_t step;
	uint8_t command;
	uint8_t state;
	bool binary;
} gvret_t;

/* Initialize one TCP session. CAN bitrate remains fixed during the session. */
extern void gvret_init(gvret_t *, uint32_t);

/*
 * Consume one byte, preserving partial commands between TCP reads.
 * Return reply length, at most GVRET_REPLY_MAX bytes. Caller supplies that
 * much output storage and must send the complete reply before another packet.
 * now_us is the same wrapping microsecond clock used for received frames.
 * Transmit/configuration commands are consumed but never applied to hardware.
 */
extern size_t gvret_process(gvret_t *, uint8_t, uint32_t, uint8_t *);

/* True while a command or its payload is incomplete. */
extern bool gvret_pending(const gvret_t *);

/*
 * Encode one data frame on bus zero into GVRET_FRAME_MAX bytes of storage.
 * Return zero for an invalid frame or RTR (not represented by classic GVRET).
 * timestamp_us is captured in the receive ISR, not when the socket is written.
 */
extern size_t gvret_encode_frame(const can_frame_t *, uint32_t, uint8_t *);

#endif /* __GVRET_H */
