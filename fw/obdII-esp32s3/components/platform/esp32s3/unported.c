/* Explicit build-stage adapters. No function here emulates successful I/O.
 * Replace these by real drivers one peripheral at a time. */
#include <errno.h>
#include "carmon_platform.h"
#include "carmon_media.h"
#include "can_hal.h"
#include "i2c_hal.h"
#include "mon.h"

int i2c_request_bus(void) { return ENOTSUP; }
int i2c_release_bus(void) { return ENOTSUP; }
int i2c_write(unsigned char a, unsigned char *p, int n) { return ENOTSUP; }
int i2c_current_read(unsigned char a, unsigned char *p, int n) { return ENOTSUP; }
int i2c_random_read(unsigned char a, unsigned char r, unsigned char *p, int n) { return ENOTSUP; }
