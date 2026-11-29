/* Host checks of the real codec, including the SavvyCAN startup sequence. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gvret.h"

static size_t
gvret_test_command(gvret_t *state, uint8_t command, uint8_t *reply)
{
	assert(gvret_process(state, 0xf1, 0, reply) == 0);
	return (gvret_process(state, command, 0x12345678, reply));
}

int
main(void)
{
	const uint8_t startup[] = {
		0xe7, 0xe7, 0xf1, 12, 0xf1, 6, 0xf1, 7,
		0xf1, 22, 0xf1, 1, 0xf1, 9, 0xf1, 13
	};
	const size_t lengths[] = { 3, 12, 8, 8, 6, 4, 17 };
	const uint8_t commands[] = { 12, 6, 7, 22, 1, 9, 13 };
	const uint8_t tx[] = {
		0xf1, 0, 0xdf, 7, 0, 0, 0, 8,
		0xf1, 9, 0xe7, 0xf1, 5, 0, 0, 0, 0
	};
	uint8_t reply[GVRET_REPLY_MAX], encoded[GVRET_FRAME_MAX];
	gvret_t state;
	can_frame_t frame = { 0 };
	size_t response = 0;

	gvret_init(&state, 500000);
	/* Feeding single bytes also tests splits at every TCP boundary. */
	for (size_t i = 0; i < sizeof (startup); i++) {
		size_t length = gvret_process(&state, startup[i],
		    0x12345678, reply);

		if (length == 0)
			continue;
		assert(response < sizeof (lengths) / sizeof (lengths[0]));
		assert(length == lengths[response]);
		assert(reply[0] == 0xf1 && reply[1] == commands[response]);
		response++;
	}
	assert(response == 7 && state.binary && !gvret_pending(&state));
	assert(gvret_test_command(&state, 1, reply) == 6);
	assert(memcmp(reply + 2, "\x78\x56\x34\x12", 4) == 0);
	assert(gvret_test_command(&state, 6, reply) == 12);
	assert(memcmp(reply + 2, "\x11\x20\xa1\x07\x00", 5) == 0);
	assert(memcmp(reply + 7, "\0\0\0\0\0", 5) == 0);
	assert(gvret_test_command(&state, 22, reply) == 8);
	assert(memcmp(reply + 2, "\1\0\0\0\0\0", 6) == 0);
	assert(gvret_test_command(&state, 9, reply) == 4);
	assert(reply[2] == 0xde && reply[3] == 0xad);

	/* Command-like bytes inside a discarded TX frame remain payload. */
	for (size_t i = 0; i < sizeof (tx); i++)
		assert(gvret_process(&state, tx[i], 0, reply) == 0);
	assert(state.ignored_tx == 1 && !gvret_pending(&state));
	assert(gvret_test_command(&state, 9, reply) == 4);

	/* A normal-mode request cannot change the reported hardware. */
	assert(gvret_test_command(&state, 5, reply) == 0);
	assert(gvret_pending(&state));
	for (unsigned int i = 0; i < 8; i++)
		assert(gvret_process(&state, 0xf1, 0, reply) == 0);
	assert(!gvret_pending(&state) && state.ignored_config == 1);
	assert(state.bitrate == 500000);
	assert(gvret_test_command(&state, 9, reply) == 4);

	/* Discard FD transmission, including payload and trailing byte. */
	assert(gvret_test_command(&state, 20, reply) == 0);
	for (unsigned int i = 0; i < 5; i++)
		assert(gvret_process(&state, 0, 0, reply) == 0);
	assert(gvret_process(&state, 0xc0, 0, reply) == 0);
	for (unsigned int i = 0; i < 65; i++)
		assert(gvret_process(&state, 0xf1, 0, reply) == 0);
	assert(!gvret_pending(&state) && state.ignored_tx == 2);

	frame.msgSID.SID = 0x7df;
	for (unsigned int length = 0; length <= 8; length++) {
		frame.msgEID.DLC = length;
		memset(frame.data, 0xf1, sizeof (frame.data));
		assert(gvret_encode_frame(&frame, 0xfedcba98, encoded) ==
		    12 + length);
		assert(memcmp(encoded, "\xf1\0\x98\xba\xdc\xfe"
		    "\xdf\7\0\0", 10) == 0);
		assert(encoded[10] == length && encoded[11 + length] == 0);
		for (unsigned int i = 0; i < length; i++)
			assert(encoded[11 + i] == 0xf1);
	}
	frame.msgEID.IDE = 1;
	frame.msgSID.SID = 0x7ff;
	frame.msgEID.EID = 0x3ffff;
	assert(gvret_encode_frame(&frame, UINT32_MAX, encoded) == 20);
	assert(memcmp(encoded + 2, "\xff\xff\xff\xff", 4) == 0);
	assert(memcmp(encoded + 6, "\xff\xff\xff\x9f", 4) == 0);
	assert(gvret_encode_frame(&frame, 0, encoded) == 20);
	assert(memcmp(encoded + 2, "\0\0\0\0", 4) == 0);
	frame.msgEID.RTR = 1;
	assert(gvret_encode_frame(&frame, 0, encoded) == 0);
	frame.msgEID.RTR = 0;
	frame.msgEID.DLC = 9;
	assert(gvret_encode_frame(&frame, 0, encoded) == 0);
	assert(gvret_encode_frame(NULL, 0, encoded) == 0);

	gvret_init(&state, 250000);
	assert(!state.binary && !gvret_pending(&state));
	assert(state.ignored_tx == 0 && state.ignored_config == 0);
	puts("GVRET codec: PASS");
	return (0);
}
