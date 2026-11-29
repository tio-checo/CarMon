/*********************************************************************
 *
 * Passive CAN to Wi-Fi/GVRET adapter for SavvyCAN.
 * CAN reception runs on CPU1; only the TCP task accesses the socket.
 * No RTL, OBD requests, EEPROM, RTC or SD card are needed.
 *
 *********************************************************************/

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

#include "carmon_platform.h"
#include "can_twai.h"
#include "gvret.h"
#include "wifi.h"

#define	ADAPTER_TCP_PORT	23
#define	ADAPTER_QUEUE_SIZE	512
#define	ADAPTER_BUFFER_SIZE	4096
#define	ADAPTER_INPUT_SIZE	32
#define	ADAPTER_STATS_US	10000000LL
#define	ADAPTER_COMMAND_US	1000000LL

typedef struct {
	uint32_t session;
	uint8_t length;
	uint8_t data[GVRET_FRAME_MAX];
} adapter_packet_t;

static const char *adapter_tag = "savvycan";
static QueueHandle_t adapter_queue;
static StaticQueue_t adapter_queue_control;
static uint8_t adapter_queue_storage[
    ADAPTER_QUEUE_SIZE * sizeof (adapter_packet_t)];
static atomic_uint adapter_session;
static atomic_uint adapter_received;
static atomic_uint adapter_dropped;
static atomic_uint adapter_rtr;

/* Keep the heartbeat independent of CAN and socket wait times. */
static void
adapter_heartbeat(void *arg)
{
	static int level = 1;

	(void)arg;
	level = !level;
	(void)gpio_set_level(CARMON_GPIO_HEARTBEAT, level);
}

static bool
adapter_would_block(void)
{
	return (errno == EAGAIN || errno == EWOULDBLOCK);
}

/*
 * One client owns the stream. Partial writes remain in buffer until sent;
 * packets and control replies are never interleaved at the byte level.
 */
static void
tcp_client(int fd, uint32_t session, uint32_t generation)
{
	uint8_t buffer[ADAPTER_BUFFER_SIZE];
	uint8_t input[ADAPTER_INPUT_SIZE];
	uint8_t reply[GVRET_REPLY_MAX];
	adapter_packet_t packet;
	gvret_t gvret;
	size_t used = 0, sent = 0;
	int64_t last_byte = esp_timer_get_time();
	int64_t next_stats = last_byte + ADAPTER_STATS_US;

	gvret_init(&gvret, CONFIG_SAVVYCAN_CAN_BITRATE);

	for (;;) {
		fd_set read_set, write_set;
		struct timeval timeout = { .tv_usec = 10000 };
		int64_t now;
		int ready;

		if (!wifi_is_connected() || wifi_get_generation() != generation)
			break;
		if (sent == used)
			sent = used = 0;

		FD_ZERO(&read_set);
		FD_ZERO(&write_set);
		/* Reserve reply space for every received byte. */
		if (sizeof (buffer) - used >= sizeof (input) * GVRET_REPLY_MAX)
			FD_SET(fd, &read_set);
		if (sent < used)
			FD_SET(fd, &write_set);

		ready = select(fd + 1, &read_set, &write_set, NULL, &timeout);
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		now = esp_timer_get_time();
		if (gvret_pending(&gvret) &&
		    now - last_byte > ADAPTER_COMMAND_US) {
			ESP_LOGW(adapter_tag,
			    "Incomplete GVRET command; closing TCP");
			break;
		}

		if (FD_ISSET(fd, &read_set)) {
			int count = recv(fd, input, sizeof (input), 0);

			if (count == 0)
				break;
			if (count < 0 && !adapter_would_block() &&
			    errno != EINTR)
				break;
			for (int i = 0; i < count; i++) {
				size_t length = gvret_process(&gvret, input[i],
				    (uint32_t)esp_timer_get_time(), reply);

				memcpy(buffer + used, reply, length);
				used += length;
			}
			if (count > 0)
				last_byte = now;
		}

		/*
		 * Batch frames to avoid a TCP packet for every CAN frame.
		 * Discard packets left by an earlier connection. The producer
		 * keeps draining CAN even while TCP is disconnected or blocked.
		 */
		while (sizeof (buffer) - used >= GVRET_FRAME_MAX &&
		    xQueueReceive(adapter_queue, &packet, 0) == pdPASS) {
			if (!gvret.binary || packet.session != session)
				continue;
			memcpy(buffer + used, packet.data, packet.length);
			used += packet.length;
		}

		/* Writes are nonblocking, including the first in a batch. */
		if (sent < used) {
			int count = send(fd, buffer + sent, used - sent, 0);

			if (count > 0)
				sent += count;
			else if (count == 0 ||
			    (!adapter_would_block() && errno != EINTR))
				break;
		}

		if (now >= next_stats) {
			ESP_LOGI(adapter_tag,
			    "RX=%u, TWAI drops=%lu, TCP queue drops=%u, "
			    "RTR skipped=%u, TX ignored=%lu, "
			    "config ignored=%lu",
			    atomic_load(&adapter_received),
			    (unsigned long)can_twai_rx_dropped(),
			    atomic_load(&adapter_dropped),
			    atomic_load(&adapter_rtr),
			    (unsigned long)gvret.ignored_tx,
			    (unsigned long)gvret.ignored_config);
			next_stats = now + ADAPTER_STATS_US;
		}
	}
}

