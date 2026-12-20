#ifndef NETWORK_TEST_QUEUE_H
#define NETWORK_TEST_QUEUE_H

#include <stddef.h>
#include "network_test.h"

/* Nonblocking queue used by the single host protocol thread. */
typedef struct {
	uint8_t *storage;
	size_t capacity, item_size, head, count;
} StaticQueue_t;
typedef StaticQueue_t *QueueHandle_t;

QueueHandle_t xQueueCreateStatic(size_t, size_t, uint8_t *, StaticQueue_t *);
int xQueueSend(QueueHandle_t, const void *, TickType_t);
int xQueueReceive(QueueHandle_t, void *, TickType_t);

#endif
