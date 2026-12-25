# Periferie loggeru

## I²C

Po inicializaci [společné sběrnice](../platform/i2c_hal.c) získá každý ovladač
její handle pomocí `i2c_master_get_bus_handle()`. Transakce jsou synchronní.
Rychlost se nastavuje pro každé zařízení zvlášť.

| Zařízení | 7bitová adresa | SCL | Ovladač |
| --- | --- | --- | --- |
| M24C02 | `0x54` | 100 kHz | [ee24.c](ee24.c) |
| PCF8563 | `0x51` | 100 kHz | [pcf8563.c](pcf8563.c) |
| LCD terminál | `0x31` | 10 kHz | [lcd_term.c](lcd_term.c) |
| MAX44009 | `0x4A` | 100 kHz | [lcd_term.c](lcd_term.c) |

EEPROM uchovává parametry a provozní stav se samostatnými CRC. Při startu
se obsah načte do RAM. Při nedostupné EEPROM používá autoscan výchozí
parametry. Diagnostické menu `<Dt>` umožňuje zobrazit EEPROM klávesou `e`
a registry RTC klávesou `r`.

PCF8563 poskytuje při startu čas v UTC. Neplatný čas sám o sobě nevyvolá
`CM_ERR_RTC`. Pokud hodiny ještě nejsou nastavené, lze použít GPS nebo NTP.

LCD přijímá framebuffer s jasem podle osvětlení měřeného MAX44009.
`port_task()` volá `lcdterm_svc()` pouze při dostupné ECU. Po výpadku ECU
nebo zastavení autoscanu se aktualizace pozastaví.

## GPS a microSD

[gps.c](gps.c) zpracovává věty NMEA včetně RMC a GGA.
[UART1](../platform/esp32s3/gps_uart.c) přijímá přes rozhraní K-line
na GPIO18 rychlostí 9600 Bd. Příjem a chyby kontrolního součtu lze
zkontrolovat klávesou `g` v diagnostice.

[sd.c](sd.c) implementuje `carmon_media_*` pro [DLFS](../storage/README.md).
Používá čtyřbitové SDMMC. CLK je na GPIO14, CMD na GPIO21 a datové vodiče
D0 až D3 postupně na GPIO13, GPIO12, GPIO48 a GPIO47.

[Hlavní README](../../README.md)
