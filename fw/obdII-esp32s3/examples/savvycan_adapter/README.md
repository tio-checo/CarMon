# SavvyCAN Wi-Fi adapter

A standalone application for passively monitoring one Classical CAN bus
with SavvyCAN. It receives standard and extended data frames and forwards
them using the binary GVRET protocol over **TCP port 23**. The default
bitrate is **500 kbit/s**. It sends neither frames nor ACKs onto the CAN bus.

## Shared code

The application directly compiles `board.c`, `can_twai.c`, `wifi.c` and
the new `components/communication/gvret.c` codec from the main project.
These files are shared, not copied. The adapter does not use RTL, the
CarMon master protocol, OBD/ISO-TP, EEPROM, RTC or SD.

A single task on CPU1 handles CAN. The shared backend remains in
`MODE_LISTEN_ALL_MESSAGES`: TWAI is listen-only and the TCAN330 S pin
remains asserted. Wi-Fi and the nonblocking TCP server run on CPU0.
D1 blinks with 500 ms on / 500 ms off.

## Build and configuration

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh
cd ~/projects/CarMon/fw/obdII-esp32s3/examples/savvycan_adapter
idf.py menuconfig
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

In the **SavvyCAN adapter** menu, select the Wi-Fi mode, SSID, password
and CAN bitrate. The password must contain 8 to 63 bytes; the default is
empty and must be filled in. Without a valid password, the application
reports an error and Wi-Fi does not start. The SSID must contain 1 to 32 bytes.

- **Access point** (default): connect the Mac to `CarMon-CAN`. The adapter's
  IP address is `192.168.4.1`. The Mac may report that the network has no
  Internet access.
- **Station**: enter the router/hotspot credentials. The adapter's assigned
  IP address is printed on the USB console. This mode uses the existing
  automatic reconnection logic.

Each application has its own `sdkconfig` and `build` directory. The password
is stored in the ignored local `sdkconfig` and in the firmware; do not publish
these files. NVS is not automatically erased on error, and the Wi-Fi driver
does not store another copy of the password there.

## Connecting SavvyCAN

1. Connect the Mac to the adapter's access point, or connect both devices
   to the same router when using Station mode.
2. In SavvyCAN, open **Connection → Open Connection Window**, add a
   **Network Connection (GVRET)** and enter the adapter's IP address.
   SavvyCAN automatically uses TCP port 23 for this connection.
3. The adapter reports one active listen-only bus. Frames start appearing
   when CAN traffic is received. A DBC file can be loaded on the Mac to
   decode the data.

Option labels may vary slightly between SavvyCAN versions. Only one TCP
client can be connected at a time. After a disconnect or Wi-Fi session
change, old data is not sent to the new client. The adapter continuously
drains CAN even when no client is connected.

## Scope of the first version

- Set the CAN bitrate through `menuconfig`: 125/250/500 kbit/s or 1 Mbit/s.
  GVRET configuration commands are consumed and ignored. Status queries
  always return the actual fixed bitrate and listen-only mode. Requests
  for normal mode or frame transmission never enable the transmitter.
- Supported queries cover time, CAN configuration, device information,
  keepalive, bus count, absent extended buses and lack of CAN FD support.
  Input can be split across arbitrary TCP reads. An incomplete command
  closes the TCP session after one second without further input.
- The software timestamp is captured in the RX ISR, in microseconds since
  startup. GVRET carries its low 32 bits, which wrap approximately every
  71.6 minutes. This is neither a hardware start-of-frame timestamp nor
  absolute UTC time. The logger's existing 16-bit millisecond `CMSGTS`
  timestamp is preserved.
- This example uses a 256-entry ISR queue and a 512-entry TCP queue.
  TCP writes are batched and handle partial sends. On overflow, complete
  new frames are dropped; the CAN task does not wait for the network.
  Frames lost during a previous connection are not replayed in a new
  session. Lossless capture is not guaranteed, especially during long
  outages or with a slow client.
- While a TCP client is connected, the USB console prints `RX`,
  `TWAI drops`, `TCP queue drops`, `RTR skipped`, `TX ignored` and
  `config ignored` every 10 seconds. RX/drop counters cover the time since
  startup; ignored-command counters cover the current TCP session.
- RTR frames are skipped and counted: the usual GVRET CAN record cannot
  distinguish them from data frames. CAN FD, active transmission, UDP
  discovery and SD logging are not implemented. Enter the IP address manually.

## Verification

First verify reception on the bench using an already working bus. The
passive adapter does not acknowledge frames, so a lone normal transmitter
may not successfully transmit with only this adapter connected. When testing
with the ECU simulator, include another active node, such as the OBD logger.
Their requests and responses, including multiframe exchanges, can then be
captured. Do not add another 120 Ω termination when tapping into an already
terminated vehicle bus.

Host test of the actual codec (run from this application's directory):

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I../../components/communication/include \
    -I../../components/platform/include \
    tests/test_gvret.c ../../components/communication/gvret.c \
    -o /tmp/test_carmon_gvret
/tmp/test_carmon_gvret
```

The test covers the SavvyCAN startup sequence, query replies, fragmented
input, ignored transmission/configuration commands, standard and extended
IDs, DLC 0 to 8 and timestamp wraparound. It does not replace on-board
verification or Wi-Fi throughput testing.

Protocol format:
[M2RET CommProtocol.txt](https://github.com/collin80/M2RET/blob/master/CommProtocol.txt)
and [SavvyCAN gvretserial.cpp](https://github.com/collin80/SavvyCAN/blob/QT6WIP/connections/gvretserial.cpp).
