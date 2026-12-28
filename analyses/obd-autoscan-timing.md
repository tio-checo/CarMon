# ESP32-S3 autonomous OBD autoscan timing

## Decision

Keep the 10 ms PID schedule on CPU1, with the GPTimer interrupt and the
priority-10 autoscan task on that core. Pin the priority-18 lwIP TCP/IP
task to CPU0. Leave Wi-Fi modem sleep at its ESP-IDF default and keep the
full HTTPS uploader enabled. This is the configuration tested in **N**.

With full HTTPS traffic and Wi-Fi power saving disabled, changing lwIP
affinity reduced the largest observed period error from **4,908 µs (G)**
to **236 µs (M)**. With power saving restored, **N** recorded 62,103
intervals between 9,719 and 10,284 µs. Only 20 exceeded ±250 µs.
There were no recorded transaction overruns, queue drops or PID errors in N.

| Run | Network activity | lwIP | Wi-Fi modem sleep | Max task latency (µs) | Max period error (µs) | Intervals outside ±250 µs |
|:---|:---|:---|:---|---:|---:|---:|
| G | Full HTTPS | Either core | Off | 4,804 | 4,908 | 2,407 / 67,312 |
| K | HTTPS GET only | Either core | Off | 4,630 | 5,325 | 2,103 / 56,412 |
| L | HTTPS GET only | CPU0 | Off | 106 | 239 | 0 / 57,042 |
| M | Full HTTPS | CPU0 | Off | 123 | 236 | 0 / 55,871 |
| N | Full HTTPS | CPU0 | Default | 85 | 284 | 20 / 62,103 |

These are bench observations with an ECU simulator. They do not establish
a worst-case timing guarantee for a vehicle, a different access point or
an OTA flash operation. The tests did not measure current consumption.

## What was measured

The logger polled the [ECU simulator](../fw/obdII-esp32s3/examples/ecu_simulator/README.md)
on a second board. The target was one **request start every 10,000 µs**
across the configured PID sequence. The interval between two reads of
the same PID depends on the sequence. Timing came from the logger's
[autoscan code](../fw/obdII-esp32s3/components/carmon/obd.c), using local
monotonic timestamps. The measurements include software delays and do
not directly measure frame timing on the CAN wires.

- **Period** is the interval between consecutive starts of
  `obd_autoscan_read_pid()`. The histogram bins the absolute difference
  from 10,000 µs. A delayed request can produce a long period followed by
  a short one because each notification is consumed separately.
- **Timer latency** in the early runs measured the delay from the expected
  alarm to entry into the `ESP_TIMER_TASK` callback. From G onward the
  GPTimer driver reports the counter value minus the alarm value at
  1 MHz. The two measurements use different observation points.
- **Task latency** runs from the callback timestamp to the return from
  `ulTaskNotifyTake()`. It includes notification overhead and any waiting
  for CPU time or an earlier cycle to finish.
- **TX** runs from request start through the synchronous send. **RX**
  covers the remainder through response validation. **Total** measures
  the whole operation. Only successful transactions enter these three
  statistics. The maxima can come from different transactions.
- **Overruns** count operations taking longer than the target period,
  including failed attempts. A late start alone does not count.
  **Max pending** is the largest backlog of notifications after taking
  one. **Dropped** counts failed enqueues of samples. **Timestamps lost**
  counts overwritten callback timestamps.

## Test sequence

The first two runs compared task priorities before the histogram was
added. The lettered runs used priority 10. A through E2 used
`ESP_TIMER_TASK` on CPU0. G through N used a GPTimer on CPU1. The
autoscan task ran on CPU1 throughout. The logger used ESP-IDF 6.1.1,
a 160 MHz CPU clock and a 100 Hz FreeRTOS tick. Firmware history includes
`6a82580` (timing statistics), `bdf3605` (histogram) and `f680ec3`
(GPTimer). Individual experiments also used local changes.