/* Only this task opens, reads, writes and closes network descriptors. */
static void
tcp_task(void *arg)
{
	struct sockaddr_in address = {
		.sin_family = AF_INET,
		.sin_port = htons(ADAPTER_TCP_PORT),
		.sin_addr.s_addr = htonl(INADDR_ANY),
	};
	uint32_t session = 0;

	(void)arg;

	for (;;) {
		int listener, value = 1;

		while (!wifi_is_connected())
			vTaskDelay(pdMS_TO_TICKS(100));
		listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (listener < 0)
			goto retry;
		(void)setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
		    &value, sizeof (value));
		if (bind(listener, (struct sockaddr *)&address,
		    sizeof (address)) != 0 || listen(listener, 1) != 0 ||
		    fcntl(listener, F_SETFL, O_NONBLOCK) < 0) {
			close(listener);
			goto retry;
		}

		ESP_LOGI(adapter_tag, "GVRET TCP port %d, one client",
		    ADAPTER_TCP_PORT);
		while (wifi_is_connected()) {
			fd_set read_set;
			struct timeval timeout = { .tv_usec = 200000 };
			uint32_t generation = wifi_get_generation();
			int fd, ready;

			FD_ZERO(&read_set);
			FD_SET(listener, &read_set);
			ready = select(listener + 1, &read_set,
			    NULL, NULL, &timeout);
			if (ready == 0 || (ready < 0 && errno == EINTR))
				continue;
			if (ready < 0)
				break;
			fd = accept(listener, NULL, NULL);
			if (fd < 0) {
				if (adapter_would_block() || errno == EINTR)
					continue;
				break;
			}
			if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
				close(fd);
				continue;
			}
			(void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
			    &value, sizeof (value));
			(void)setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE,
			    &value, sizeof (value));
			value = 10;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,
			    &value, sizeof (value));
			value = 5;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL,
			    &value, sizeof (value));
			value = 3;
			(void)setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,
			    &value, sizeof (value));
			value = 1;

			/* No old client data is replayed after a reconnect. */
			(void)xQueueReset(adapter_queue);
			if (++session == 0)
				session++;
			atomic_store(&adapter_session, session);
			ESP_LOGI(adapter_tag, "TCP connected, session=%lu",
			    (unsigned long)session);
			tcp_client(fd, session, generation);
			atomic_store(&adapter_session, 0);
			shutdown(fd, SHUT_RDWR);
			close(fd);
			ESP_LOGI(adapter_tag, "TCP disconnected");
		}
		close(listener);
retry:
		vTaskDelay(pdMS_TO_TICKS(1000));
	}
}

