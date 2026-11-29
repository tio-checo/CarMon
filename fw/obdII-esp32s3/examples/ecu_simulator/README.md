# OBD ECU simulator

Samostatná aplikace pro druhou desku CarMon s ESP32-S3. První verze simuluje
jednu ECU a odpovídá na požadavek na aktuální otáčky motoru (služba `01`,
PID `0C`). Vrací pevnou hodnotu **1500 ot/min**.

## Sdílený kód

Sestavení přímo používá následující soubory hlavního projektu:

- `components/platform/esp32s3/can_twai.c`: řadič, příjem a odesílání CAN;
- `components/platform/esp32s3/board.c`: nastavení GPIO a transceiveru;
- hlavičky s definicemi pinů, CAN rámce a OBD PID.

Soubory se nekopírují. Aplikace nepoužívá `can_hal.c`, `obd.c`, RTL,
Wi-Fi, EEPROM, RTC ani SD kartu. Jejich přítomnost není potřebná.

## Sestavení a nahrání

V prostředí ESP-IDF 6.1.1:

```sh
cd ~/projects/CarMon/fw/obdII-esp32s3/examples/ecu_simulator
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

Nahraď `/dev/cu.usbmodemXXXX` portem **druhé desky**. Každá aplikace má
vlastní `build` a `sdkconfig`. Výpisy používají interní USB Serial/JTAG.

## Propojení a první test

Propoj CAN H, CAN L a GND obou desek. Na obou koncích sběrnice použij
zakončení 120 ohmů; započítej i případné již osazené odpory. Obě desky
musí používat 500 kbit/s. Tester musí být v normálním režimu, aby
potvrzoval rámce simulátoru; loopback ani listen-only k tomuto testu neslouží.

Používá se standardní 11bitové adresování:

| Směr | CAN ID | DLC | Data |
|---|---|---|---|
| Požadavek | `7DF` nebo `7E0` | 8 | `02 01 0C 00 00 00 00 00` |
| Odpověď | `7E8` | 8 | `04 41 0C 17 70 00 00 00` |

Hodnota `0x1770 / 4` odpovídá 1500 ot/min. Požadavek může mít DLC 3 až 8;
obsah výplňových bajtů se ignoruje. Rozšířené identifikátory, RTR,
jiné služby nebo PID a vícerámcové požadavky se ignorují. Ani seznam
podporovaných PID zatím není implementovaný, proto pro první test
použij přímý požadavek na PID `0C`.

Při startu se vypíše `Ready: CAN 500 kbit/s, RPM=1500`. Pro každý podporovaný
požadavek následuje výpis `RX` a po úspěšném odeslání výpis `TX`.
Chyby příjmu a odesílání se vypisují do USB konzole.

Po úspěšné inicializaci CAN bliká heartbeat LED D1 (GPIO9, aktivní v nule):
500 ms svítí a 500 ms je zhasnutá. Blikání řídí samostatný ESP časovač,
takže pokračuje i při čekání na CAN rámce. Ostatní LED zůstávají zhasnuté.

## Další úpravy

Otáčky lze změnit konstantou `ECU_SIM_RPM` v `main/ecu_sim.c`; platný rozsah
této celočíselné varianty je 0 až 16383 ot/min. Příjem a sestavení odpovědi
jsou soustředěné ve funkci `ecu_sim_process_request()`. Přidáním dalších
služeb/PID lze postupně rozšířit chování ECU. Vícerámcové odpovědi vyžadují
doplnění ISO-TP včetně Flow Control.

CAN obsluhuje jediná úloha na CPU1. Po chybě odeslání se stejná odpověď
automaticky neopakuje; backend zachovává bezpečnou životnost rozpracovaného
přenosu podle svého stávajícího API. Automatická obnova po bus-off
zatím není implementovaná.
