# OBD ECU simulator

A standalone application for a second ESP32-S3 CarMon board. It simulates
one ECU and returns fixed values for all **21 PIDs** in the logger's known
extended autoscan configuration. This also covers all 21 PIDs in the
fallback `CM_AUTOSCAN_PIDG` list in `components/carmon/include/carmon.h`.
The simulated vehicle travels at 50 km/h with active DPF regeneration.
It also simulates a stationary GPS receiver over K-line, using UTC obtained
from an NTP server over Wi-Fi.

## Shared code

The build directly compiles these main-project sources:

- `components/platform/esp32s3/can_twai.c`: CAN controller, RX and TX;
- `components/platform/esp32s3/board.c`: GPIO and transceiver initialization;
- `components/communication/can_isotp.c`: synchronous ISO-TP transport;
- `components/communication/wifi.c`: station connection and reconnection;
- headers defining GPIO pins, CAN frames, OBD services and PID numbers.

Sources are shared, not copied. The simulator does not use `can_hal.c`,
`obd.c`, RTL, EEPROM, RTC or SD. Those peripherals are not required.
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
Each application has its own `build` and `sdkconfig`. Console output uses
internal USB Serial/JTAG.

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
even though OBD PID `0D` reports 50 km/h. GGA reports a valid fix, eight
satellites and 250 m altitude.
Coordinates can be changed through the `GPS_SIM_LATITUDE` and
`GPS_SIM_LONGITUDE` definitions.

After allowing the logger to receive data in normal operation, its TCP
diagnostic command `g` should report `Chsum errors: 0`, `GGA fix quality: 1`
and `HW clock synced: Yes` when RTC access succeeds. GPS reception pauses
while diagnostics are open. DLFS GPS logging requires autonomous mode and
at least one successfully logged OBD PID. The logger's existing GPS code
updates its hardware RTC, leaving its running system clock unchanged.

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
| `01` | `0C` | 2 | Engine speed, 1500 RPM |
| `01` | `0D` | 1 | Vehicle speed, 50 km/h |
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

All values are constant. No EEPROM configuration is needed on the simulator.
The logger still selects its own autoscan groups from EEPROM or its fallback
configuration. Arbitrary additional PIDs in a different EEPROM configuration
are not automatically supported.

## Checking DPF regeneration on the logger

PID `DD` sets the regeneration flag and reports 40% accumulation. The
logger refreshes the LCD on PID `AD`, so look for `R` in the first
column on the next `AD` after `DD`. The displayed temperature is EGT11
(550 degrees Celsius).

The logger's green LED follows EGT12 (600 degrees Celsius) from PID
`78`, independently of the regeneration flag. From a cold start, the
first four readings leave the LED off, then make it blink slowly, blink
quickly and finally stay on. The simulator holds these values constant
and does not simulate the end of regeneration.

## Example exchanges

RPM:

```text
7DF  [8]  02 01 0C 00 00 00 00 00
7E8  [8]  04 41 0C 17 70 00 00 00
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

Startup prints `Ready: CAN 500 kbit/s, RPM=1500`. Each supported request
produces an `RX` log, followed by a `TX` log on successful completion.
Errors are printed on the USB console. Active-low heartbeat LED D1 (GPIO9)
blinks for 500 ms on / 500 ms off using an independent ESP timer.

Only `ecu_sim_task()` owns CAN on CPU1. There is no automatic retry after
an ISO-TP error; the backend preserves pending TX storage according to its
existing API. Automatic bus-off recovery is not implemented. After each
one-second OBD receive timeout, the simulator sends standard CAN ID `2C0`
with eight zero bytes. This triggers the logger's CAN activity detection
on IDs `2C0`-`2CF` and lets autonomous autoscan retry its pending PID.

Change `ECU_SIM_RPM` in `main/ecu_sim_pid.h` to select a different engine
speed (integer range 0 to 16383 RPM). Other fixed values and lengths are
in the `ecu_sim_pids` table in `main/ecu_sim_pid.c`.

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
On-board CAN/ISO-TP testing with the logger is still required.
