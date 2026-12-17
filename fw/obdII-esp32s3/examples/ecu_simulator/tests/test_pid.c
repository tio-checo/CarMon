/* Host checks of autoscan payloads, modes and logger decoding offsets. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "obd.h"
#include "ecu_sim_pid.h"

int
main(void)
{
	/* Extended EEPROM list; includes all PIDs in CM_AUTOSCAN_PIDG. */
	const uint8_t pids[] = {
		0x0c, 0x10, 0x23, 0xef, 0x11, 0x24, 0x2d, 0x34, 0x4c,
		0x04, 0x0b, 0x0d, 0x2c, 0x49, 0x42,
		0x05, 0x0f, 0x33, 0x78, 0xad, 0xdd
	};
	/* Data lengths observed in the existing RAV4 CSV log. */
	const uint8_t lengths[] = {
		2, 2, 2, 2, 1, 4, 1, 4, 1,
		1, 1, 1, 1, 1, 2,
		1, 1, 1, 9, 29, 22
	};
	const int egt[] = { 550, 600, 300, 350 };
	uint8_t request[3], response[ECU_SIM_RESPONSE_MAX + 1];
	uint8_t unchanged[sizeof (response)];
	int length;

	memset(unchanged, 0xa5, sizeof (unchanged));
	for (size_t i = 0; i < sizeof (pids); i++) {
		request[0] = pids[i] < 0x80 ? 0x01 : 0x21;
		request[1] = pids[i];
		memcpy(response, unchanged, sizeof (response));
		length = ecu_sim_pid_response(request, 2, response,
		    ECU_SIM_RESPONSE_MAX);
		assert(length == lengths[i] + 2);
		assert(response[0] == (request[0] | 0x40));
		assert(response[1] == pids[i]);
		assert(response[length] == 0xa5);

		/* Verify the actual offsets used by the logger and alarms. */
		switch (pids[i]) {
		case OBD_PID_RPM:
			assert(OBD_GET_RPM_VALUE(response + 2) == 1500);
			break;
		case OBD_PID_SPEED:
			assert(OBD_GET_SPEED_VALUE(response + 2) == 50);
			break;
		case OBD_PID_WATER:
			assert(OBD_GET_WATER_VALUE(response + 2) == 90);
			break;
		case OBD_PID_MAF:
			assert(OBD_GET_MAF_VALUE(response + 2) == 15);
			break;
		case OBD_PID_VBAT:
			assert(OBD_GET_VBAT_VALUE(response + 2) == 138);
			break;
		case OBD_PID_EGT1:
			assert(response[2] == 0x0f);
			for (int n = 1; n <= 4; n++) {
				assert(OBD_GET_EGT_VALUE(response + 3, n) ==
				    egt[n - 1]);
			}
			break;
		case OBD_PID_INJFB:
			for (int n = 1; n <= 4; n++) {
				assert(OBD_GET_INJFB_VALUE(response + 2, n) ==
				    -4 + 2 * n);
			}
			break;
		case OBD_PID_DPFAR:
			assert(OBD_GET_DPFAR_VALUE(response + 2) == 40);
			assert(OBD_GET_DPF_REJUV_STS(response + 2));
			break;
		}

		/* Capacity checks must not leave a truncated positive reply. */
		memcpy(response, unchanged, sizeof (response));
		assert(ecu_sim_pid_response(request, 2, response,
		    length - 1) == 0);
		assert(memcmp(response, unchanged, sizeof (response)) == 0);
		request[0] = request[0] == 0x01 ? 0x21 : 0x01;
		assert(ecu_sim_pid_response(request, 2, response,
		    sizeof (response)) == 0);
		assert(memcmp(response, unchanged, sizeof (response)) == 0);
	}

	request[0] = 1;
	request[1] = 0x0c;
	assert(ecu_sim_pid_response(request, 1, response,
	    sizeof (response)) == 0);
	assert(ecu_sim_pid_response(request, 3, response,
	    sizeof (response)) == 0);
	assert(ecu_sim_pid_response(NULL, 2, response,
	    sizeof (response)) == 0);
	assert(ecu_sim_pid_response(request, 2, NULL, sizeof (response)) == 0);
	assert(ecu_sim_pid_response(request, 2, response, 0) == 0);
	request[0] = 2;
	assert(ecu_sim_pid_response(request, 2, response,
	    sizeof (response)) == 0);
	request[0] = 1;
	request[1] = 0x7f;
	assert(ecu_sim_pid_response(request, 2, response,
	    sizeof (response)) == 0);
	puts("ECU autoscan PID responses: PASS (21 PIDs)");
	return (0);
}