/* Initialize and receive CAN from one task, just as in the ECU simulator. */
static void
adapter_task(void *arg)
{
	esp_timer_handle_t heartbeat_timer;
	const esp_timer_create_args_t heartbeat_config = {
		.callback = adapter_heartbeat,
		.name = "can_heartbeat",
	};
	uint32_t previous_session = 0, session_start = 0;
	bool discard_old = false;
	esp_err_t result;
	int err;

	(void)arg;
	ESP_ERROR_CHECK(carmon_board_init());

	/* Both TWAI and the TCAN330 transmitter remain in listen-only mode. */
	err = can_twai_configure(MODE_LISTEN_ALL_MESSAGES,
	    CONFIG_SAVVYCAN_CAN_BITRATE, 1, 0, 0);
	if (err != 0) {
		ESP_LOGE(adapter_tag, "CAN initialization failed: %d", err);
		vTaskDelete(NULL);
		return;
	}

	ESP_ERROR_CHECK(esp_timer_create(&heartbeat_config, &heartbeat_timer));
	ESP_ERROR_CHECK(esp_timer_start_periodic(heartbeat_timer, 500000));
	ESP_LOGI(adapter_tag, "CAN listen-only, %d bit/s; TX disabled",
	    CONFIG_SAVVYCAN_CAN_BITRATE);

#ifdef CONFIG_SAVVYCAN_WIFI_AP
	result = wifi_ap_init(CONFIG_SAVVYCAN_WIFI_SSID,
	    CONFIG_SAVVYCAN_WIFI_PASSWORD);
#else
	result = wifi_init(CONFIG_SAVVYCAN_WIFI_SSID,
	    CONFIG_SAVVYCAN_WIFI_PASSWORD);
#endif
	if (result != ESP_OK) {
		ESP_LOGE(adapter_tag, "Wi-Fi initialization failed: %s; "
		    "check SavvyCAN adapter menuconfig",
		    esp_err_to_name(result));
	} else if (xTaskCreatePinnedToCore(tcp_task, "gvret_tcp", 8192, NULL,
	    5, NULL, 0) != pdPASS) {
		ESP_LOGE(adapter_tag, "Cannot create TCP task");
		abort();
	}

	for (;;) {
		can_frame_t frame;
		adapter_packet_t packet;
		uint32_t timestamp, session;

		session = atomic_load(&adapter_session);
		if (session != previous_session) {
			session_start = (uint32_t)esp_timer_get_time();
			previous_session = session;
			discard_old = true;
		}
		err = can_twai_receive_timed(&frame, &timestamp, 100);
		if (err == ETIMEDOUT) {
			/* An empty queue ends initial backlog filtering. */
			discard_old = false;
			continue;
		}
		if (err != 0) {
			ESP_LOGW(adapter_tag, "CAN receive failed: %d", err);
			vTaskDelay(pdMS_TO_TICKS(1000));
			continue;
		}
		atomic_fetch_add(&adapter_received, 1);
		if (frame.msgEID.RTR) {
			atomic_fetch_add(&adapter_rtr, 1);
			continue;
		}
		if (session == 0 || session != atomic_load(&adapter_session))
			continue;
		/* Compare the initial backlog against the session start. */
		if (discard_old) {
			if ((int32_t)(timestamp - session_start) < 0)
				continue;
			discard_old = false;
		}
		packet.session = session;
		packet.length = gvret_encode_frame(&frame, timestamp,
		    packet.data);
		if (packet.length != 0 &&
		    xQueueSend(adapter_queue, &packet, 0) != pdPASS)
			atomic_fetch_add(&adapter_dropped, 1);
	}
}

void
app_main(void)
{
	adapter_queue = xQueueCreateStatic(ADAPTER_QUEUE_SIZE,
	    sizeof (adapter_packet_t), adapter_queue_storage,
	    &adapter_queue_control);
	if (adapter_queue == NULL ||
	    xTaskCreatePinnedToCore(adapter_task, "can_adapter", 4096, NULL,
	    10, NULL, 1) != pdPASS) {
		ESP_LOGE(adapter_tag, "Cannot create CAN adapter task/queue");
		abort();
	}
}
