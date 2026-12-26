#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#include "test_idf.h"
#include "carmon.h"
#include "carmon_platform.h"
#include "heartbeat.h"

#define	STEP_MS		10

static int gpio_level = -1, red_level = -1, green_level = -1;
static int64_t now_us;
static unsigned int test_errors;
static void (*task)(void *);
static jmp_buf task_exit;

int
gpio_set_level(int pin, int level)
{
	assert(level == 0 || level == 1);
	switch (pin) {
	case CARMON_GPIO_HEARTBEAT:
		gpio_level = level;
		break;
	case CARMON_GPIO_LED_RED:
		red_level = level;
		break;
	case CARMON_GPIO_LED_GREEN:
		green_level = level;
		break;
	default:
		assert(0);
	}
	return (0);
}

int64_t
esp_timer_get_time(void)
{
	return (now_us);
}

unsigned int
cm_error_get(void)
{
	return (test_errors);
}

/* Simulate a 100 Hz scheduler and stop after one full green cycle. */
typedef unsigned int TickType_t;
typedef int portMUX_TYPE;
#define	portMUX_INITIALIZER_UNLOCKED	0
#define	portENTER_CRITICAL(p)		assert((*(p))++ == 0)
#define	portEXIT_CRITICAL(p)		assert((*(p))-- == 1)
#define	pdMS_TO_TICKS(ms)		((ms) / STEP_MS)
#define	pdPASS				1
#define	ESP_ERR_NO_MEM			0x101

static int
xTaskCreatePinnedToCore(void (*entry)(void *), const char *name,
    unsigned int stack, void *arg, int priority, void *handle, int cpu)
{
	assert(name != NULL && stack > 0 && priority == 2 && cpu == 1);
	assert(arg == NULL && handle == NULL);
	task = entry;
	return (pdPASS);
}

static TickType_t
xTaskGetTickCount(void)
{
	return (now_us / (STEP_MS * 1000));
}

static int
xTaskDelayUntil(TickType_t *wake, TickType_t ticks)
{
	assert(*wake == xTaskGetTickCount() && ticks == 1);
	assert(gpio_level == (now_us < 250000));
	assert(green_level == !gpio_level && red_level == 0);
	*wake += ticks;
	now_us += STEP_MS * 1000;
	if (now_us == 500000)
		longjmp(task_exit, 1);
	return (pdPASS);
}

/* Allow deterministic single steps without adding firmware test hooks. */
#include "../components/devices/heartbeat.c"

static void
tick(void)
{
	hb_svc();
	now_us += STEP_MS * 1000;
}

/* Sample each 25 ms DPF pulse at the actual 10 ms task cadence. */
static void
check_blink(int pause)
{
	int i, on;

	for (i = 0; i < 3000; i += STEP_MS) {
		assert(hb_mode(HB_MODE_TICKS, pause, 1, HB_COLOR_YELLOW) == 0);
		tick();
		on = i % (200 + pause) < 25;
		assert(gpio_level == !on);
		assert(red_level == on && green_level == on);
	}
}

static void
test_heartbeat(void)
{
	assert(hb_init() == ESP_OK && task != NULL);
	if (setjmp(task_exit) == 0) {
		task(NULL);
		assert(0);
	}

	assert(hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_RED) == 0);
	tick();
	assert(!gpio_level && red_level && !green_level);
	assert(hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE) == 0);
	tick();
	assert(gpio_level && !red_level && !green_level);

	check_blink(500);
	check_blink(125);
	assert(hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_YELLOW) == 0);
	tick();
	assert(!gpio_level && red_level && green_level);
	assert(hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE) == 0);
	tick();
	assert(gpio_level && !red_level && !green_level);
}

/* Check both channels on every simulated task wake-up. */
static void
check_led(int ms, int color)
{
	int i;

	assert(ms % STEP_MS == 0);
	for (i = 0; i < ms; i += STEP_MS) {
		tick();
		assert(red_level == ((color & HB_COLOR_RED) != 0));
		assert(green_level == ((color & HB_COLOR_GREEN) != 0));
	}
}

