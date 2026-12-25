/*********************************************************************
 *
 * Initialization of I2C bus.
 *
 *********************************************************************/

#include <stdbool.h>

#include "driver/i2c_master.h"
#include "carmon_platform.h"
#include "i2c_hal.h"

/* local variables */
static i2c_master_bus_handle_t i2c_bus;

/*
 * Initialize the I2C master bus shared by all I2C devices.
 * Individual device drivers obtain the bus handle using
 * i2c_master_get_bus_handle().
 */
int
i2c_init(void)
{
	i2c_master_bus_config_t config = {
		.i2c_port = I2C_NUM_0,
		.sda_io_num = CARMON_GPIO_I2C_SDA,
		.scl_io_num = CARMON_GPIO_I2C_SCL,
		.clk_source = I2C_CLK_SRC_DEFAULT,
		.glitch_ignore_cnt = 7,

		/* The board provides external pull-up resistors. */
		.flags.enable_internal_pullup = false,
	};

	return (i2c_new_master_bus(&config, &i2c_bus));
}
