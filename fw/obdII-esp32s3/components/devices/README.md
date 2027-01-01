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

### LCD terminál a čidlo okolního osvětlení (ALS)

Napájení terminálu se zapíná při provozu na sběrnici CAN. Když autoscan
pasivně čeká na ECU, stačí k povolení obsluhy LCD a ALS standardní datový
rámec s ID `0x2C0–0x2CF`. Displej tak může fungovat ještě před první
odpovědí ECU.

Každý takový probouzecí rámec i každé úspěšné načtení PIDu obnoví
třísekundový časovač v [obd.c](../carmon/obd.c). Po uplynutí této doby
bez dalšího rámce nebo úspěšného čtení PIDu vrátí `obd_can_active()`
hodnotu `FALSE` a [port_task()](../../main/app_main.c) přestane volat
[lcdterm_svc()](lcd_term.c). Obsluha se pozastaví také při zastavení
autoscanu a po dobu diagnostického režimu.

První aktualizace proběhne nejdříve dvě sekundy po inicializaci ovladače.
Při aktivní obsluze čte logger přibližně jednou za sekundu hodnotu
z MAX44009 a posílá terminálu obsah displeje spolu s vypočteným jasem
podsvícení.

## GPS a microSD

[gps.c](gps.c) zpracovává věty NMEA včetně RMC a GGA.
[UART1](../platform/esp32s3/gps_uart.c) přijímá přes rozhraní K-line
na GPIO18 rychlostí 9600 Bd. Příjem a chyby kontrolního součtu lze
zkontrolovat klávesou `g` v diagnostice.

[sd.c](sd.c) implementuje `carmon_media_*` pro [DLFS](../storage/README.md).
Používá čtyřbitové SDMMC. CLK je na GPIO14, CMD na GPIO21 a datové vodiče
D0 až D3 postupně na GPIO13, GPIO12, GPIO48 a GPIO47.

Identifikátor `device_id` pro HTTPS je uložený v superbloku každé karty.
Před výměnou logger vypni. Po zapnutí načte ID vložené karty, takže můžeš
střídat karty bez změny firmwaru. Aktuální hodnotu zjistíš přes TCP
volbou `<Dt>` → `1` → `1`. Chybějící ID samo o sobě nevyvolá červenou
signalizaci chyby SD. Viz [nastavení ID karty](../../README.md#id-karty-pro-https).

## Signalizace LED

Úloha [hb_task()](heartbeat.c) na CPU1 každých 10 ms vyhodnotí stav LED
podle monotónního času. Režim a barvu nastavuje [hb_mode()](include/heartbeat.h).
Opakované nastavení stejného režimu a časování zachová fázi blikání.

D1 na desce (GPIO9, aktivní v nule) sleduje běžný stav heartbeat.
Chybové záblesky se zobrazují pouze na vnější dvoubarevné LED
(GPIO10 zelená, GPIO11 červená).

Při bezchybném startu se ihned použije běžná indikace. Zelená bliká při
čekání na ECU a zhasne po úspěšném načtení PIDu. Žlutá vzniká současným
rozsvícením obou barev a indikuje možnou regeneraci DPF podle teploty
výfukových plynů.

Při chybě během startu má prvních devět sekund přednost červená.
Třísekundová sekvence se třikrát opakuje. Každý záblesk trvá 100 ms.

| Část sekvence | Červené záblesky | Chyba |
| --- | --- | --- |
| 1. sekunda | 1 | SD karta |
| 2. sekunda | 2 | EEPROM |
| 3. sekunda | 3 | RTC |

Při souběhu chyb se zobrazí všechny příslušné skupiny. V čase vyhrazeném
pro zařízení bez chyby zůstane LED zhasnutá. Pokud nová chyba SD vznikne
až za provozu, signalizuje ji jeden červený záblesk každé tři sekundy
po dobu až deseti minut. Mezi záblesky pokračuje běžná indikace.

[Hlavní README](../../README.md)