/* Check one second of startup indication for one device. */
static void
check_slot(int flashes)
{
	int i;

	for (i = 0; i < flashes; i++) {
		check_led(100, HB_COLOR_RED);
		check_led(100, HB_COLOR_NONE);
	}
	check_led(1000 - 200 * flashes, HB_COLOR_NONE);
}

/*
 * Start each case in a fresh process so the first task cycle sees the
 * requested errors without a test-only reset of the firmware state.
 */
static void
test_startup(unsigned int errors)
{
	pid_t pid;
	int status, cycle;

	pid = fork();
	assert(pid >= 0);
	if (pid != 0) {
		assert(waitpid(pid, &status, 0) == pid);
		assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		return;
	}

	test_errors = errors;

	/* Steady green makes any suppression of normal output visible. */
	hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_GREEN);
	if (errors == 0) {
		check_led(9000, HB_COLOR_GREEN);
	} else {
		for (cycle = 0; cycle < 3; cycle++) {
			check_slot((errors & CM_ERR_SD) ? 1 : 0);
			check_slot((errors & CM_ERR_EEPROM) ? 2 : 0);
			check_slot((errors & CM_ERR_RTC) ? 3 : 0);
		}
	}

	/* A persistent startup fault must not trigger another burst. */
	check_led(3000, HB_COLOR_GREEN);
	_exit(0);
}

/*
 * A new SD failure produces 200 flashes over ten minutes.
 * Only the red flash itself overrides the regular indication.
 */
static void
test_sd_error(void)
{
	int i, flashes = 0;

	/* EEPROM and RTC faults alone must not restart the indication. */
	hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	test_errors = CM_ERR_EEPROM | CM_ERR_RTC;
	check_led(3000, HB_COLOR_NONE);

	/* Check the green heartbeat against active-low D1 for one cycle. */
	hb_mode(HB_MODE_FIFTY_FIFTY, 500, 0, HB_COLOR_GREEN);
	test_errors |= CM_ERR_SD;
	for (i = 0; i < 3000; i += STEP_MS) {
		int previous = gpio_level;

		tick();
		assert(gpio_level == (i % 500 < 250));
		if (previous && !gpio_level)
			flashes++;
		if (i < 100) {
			assert(red_level && !green_level);
		} else {
			assert(!red_level && green_level == !gpio_level);
		}
	}
	assert(flashes == 6);

	/* Switch to steady yellow during the second red flash. */
	check_led(50, HB_COLOR_RED);
	hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_YELLOW);
	check_led(50, HB_COLOR_RED);
	check_led(2900, HB_COLOR_YELLOW);

	for (i = 2; i < 200; i++) {
		check_led(100, HB_COLOR_RED);
		check_led(2900, HB_COLOR_YELLOW);
	}

	/* No further flashes while the same SD error remains set. */
	check_led(6000, HB_COLOR_YELLOW);

	/* Clear during a flash, then verify a fresh three-second cycle. */
	hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	test_errors = 0;
	check_led(STEP_MS, HB_COLOR_NONE);
	test_errors = CM_ERR_SD;
	check_led(50, HB_COLOR_RED);
	test_errors = 0;
	check_led(STEP_MS, HB_COLOR_NONE);
	test_errors = CM_ERR_SD;
	check_led(100, HB_COLOR_RED);
	check_led(2900, HB_COLOR_NONE);
	check_led(50, HB_COLOR_RED);
	test_errors = 0;
}

int
main(void)
{
	test_startup(0);
	test_startup(CM_ERR_SD);
	test_startup(CM_ERR_EEPROM);
	test_startup(CM_ERR_RTC);
	test_startup(CM_ERR_SD | CM_ERR_EEPROM);
	test_startup(CM_ERR_SD | CM_ERR_RTC);
	test_startup(CM_ERR_EEPROM | CM_ERR_RTC);
	test_startup(CM_ERR_SD | CM_ERR_EEPROM | CM_ERR_RTC);

	test_heartbeat();
	/* Complete the startup window before injecting runtime faults. */
	check_led(3000, HB_COLOR_NONE);
	test_sd_error();
	puts("HEARTBEAT PASS: task timing, D1, DPF and startup/runtime errors");
	return (0);
}