| Run | Configuration and purpose |
|:---|:---|
| P5, P10 | Initial priority comparison at 5 and 10. The original reports did not include histograms. |
| A | Wi-Fi with default modem sleep and full HTTPS upload. Baseline with histogram. |
| B | Wi-Fi with default modem sleep, HTTPS upload disabled. |
| C | Wi-Fi disabled. Statistics printed locally over USB. |
| D | Wi-Fi enabled with `WIFI_PS_NONE`, HTTPS upload disabled. |
| E, E2 | Same Wi-Fi setting as D with full HTTPS upload. E2 repeated E after an extreme delay. |
| F | Proposed `ESP_TIMER_ISR` experiment. No measurement was reported. |
| G1, G | GPTimer on CPU1, `WIFI_PS_NONE`, full HTTPS and informational upload messages. G1 is an earlier snapshot of G. |
| H | As G with HTTPS upload disabled. Wi-Fi remained connected. |
| I | As G with informational upload messages suppressed. |
| J | As I with the CSV and SD read buffers in internal RAM instead of PSRAM. |
| K | HTTPS GET to `progress.php` only. No SD reads for upload or CSV POSTs. Normal SD logging continued. Informational upload messages stayed suppressed. |
| L | As K with the TCP/IP task pinned to CPU0. |
| M | As G with the TCP/IP task pinned to CPU0. Full HTTPS, PSRAM buffers and informational upload messages restored. |
| N | As M with default Wi-Fi modem sleep. Statistics retrieved manually through the TCP diagnostic menu. |

Before L, lwIP could run on either core. In K and L the uploader created a
new HTTPS client for each GET. The target interval was one second between
request starts. Slow requests could delay the next start, and errors led
to a five-second retry delay. Full upload also reads DLFS and sends CSV
batches to `upload.php`. Its request rate depends on the backlog and server.

## Interpretation

1. **Priority.** Raising the autoscan priority from 5 to 10 reduced mean
   task latency from 646 to 77 µs. P5 recorded 705 overruns and P10
   recorded none. The largest P10 period still reached 18,294 µs.
2. **Timer delivery.** With full upload, E2 to G reduced mean timer latency
   from 128 to 2 µs. The task could still start several milliseconds late.
   E reported a 237,102 µs period, a peak backlog of 21 notifications
   and zero transaction overruns. E2 did not reproduce that extreme.
   The aggregated measurements cannot identify its cause.
3. **Network load.** H had no period error above 1 ms. The errors above
   1 ms returned in I and persisted in J and K. Suppressing USB messages,
   moving buffers to internal RAM and removing upload reads and POSTs
   did not eliminate them. Even the small GET workload reproduced them.
4. **Core affinity.** K to L isolates the affinity change for the GET
   workload. G to M confirms the improvement with full upload. The
   uploader itself already ran on CPU0 at priority 3. An unpinned lwIP
   task at priority 18 could preempt autoscan on CPU1. This is consistent
   with both comparisons, although no scheduler trace was collected.
5. **Wi-Fi sleep.** M to N reduced the share within ±100 µs from 93.27%
   to 91.09%. Mean transaction time stayed close to 1.18 ms. The largest
   observed error increased by 48 µs. Default modem sleep was retained.
   A single run per configuration cannot resolve small differences reliably.

## Timing reports

The source data are the logger's aggregate diagnostic reports from the
bench sessions. Each row represents one snapshot. Do not add G1 to G.
P5 and P10 identify the two priority trials before histogram support.
No event-by-event trace was available.

### Request period

All times are in µs. The largest absolute error is the larger of
`10000 - min` and `max - 10000`. For example, B is limited by the long
interval of 13,822 µs, giving 3,822 µs. The logger prints integer means.
A displayed mean of 9,999 µs alone does not establish clock drift.

| Run | Intervals | Min | Mean | Max | Max abs. error | Within ±100 µs | Within ±250 µs | Outside ±1 ms |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| P5 | 57588 | 1014 | 10000 | 23763 | 13763 | — | — | — |
| P10 | 84643 | 2557 | 9999 | 18294 | 8294 | — | — | — |
| A | 111849 | 3737 | 10000 | 16166 | 6263 | 59.16% | 88.52% | 5635 |
| B | 58806 | 6196 | 10000 | 13822 | 3822 | 62.62% | 96.64% | 780 |
| C | 60000 | 9796 | 9999 | 10191 | 204 | 91.59% | 100.00% | 0 |
| D | 60001 | 7857 | 9999 | 12186 | 2186 | 75.55% | 98.58% | 177 |
| E | 60000 | 630 | 9999 | 237102 | 227102 | 69.03% | 88.37% | 3353 |
| E2 | 46633 | 4633 | 10000 | 15733 | 5733 | 65.26% | 89.64% | 2068 |
| G1 | 43061 | 5529 | 9999 | 14855 | 4855 | 89.78% | 96.45% | 675 |
| G | 67312 | 5230 | 9999 | 14908 | 4908 | 89.70% | 96.42% | 1076 |
| H | 55505 | 9091 | 9999 | 10920 | 920 | 99.12% | 99.96% | 0 |
| I | 57069 | 5466 | 10000 | 14621 | 4621 | 84.56% | 96.44% | 1034 |
| J | 52312 | 4826 | 10000 | 15329 | 5329 | 85.58% | 96.29% | 978 |
| K | 56412 | 4799 | 10000 | 15325 | 5325 | 91.12% | 96.27% | 1157 |
| L | 57042 | 9791 | 10000 | 10239 | 239 | 89.77% | 100.00% | 0 |
| M | 55871 | 9796 | 10000 | 10236 | 236 | 93.27% | 100.00% | 0 |
| N | 62103 | 9719 | 10000 | 10284 | 284 | 91.09% | 99.97% | 0 |

