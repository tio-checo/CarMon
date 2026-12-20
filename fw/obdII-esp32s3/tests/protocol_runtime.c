#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include "network_test.h"
#include "freertos/queue.h"
#include "master_comm.h"
#include "mon.h"
#include "pic_core.h"

static atomic_bool stop;
static pthread_t thread;

/* Use the storage supplied by master_comm and copy items in FIFO order. */
QueueHandle_t
xQueueCreateStatic(size_t capacity, size_t size, uint8_t *storage,
    StaticQueue_t *queue)
{
	assert(capacity && size && storage && queue);
	*queue = (StaticQueue_t) {
		.storage = storage, .capacity = capacity, .item_size = size
	};
	return (queue);
}

int
xQueueSend(QueueHandle_t queue, const void *item, TickType_t timeout)
{
	size_t tail;

	assert(timeout == 0);
	if (queue->count == queue->capacity)
		return (pdFALSE);
	tail = (queue->head + queue->count) % queue->capacity;
	memcpy(queue->storage + tail * queue->item_size, item,
	    queue->item_size);
	queue->count++;
	return (pdPASS);
}

int
xQueueReceive(QueueHandle_t queue, void *item, TickType_t timeout)
{
	assert(timeout == 0);
	if (queue->count == 0)
		return (pdFALSE);
	memcpy(item, queue->storage + queue->head * queue->item_size,
	    queue->item_size);
	queue->head = (queue->head + 1) % queue->capacity;
	queue->count--;
	return (pdPASS);
}

/* Run both protocol services in the same order as port_task(). */
static void *
protocol_test_task(void *arg)
{
	while (!atomic_load(&stop)) {
		(void)mcom_svc();
		(void)pcore_svc();
		vTaskDelay(1);
	}
	return (NULL);
}

void
protocol_test_start(void)
{
	assert(mcom_init() == 0 && pcore_init() == 0);
	assert(pthread_create(&thread, NULL, protocol_test_task, NULL) == 0);
}
void protocol_test_stop(void)
{
    atomic_store(&stop, true);
    pthread_join(thread, NULL);
}
bool carmon_platform_ready(void) { return false; }
void carmon_request_restart(void) { assert(0); }
int mon_diag_enter(unsigned char c) { assert(0); return 0; }
BOOL mon_is_diag_mode(void) { return FALSE; }
int mon_diag_leave(void) { assert(0); return 0; }
int mon_svc(void) { assert(0); return 0; }
int can_process_query(char *p, int n) { assert(0); return 0; }
int cm_process_query(char *p, int n) { assert(0); return 0; }
int obd_process_query(char *p, int n) { assert(0); return 0; }
BOOL ee24_initialized(void) { return FALSE; }
int ee24_getpar(int a, int *b, unsigned char **c) { assert(0); return 0; }
int ee24_setpar(int a, int b, char *c) { assert(0); return 0; }
int pcf8563_gettime(struct tm *t) { return ENODEV; }
int pcf8563_settime(struct tm *t) { assert(0); return 0; }
int i2c_request_bus(void) { assert(0); return 0; }
int i2c_release_bus(void) { assert(0); return 0; }
int i2c_random_read(unsigned char a, unsigned char b, unsigned char *c, int d) { assert(0); return 0; }
int i2c_write(unsigned char a, unsigned char *b, int c) { assert(0); return 0; }
