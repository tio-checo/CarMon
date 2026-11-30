#ifndef ECU_SIM_PID_H
#define	ECU_SIM_PID_H

#include <stddef.h>
#include <stdint.h>

/* Change this value to simulate a different engine speed. */
#define	ECU_SIM_RPM		1500

/* Largest simulated response: service, PID and 29 Toyota AD data bytes. */
#define	ECU_SIM_RESPONSE_MAX	31

/*
 * Build one positive OBD response, without ISO-TP PCI or CAN padding.
 * Return the response length, or zero for unsupported/malformed requests,
 * invalid pointers or insufficient capacity. Output is unchanged on failure.
 * Supports service 01 and Toyota service 21, as selected by the logger.
 */
extern int ecu_sim_pid_response(const uint8_t *, int, uint8_t *, size_t);

#endif /* ECU_SIM_PID_H */