### Timer and task latency

Each timing cell below and in the transaction table gives **min / mean / max**
in µs. Timer and task counts were equal in each report. A dash in the
period table means the logger had no histogram for that run.

| Run | Wakeups | Timer latency | Task latency | Overruns | Max pending | Errors |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| P5 | 57589 | 15 / 88 / 3601 | 17 / 646 / 15191 | 705 | 1 | 0 |
| P10 | 84644 | 15 / 128 / 4817 | 17 / 77 / 5011 | 0 | 0 | 0 |
| A | 111850 | 15 / 126 / 4302 | 17 / 79 / 5668 | 0 | 0 | 0 |
| B | 58807 | 15 / 91 / 3370 | 17 / 32 / 2552 | 0 | 0 | 0 |
| C | 60002 | 15 / 52 / 122 | 17 / 38 / 77 | 0 | 0 | 0 |
| D | 60003 | 15 / 54 / 1877 | 17 / 23 / 504 | 1 | 0 | 1 |
| E | 60001 | 15 / 202 / 227002 | 18 / 106 / 112088 | 0 | 21 | 0 |
| E2 | 46634 | 19 / 128 / 4257 | 18 / 82 / 5315 | 0 | 0 | 0 |
| G1 | 43062 | 1 / 2 / 270 | 16 / 37 / 4737 | 0 | 0 | 0 |
| G | 67313 | 1 / 2 / 270 | 16 / 38 / 4804 | 0 | 0 | 0 |
| H | 55506 | 1 / 1 / 22 | 16 / 18 / 897 | 0 | 0 | 0 |
| I | 57071 | 1 / 2 / 189 | 16 / 42 / 4528 | 0 | 0 | 0 |
| J | 52313 | 1 / 2 / 249 | 16 / 43 / 4660 | 0 | 0 | 0 |
| K | 56413 | 1 / 2 / 284 | 16 / 44 / 4630 | 0 | 0 | 0 |
| L | 57043 | 1 / 2 / 40 | 16 / 20 / 106 | 0 | 0 | 0 |
| M | 55872 | 1 / 2 / 201 | 16 / 19 / 123 | 0 | 0 | 0 |
| N | 62105 | 1 / 2 / 217 | 16 / 22 / 85 | 0 | 0 | 0 |

All reports had **0 dropped samples** and **0 lost timestamps**.
D recorded one error and one overrun. Failed transactions are excluded
from the table below, so its successful maximum can still be below 10 ms.
Wakeups, completed requests and adjacent periods have separate counters.
The first request has no preceding period. A break in acquisition can
also reset the previous start, and a snapshot can catch a request in flight.

### Successful PID transactions

| Run | Successes | TX | RX | Total |
| :--- | ---: | ---: | ---: | ---: |
| P5 | 57589 | 277 / 2054 / 19913 | 25 / 240 / 10092 | 570 / 2295 / 20071 |
| P10 | 84644 | 288 / 815 / 6412 | 64 / 364 / 5888 | 567 / 1180 / 6758 |
| A | 111850 | 273 / 819 / 6322 | 66 / 361 / 5725 | 549 / 1180 / 8161 |
| B | 58807 | 274 / 580 / 2008 | 78 / 373 / 2895 | 549 / 953 / 3617 |
| C | 60001 | 288 / 526 / 890 | 42 / 347 / 2785 | 561 / 874 / 3343 |
| D | 60002 | 275 / 548 / 1481 | 77 / 389 / 3543 | 548 / 937 / 4331 |
| E | 60001 | 284 / 872 / 5496 | 90 / 358 / 6336 | 564 / 1230 / 7091 |
| E2 | 46634 | 287 / 853 / 5513 | 88 / 369 / 6094 | 565 / 1222 / 6559 |
| G1 | 43062 | 285 / 874 / 6530 | 44 / 360 / 6097 | 566 / 1235 / 7473 |
| G | 67313 | 285 / 877 / 6919 | 44 / 361 / 6097 | 565 / 1239 / 7572 |
| H | 55506 | 275 / 595 / 1452 | 86 / 377 / 3613 | 549 / 972 / 4355 |
| I | 57070 | 282 / 836 / 6511 | 74 / 358 / 5428 | 582 / 1195 / 6747 |
| J | 52313 | 284 / 818 / 6840 | 89 / 353 / 5519 | 588 / 1172 / 7254 |
| K | 56413 | 290 / 823 / 6713 | 87 / 372 / 5123 | 587 / 1196 / 6969 |
| L | 57043 | 291 / 780 / 1507 | 87 / 374 / 3578 | 588 / 1154 / 4462 |
| M | 55872 | 285 / 840 / 1608 | 80 / 343 / 3199 | 582 / 1184 / 4177 |
| N | 62105 | 317 / 796 / 1675 | 81 / 385 / 4123 | 609 / 1182 / 4992 |

