#ifndef GPS_SIM_H
#define	GPS_SIM_H

#include "esp_err.h"

/*
 * Start the GPS transmitter task. Call once from app_main().
 * NMEA transmission starts after ecu_sim_time_ready() becomes true.
 * Returns ESP_OK, or ESP_ERR_NO_MEM if task creation fails.
 * UART initialization and transmission errors are logged by the task.
 */
extern esp_err_t gps_sim_init(void);

#endif /* GPS_SIM_H */
