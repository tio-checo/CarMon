/*********************************************************************
 *
 * Fixed PID responses for the CarMon autoscan lists.
 * Pure payload construction: CAN and ISO-TP remain in ecu_sim.c.
 *
 *********************************************************************/

#include <string.h>

#include "obd.h"
#include "ecu_sim_pid.h"

typedef struct {
	uint8_t pid;
	uint8_t length;
	uint8_t data[ECU_SIM_RESPONSE_MAX - 2];
} ecu_sim_pid_t;

/*
 * Cover CM_AUTOSCAN_PIDG and the extended 9/6/6 EEPROM configuration.
 * Data excludes the positive response service and PID. Multibyte values
 * are most-significant byte first, as in real OBD responses.
 * Toyota AD/DD lengths follow the existing RAV4 log; undocumented fields
 * are zero placeholders. The fields consumed by CarMon are set below.
 */
static const ecu_sim_pid_t ecu_sim_pids[] = {
	/* Calculated load: approximately 25%. */
	{ OBD_PID_LOAD, 1, { 0x40 } },
	/* Coolant: 90 degrees Celsius. */
	{ OBD_PID_WATER, 1, { 0x82 } },
	/* Intake manifold absolute pressure: 101 kPa. */
	{ 0x0b, 1, { 0x65 } },
	/* RPM = (256 * A + B) / 4. */
	{ OBD_PID_RPM, 2, {
	    (ECU_SIM_RPM * 4) >> 8, (ECU_SIM_RPM * 4) & 0xff } },
	/* Vehicle moving at 50 km/h. */
	{ OBD_PID_SPEED, 1, { 50 } },
	/* Intake air: 25 degrees Celsius. */
	{ 0x0f, 1, { 0x41 } },
	/* Mass air flow: 15 g/s. */
	{ OBD_PID_MAF, 2, { 0x05, 0xdc } },
	/* Absolute throttle position: 20%. */
	{ 0x11, 1, { 0x33 } },
	/* Fuel rail pressure: 30 MPa. */
	{ 0x23, 2, { 0x0b, 0xb8 } },
	/* O2 sensor: lambda 1.0 and voltage 0.45 V. */
	{ 0x24, 4, { 0x80, 0x00, 0x0e, 0x66 } },
	/* Commanded EGR: approximately 25%. */
	{ 0x2c, 1, { 0x40 } },
	/* EGR error: zero. */
	{ 0x2d, 1, { 0x80 } },
	/* Barometric pressure: 100 kPa. */
	{ 0x33, 1, { 0x64 } },
	/* O2 sensor: lambda 1.0 and current 0 mA. */
	{ 0x34, 4, { 0x80, 0x00, 0x80, 0x00 } },
	/* Control module voltage: 13.8 V. */
	{ OBD_PID_VBAT, 2, { 0x35, 0xe8 } },
	/* Accelerator pedal position D: approximately 10%. */
	{ 0x49, 1, { 0x1a } },
	/* Commanded throttle actuator: 20%. */
	{ 0x4c, 1, { 0x33 } },
	/*
	 * Four supported sensors, followed by four temperatures.
	 * Raw temperature = (degrees Celsius + 40) * 10.
	 * Simulate active DPF regeneration.
	 */
	{ OBD_PID_EGT1, 9, {
	    0x0f,
	    0x17, 0x0c,		/* EGT11: 550 degrees Celsius. */
	    0x19, 0x00,		/* EGT12: 600 degrees Celsius. */
	    0x0d, 0x48,		/* EGT13: 300 degrees Celsius. */
	    0x0f, 0x3c }	/* EGT14: 350 degrees Celsius. */
	},
	/* Toyota injector feedback: -2, 0, +2 and +4 at data offsets 17-20. */
	{ OBD_PID_INJFB, 29, {
	    [17] = 0x3e, [18] = 0x40, [19] = 0x42, [20] = 0x44 } },
	/* Toyota DPF: regeneration active, accumulation 40%. */
	{ OBD_PID_DPFAR, 22, { [9] = 0x02, [21] = 0x14 } },
	/* Toyota DPF differential pressure, raw big-endian sensor value. */
	{ OBD_PID_DPFDP, 2, { 0x05, 0x80 } },
};

int
ecu_sim_pid_response(const uint8_t *request, int request_ln,
    uint8_t *response, size_t capacity)
{
	const ecu_sim_pid_t *pid;
	size_t i, length;

	/* The request contains only the service and PID. */
	if (request == NULL || response == NULL || request_ln != 2)
		return (0);
	if (request[0] != OBD_GET_MODE_FROM_PID(request[1]))
		return (0);

	for (i = 0; i < sizeof (ecu_sim_pids) / sizeof (ecu_sim_pids[0]); i++) {
		pid = &ecu_sim_pids[i];
		if (pid->pid != request[1])
			continue;
		length = 2 + pid->length;
		if (capacity < length)
			return (0);

		response[0] = request[0] | 0x40;
		response[1] = request[1];
		memcpy(response + 2, pid->data, pid->length);
		return ((int)length);
	}

	/* Preserve the simulator's silence for unsupported services/PIDs. */
	return (0);
}