### Absolute period deviation histogram

Cells are interval counts. Headings give inclusive ranges in µs, except
for the open-ended last bin. The eight counts in each row sum to the
period count above. Cumulative percentages use that count as the denominator
and round to the nearest 0.01 percentage point.

| Run | 0–50 | 51–100 | 101–250 | 251–500 | 501–1000 | 1001–2000 | 2001–5000 | >5000 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| A | 41939 | 24232 | 32834 | 3129 | 4080 | 3439 | 2131 | 65 |
| B | 26415 | 10408 | 20008 | 497 | 698 | 603 | 177 | 0 |
| C | 35852 | 19099 | 5049 | 0 | 0 | 0 | 0 | 0 |
| D | 12352 | 32980 | 13816 | 449 | 227 | 166 | 11 | 0 |
| E | 23945 | 17471 | 11607 | 1652 | 1972 | 2098 | 1147 | 108 |
| E2 | 19827 | 10608 | 11367 | 1112 | 1651 | 1297 | 759 | 12 |
| G1 | 28858 | 9801 | 2873 | 438 | 416 | 389 | 286 | 0 |
| G | 44913 | 15466 | 4526 | 700 | 631 | 628 | 448 | 0 |
| H | 41176 | 13843 | 466 | 14 | 6 | 0 | 0 | 0 |
| I | 29367 | 18891 | 6780 | 467 | 530 | 615 | 419 | 0 |
| J | 29003 | 15764 | 5605 | 434 | 528 | 609 | 366 | 3 |
| K | 41976 | 9425 | 2908 | 534 | 412 | 653 | 500 | 4 |
| L | 39850 | 11356 | 5836 | 0 | 0 | 0 | 0 | 0 |
| M | 39623 | 12487 | 3761 | 0 | 0 | 0 | 0 | 0 |
| N | 41063 | 15504 | 5516 | 20 | 0 | 0 | 0 | 0 |

## Reproducing N

1. Use the ESP32-S3 logger and ECU simulator on the same 500 kbit/s CAN
   bus. Use ESP-IDF 6.1.1 and the same PID sequence for every comparison.
   Set autonomous sampling to 10 ms in EEPROM before restarting the logger.
2. Check the effective `sdkconfig`. The project
   [defaults](../fw/obdII-esp32s3/sdkconfig.defaults) select
   `CONFIG_LWIP_TCPIP_TASK_AFFINITY_CPU0=y`. An existing local configuration
   may override the defaults. Verify TCP/IP priority 18, Wi-Fi on CPU0,
   the 100 Hz tick and the 160 MHz CPU clock. The
   [Wi-Fi initialization](../fw/obdII-esp32s3/components/communication/wifi.c)
   leaves modem sleep at the ESP-IDF default (`WIFI_PS_MIN_MODEM`).
3. Enable HTTPS upload with local credentials. Leave OTA disabled during
   the run. Use the standard 32 KiB CSV buffer and 20-sector read cache in
   PSRAM. Keep enough unuploaded DLFS data on the card to exercise the
   [uploader](../fw/obdII-esp32s3/components/communication/log_upload.c).
   Verify successful GET and POST requests and advancing offsets throughout
   the measurement. Leave upload information messages enabled.
4. Start autonomous acquisition and let it run for about ten minutes.
   Avoid opening diagnostics while collecting data. Entering the menu
   pauses normal sampling and DLFS servicing.
5. Connect by TCP as described in the [logger README](../fw/obdII-esp32s3/README.md).
   Send `<Dt>`, then press `a` in the [diagnostic menu](../fw/obdII-esp32s3/components/communication/mon.c).
   Save the complete report, including counts and histogram. Press `0`
   to leave. Restart for an independent run. The temporary ten-minute
   USB report and GET-only loop have been removed.

For a repeat comparison, keep the access point, signal level, PID list,
server, SD backlog, reporting method and run length as similar as possible.
Record uploaded bytes and request counts alongside the histogram. This
helps distinguish a change in network workload from a scheduling effect.
