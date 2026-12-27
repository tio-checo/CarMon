#ifndef TEST_IDF_H
#define TEST_IDF_H

/* Host doubles for ESP-IDF entry points. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef int esp_err_t;

#define ESP_OK 0
#define ESP_ERROR_CHECK(expr) assert((expr) == ESP_OK)

int gpio_set_level(int pin, int level);
int64_t esp_timer_get_time(void);

#endif
