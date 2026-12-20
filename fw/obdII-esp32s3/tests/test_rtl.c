#include <errno.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>
#include "test_idf.h"
#include "rt_light.h"
#include "carmon.h"
#include "carmon_platform.h"

static int core, gpio_level, call_order[32], calls, starts, stops;
static int red_level, green_level;
static bool running, diag, enter_diag, leave_diag;
static int64_t now_us;
static alarm_cb_t alarm_callback;
static unsigned int test_errors;

int xPortGetCoreID(void) { return core; }
int gpio_set_level(int pin, int level)
{
    assert(level == 0 || level == 1);
    switch (pin) {
    case CARMON_GPIO_HEARTBEAT: gpio_level = level; break;
    case CARMON_GPIO_LED_RED: red_level = level; break;
    case CARMON_GPIO_LED_GREEN: green_level = level; break;
    default: assert(0);
    }
    return 0;
}
int64_t esp_timer_get_time(void) { return now_us; }
BOOL mon_is_diag_mode(void) { return diag ? TRUE : FALSE; }
esp_err_t gptimer_new_timer(const gptimer_config_t *c, gptimer_handle_t *h)
{ assert(core == 1 && c->resolution_hz == 1000000 && c->intr_priority == 1); *h = (void *)1; return 0; }
esp_err_t gptimer_set_alarm_action(gptimer_handle_t h, const gptimer_alarm_config_t *a)
{ assert(a->alarm_count == 500 && a->reload_count == 0 && a->flags.auto_reload_on_alarm); return 0; }
esp_err_t gptimer_register_event_callbacks(gptimer_handle_t h, const gptimer_event_callbacks_t *c, void *arg)
{ alarm_callback = c->on_alarm; return 0; }
esp_err_t gptimer_enable(gptimer_handle_t h) { return 0; }
esp_err_t gptimer_start(gptimer_handle_t h) { assert(!running); running = true; ++starts; return 0; }
esp_err_t gptimer_stop(gptimer_handle_t h) { assert(running); running = false; ++stops; return 0; }

unsigned int
cm_error_get(void)
{
	return (test_errors);
}

static void
tick(void)
{
	gptimer_alarm_event_data_t e = {0};

	assert(running);
	now_us += 500;
	assert(!alarm_callback((void *)1, &e, NULL));
}

/* Check both edges against active-low D1 and count flashes in three seconds. */
static int
check_blink(int red, int green)
{
	int flashes = 0;

	for (int i = 0; i < RTL_TIME_MS2RTICKS(3000); i++) {
		int previous = gpio_level;

		calls = 0;
		tick();
		assert(red_level == (!gpio_level && red));
		assert(green_level == (!gpio_level && green));
		if (previous && !gpio_level)
			flashes++;
	}
	assert(flashes > 1);
	return (flashes);
}

static void
test_heartbeat(void)
{
	int slow, fast;

	rtl_hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_RED);
	tick();
	assert(!gpio_level && red_level && !green_level);
	rtl_hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	tick();
	assert(gpio_level && !red_level && !green_level);

	rtl_hb_mode(HB_MODE_FIFTY_FIFTY, 500, 0, HB_COLOR_GREEN);
	(void) check_blink(0, 1);

	/* Both channels must flash together during DPF regeneration. */
	rtl_hb_mode(HB_MODE_TICKS, 500, 1, HB_COLOR_YELLOW);
	slow = check_blink(1, 1);
	rtl_hb_mode(HB_MODE_TICKS, 125, 1, HB_COLOR_YELLOW);
	fast = check_blink(1, 1);
	assert(fast > slow);
	rtl_hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_YELLOW);
	tick();
	assert(!gpio_level && red_level && green_level);
	rtl_hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	tick();
	assert(gpio_level && !red_level && !green_level);
}

