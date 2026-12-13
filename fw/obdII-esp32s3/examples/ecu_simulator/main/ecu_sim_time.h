#ifndef ECU_SIM_TIME_H
#define	ECU_SIM_TIME_H

#include <stdbool.h>
#include "esp_err.h"

/*
 * Start Wi-Fi and one-time NTP synchronization in a separate task.
 * Call once from app_main(). CAN operation does not wait for the network.
 * Returns ESP_OK, or ESP_ERR_NO_MEM if task creation fails.
 * Later Wi-Fi/NTP errors are reported by the task.
 */
extern esp_err_t ecu_sim_time_init(void);

/*
 * True after the first successful NTP synchronization.
 * Remains true after Wi-Fi disconnects; the system clock keeps running.
 */
extern bool ecu_sim_time_ready(void);

#endif /* ECU_SIM_TIME_H */
