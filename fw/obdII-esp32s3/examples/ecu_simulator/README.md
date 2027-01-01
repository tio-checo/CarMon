# OBD ECU simulator

This application turns a second ESP32-S3 CarMon board into an ECU that
answers all **21 PIDs** in the logger's 9/6/6 autoscan configuration and
its fallback `CM_AUTOSCAN_PIDG` list. It simulates a short drive at 1500 RPM
and 50 km/h, then stops the engine while continuing to answer CAN requests.
Use this transition to [check EEPROM persistence](#checking-the-loggers-eeprom-after-an-engine-stop).

The simulator also reports active DPF regeneration and sends stationary
GPS data over K-line using UTC obtained from an NTP server over Wi-Fi.

## Shared code

The build directly compiles these main-project sources:

- `components/platform/esp32s3/can_twai.c`: CAN controller, RX and TX;
- `components/platform/esp32s3/board.c`: GPIO and transceiver initialization;
- `components/communication/can_isotp.c`: synchronous ISO-TP transport;
- `components/communication/wifi.c`: station connection and reconnection;
- headers defining GPIO pins, CAN frames, OBD services and PID numbers.

The simulator does not use `can_hal.c` or `obd.c`. It can run without an
EEPROM, RTC or SD card.
Local `main/ecu_sim_pid.c` supplies the simulated OBD payloads, independently
of CAN framing and ISO-TP segmentation.

## Build and flash

Using ESP-IDF 6.1.1:

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh
cd ~/projects/CarMon/fw/obdII-esp32s3/examples/ecu_simulator
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

Replace `/dev/cu.usbmodemXXXX` with the port of the **simulator board**.
Each application has its own `build` and `sdkconfig`. The console uses
internal USB Serial/JTAG. **Press Enter in the simulator monitor** to
enable OBD responses after each reset.

Before building, run `idf.py menuconfig` in this application's directory and
set the station SSID and password under **ECU simulator**. Credentials are
stored in the ignored local `sdkconfig` and compiled into the firmware.
`ecu_sim_time.c` starts the shared Wi-Fi backend on CPU0 and waits for NTP
from `pool.ntp.org`. After the first synchronization it releases the SNTP
client and initialization task; the system clock keeps running. CAN starts
immediately on CPU1 and continues while Wi-Fi or NTP is unavailable.

## Wiring and addressing

Connect CAN H, CAN L and GND between both boards. Use 120 ohm termination
at both ends, accounting for resistors already fitted. Both boards must
use 500 kbit/s. Use normal mode on the logger for OBD exchanges. Simulator
builds enable TWAI self-test so transmission can also complete without ACK,
allowing an idle activity frame to reach a logger in listen-only mode.

The simulator receives requests on standard 11-bit ID **7DF** and sends
responses on **7E8**. It also expects Flow Control on **7DF**, matching the
current logger configuration. Physical request ID `7E0` is not selected
in the current ISO-TP address configuration.

## GPS over K-line

Connect K6 (K-line) and GND between the boards. The K-line pull-up circuit
must have its normal 12 V supply. The simulator drives Q3 through GPIO8
using inverted UART1 TX at 9600 baud, 8N1. UART inversion is configured
before routing TX to the pin. Initial GPIO direction setup leaves pin
reservation to the UART driver.

`main/gps_sim.c` runs a separate task on CPU0. Once
`ecu_sim_time_ready()` reports a synchronized clock, it sends one GPRMC
and one GPGGA sentence per second, with a common UTC timestamp, XOR
checksums and CR/LF termination. Position is fixed at 50 degrees 05.0000
minutes north, 14 degrees 25.0000 minutes east. GPS speed stays at zero
throughout the test, including while OBD PID `0D` reports 50 km/h. GGA
reports a valid fix, eight satellites and 250 m altitude.
Coordinates can be changed through the `GPS_SIM_LATITUDE` and
`GPS_SIM_LONGITUDE` definitions.

After allowing the logger to receive data in normal operation, its TCP
diagnostic command `g` should report `Chsum errors: 0`, `GGA fix quality: 1`
and `HW clock synced: Yes` when RTC access succeeds. GPS reception pauses
while diagnostics are open. DLFS GPS logging requires autonomous mode and
at least one successfully logged OBD PID. The logger uses GPS to set the external RTC
and initializes the system clock only if its time is still invalid.

## Supported autoscan PIDs

Data lengths below exclude the positive response service and PID bytes.
Standard requests use service `01` and replies start with `41 PID`.
Toyota requests use service `21` and replies start with `61 PID`, as
selected by the logger's `OBD_GET_MODE_FROM_PID()` macro.

| Service | PID | Data bytes | Simulated value |
|---|---|---:|---|
| `01` | `04` | 1 | Calculated engine load, approximately 25% |
| `01` | `05` | 1 | Coolant temperature, 90 degrees Celsius |
| `01` | `0B` | 1 | Intake manifold absolute pressure, 101 kPa |
| `01` | `0C` | 2 | Engine speed, 1500 RPM then 0 RPM |
| `01` | `0D` | 1 | Vehicle speed, 50 km/h then 0 km/h |
| `01` | `0F` | 1 | Intake air temperature, 25 degrees Celsius |
| `01` | `10` | 2 | Mass air flow, 15 g/s |
| `01` | `11` | 1 | Absolute throttle position, 20% |
| `01` | `23` | 2 | Fuel rail pressure, 30 MPa |
| `01` | `24` | 4 | O2 sensor lambda 1.0, voltage approximately 0.45 V |
| `01` | `2C` | 1 | Commanded EGR, approximately 25% |
| `01` | `2D` | 1 | EGR error, 0% |
| `01` | `33` | 1 | Barometric pressure, 100 kPa |
| `01` | `34` | 4 | O2 sensor lambda 1.0, current 0 mA |
| `01` | `42` | 2 | Control module voltage, 13.8 V |
| `01` | `49` | 1 | Accelerator pedal position D, approximately 10% |
| `01` | `4C` | 1 | Commanded throttle actuator, 20% |
| `01` | `78` | 9 | EGT11-14: 550, 600, 300 and 350 degrees Celsius |
| `21` | `AD` | 29 | Injector feedback: -2, 0, +2 and +4 |
| `21` | `DD` | 22 | DPF accumulation 40%, regeneration active |
| `21` | `EF` | 2 | DPF differential pressure, raw data `05 80` |

Payload lengths follow the existing RAV4 log
`namery/obd-log/rav4/sd6/csv/obd-351-20261030-134238.csv`.
Toyota `AD` and `DD` have zero placeholders for undocumented fields;
the values consumed by the logger and its alarms occupy their original
offsets. They are test payloads, not a complete Toyota ECU model.

The extended EEPROM configuration has groups of 9/6/6 PIDs:

```text
0C 10 23 EF 11 24 2D 34 4C
04 0B 0D 2C 49 42
05 0F 33 78 AD DD
```

Only engine speed and vehicle speed change during the test. The logger
selects the PID groups from its EEPROM or its fallback configuration.
The simulator needs no EEPROM configuration.

## Checking the logger's EEPROM after an engine stop

The first valid RPM request (`01 0C`) starts an 18-second timer. On the first
RPM request at or after the deadline, the simulator prints `Engine stopped`
once and replies with 0 RPM. Subsequent vehicle speed requests (`01 0D`)
return 0 km/h. Both values stay at zero until the simulator restarts.

The logger saves the distance since the last DPF regeneration when it
receives an RPM reading of 200 or less after a reading above 200. Simply
disconnecting CAN leaves the logger waiting for a response.

1. Run the logger in autonomous mode with its EEPROM connected and both
   PIDs `0C` and `0D` enabled. Restart the **simulator** and press Enter in
   its USB monitor to start a fresh run.
2. Keep the logger out of diagnostics until the simulator prints
   `Engine stopped`. Allow another two seconds for the logger to process
   the response and write the EEPROM.
3. Send `<Dt>` over TCP to the logger, then press `e`. Check for
   `CRC nv: valid` and record the 64-byte NV block at offsets `0x40–0x7F`.
4. Restart **only the logger**, leaving the simulator stopped. Reconnect
   over TCP and repeat `<Dt>` and `e`. The CRC should still be valid and
   the NV bytes should match. This second check matters because `e` displays
   the RAM copy that the logger loads from EEPROM at startup.

The first two NV bytes store the distance in tenths of a kilometre, most
significant byte first. Starting from zero, 18 seconds at 50 km/h covers
about 250 m, so expect `00 02` at offsets `0x40–0x41`. If the logger already
has a valid saved distance, compare the new value with the previous one.
The CRC at `0x7E–0x7F` also depends on the other bytes in the NV block.

## Checking DPF regeneration on the logger

PID `DD` sets the regeneration flag and reports 40% accumulation. The
logger refreshes the LCD on PID `AD`, so look for `R` in the first
column on the next `AD` after `DD`. The displayed temperature is EGT11
(550 degrees Celsius).

The logger's yellow LED indication follows EGT12 (600 degrees Celsius) from PID
`78`, independently of the regeneration flag. From a cold start, the
first four readings leave the LED off, then make it blink slowly, blink
quickly and finally stay on. The simulator holds these values constant
even after the engine stops, so the DPF indication can remain active.

## Example exchanges

RPM while running (1500 RPM)

```text
7DF  [8]  02 01 0C 00 00 00 00 00
7E8  [8]  04 41 0C 17 70 00 00 00
```

RPM and vehicle speed after the stop

```text
7DF  [8]  02 01 0C 00 00 00 00 00
7E8  [8]  04 41 0C 00 00 00 00 00
7DF  [8]  02 01 0D 00 00 00 00 00
7E8  [8]  03 41 0D 00 00 00 00 00
```

Toyota DPF differential pressure:

```text
7DF  [8]  02 21 EF 00 00 00 00 00
7E8  [8]  04 61 EF 05 80 00 00 00
```

PID `78`, `AD` and `DD` responses use multiple CAN frames. The shared
ISO-TP implementation sends a First Frame, waits for the logger's Flow
Control, then sends Consecutive Frames while respecting BS and STmin.
For example, the `AD` OBD payload has 31 bytes including `61 AD` and is
transmitted as one First Frame plus four Consecutive Frames.

Request payloads contain exactly two bytes: service and PID. CAN padding is
removed by ISO-TP. Unsupported PIDs, wrong services and malformed requests
are ignored, preserving the original simulator behavior. PID support
bitmaps, freeze frames and DTC services are not implemented.

## Startup and limitations

After each reset, the simulator prints `ECU off: press Enter on USB to enable OBD`.
It sends only standard CAN ID `2C0` with eight zero bytes, immediately and
then once per second, even while the logger sends requests. It discards
incoming frames without sending OBD responses or ISO-TP Flow Control.
This state lasts indefinitely without USB input. Heartbeat, Wi-Fi, NTP
and GPS run independently.

Enter (CR or LF) enables OBD until the next reset. The simulator prints
`Ready: CAN 500 kbit/s, RPM=1500` and waits for a new request. The first
RPM request starts the 18-second drive. Per-request `RX` and
`TX` logs are disabled in `ecu_sim_process_request()`.
Errors are printed on the USB console. Active-low heartbeat LED D1 (GPIO9)
blinks for 500 ms on / 500 ms off using an independent ESP timer.

Only `ecu_sim_task()` owns CAN on CPU1. The simulator waits for the next
request after an ISO-TP error. The shared TWAI driver starts recovery
when transmission encounters bus-off and reinitializes the controller
if a pending transmission times out.

Once enabled, the simulator sends `2C0` after each one-second receive
timeout. This lets a logger in listen-only mode detect
CAN activity and retry its pending PID. The timeout does not restart the
simulated drive.

To change the run time, edit `ECU_SIM_RUN_US` in `main/ecu_sim.c`
(microseconds). Set the initial engine speed with `ECU_SIM_RPM` in
`main/ecu_sim_pid.h`. Use a value above 200 RPM for the EEPROM test.
The `ecu_sim_pids` table in `main/ecu_sim_pid.c` defines the initial
vehicle speed and the other PID payloads.

## Host verification

From this application's directory:

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -Imain -I../../components/carmon/include \
    -I../../components/platform/include \
    tests/test_pid.c main/ecu_sim_pid.c -o /tmp/test_ecu_sim_pid
/tmp/test_ecu_sim_pid
```

The test exercises all 21 PIDs, response service selection, payload lengths,
the logger's decoding offsets, malformed requests and output capacity checks.
It calls `ecu_sim_pid_response()` directly. The timed stop happens later
in `ecu_sim_process_request()`, so use the two-board test above to verify
the transition and the EEPROM write.