/* Check both channels on every simulated 500 us tick. */
static void
check_led(int ms, int color)
{
	int i;

	for (i = 0; i < RTL_TIME_MS2RTICKS(ms); i++) {
		calls = 0;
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
 * Start each case in a fresh process so the first RTL tick sees the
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

	core = 1;
	assert(rtl_init() == 0);
	assert(rtl_svc_handler_enable() == 0);
	test_errors = errors;

	/* Steady green makes any suppression of normal output visible. */
	rtl_hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_GREEN);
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
	rtl_hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	test_errors = CM_ERR_EEPROM | CM_ERR_RTC;
	check_led(3000, HB_COLOR_NONE);

	/* Check the green heartbeat against active-low D1 for one cycle. */
	rtl_hb_mode(HB_MODE_FIFTY_FIFTY, 500, 0, HB_COLOR_GREEN);
	test_errors |= CM_ERR_SD;
	for (i = 0; i < RTL_TIME_MS2RTICKS(3000); i++) {
		int previous = gpio_level;

		calls = 0;
		tick();
		if (previous && !gpio_level)
			flashes++;
		if (i < RTL_TIME_MS2RTICKS(100)) {
			assert(red_level && !green_level);
		} else {
			assert(!red_level && green_level == !gpio_level);
		}
	}
	assert(flashes == 6);

	/* Switch to steady yellow during the second red flash. */
	check_led(50, HB_COLOR_RED);
	rtl_hb_mode(HB_MODE_ON, 0, 0, HB_COLOR_YELLOW);
	check_led(50, HB_COLOR_RED);
	check_led(2900, HB_COLOR_YELLOW);

	for (i = 2; i < 200; i++) {
		check_led(100, HB_COLOR_RED);
		check_led(2900, HB_COLOR_YELLOW);
	}

	/* No further flashes while the same SD error remains set. */
	check_led(6000, HB_COLOR_YELLOW);

	/* Clear during a flash, then verify a fresh three-second cycle. */
	rtl_hb_mode(HB_MODE_OFF, 0, 0, HB_COLOR_NONE);
	test_errors = 0;
	check_led(1, HB_COLOR_NONE);
	test_errors = CM_ERR_SD;
	check_led(50, HB_COLOR_RED);
	test_errors = 0;
	check_led(1, HB_COLOR_NONE);
	test_errors = CM_ERR_SD;
	check_led(100, HB_COLOR_RED);
	check_led(2900, HB_COLOR_NONE);
	check_led(50, HB_COLOR_RED);
	test_errors = 0;
}

static int first(void) { call_order[calls++] = 1; if (enter_diag) diag = true; return 0; }
static int second(void) { call_order[calls++] = 2; if (leave_diag) diag = false; return 0; }
static int third(void) { call_order[calls++] = 3; return 0; }

int main(void)
{
    test_startup(0);
    test_startup(CM_ERR_SD);
    test_startup(CM_ERR_EEPROM);
    test_startup(CM_ERR_RTC);
    test_startup(CM_ERR_SD | CM_ERR_EEPROM);
    test_startup(CM_ERR_SD | CM_ERR_RTC);
    test_startup(CM_ERR_EEPROM | CM_ERR_RTC);
    test_startup(CM_ERR_SD | CM_ERR_EEPROM | CM_ERR_RTC);

    assert(rtl_init() == EINVAL); /* Must allocate the interrupt on CPU1. */
    core = 1;
    assert(rtl_init() == 0);
    assert(rtl_init() == EINVAL);
    rtl_timer_t *timers[17] = {0};
    for (int i = 0; i < 16; ++i) assert(rtl_timer_init(&timers[i], 1000) == 0);
    assert(rtl_timer_init(&timers[16], 1000) == ENOSPC);
    assert(timers[16] == NULL); /* Exhaustion must not return an out-of-bounds slot. */
    assert(rtl_timer_init(&timers[0], 500) == 0); /* Reuse when pool is full. */
    int a = rtl_svc_init("first", first, TRUE, FALSE);
    int b = rtl_svc_init("second", second, TRUE, TRUE);
    assert(a == 0 && b == 1);
    assert(rtl_svc_enable(-1) == EINVAL && rtl_svc_disable(16) == EINVAL);
    assert(rtl_svc_handler_enable() == 0 && rtl_svc_handler_enable() == 0 && starts == 1);
    tick();
    assert(rtl_timer_expired(timers[0]) && !rtl_timer_expired(timers[1]));
    assert(calls == 2 && call_order[0] == 1 && call_order[1] == 2);
    tick();
    assert(rtl_timer_expired(timers[1]));
    diag = true; calls = 0; tick();
    assert(calls == 1 && call_order[0] == 2);
    assert(rtl_svc_disable(b) == 0); calls = 0; tick(); assert(calls == 0);
    assert(rtl_svc_enable(b) == 0); tick(); assert(calls == 1);
    /* Once entered, diagnostic filtering lasts until the end of this pass,
     * even if another service leaves diagnostic mode in the same interrupt. */
    assert(rtl_svc_init("third", third, TRUE, FALSE) == 2);
    diag = false; enter_diag = true; leave_diag = true; calls = 0;
    tick();
    assert(calls == 2 && call_order[0] == 1 && call_order[1] == 2);
    enter_diag = false; leave_diag = false; calls = 0;
    tick();
    assert(calls == 3 && call_order[2] == 3);
    test_heartbeat();
    test_sd_error();
    assert(rtl_suspend() == 0 && !running && stops == 1);
    assert(rtl_svc_handler_disable() == 0 && stops == 1);
    puts("RTL PASS: CPU affinity, 500-us alarm, pool exhaustion, timer expiry, "
        "service order/filtering, heartbeat and startup/runtime LED errors");
    return 0;
}
