# Platforma ESP32-S3

[board.c](esp32s3/board.c) připravuje desku. [app.c](esp32s3/app.c)
inicializuje sběrnice, periferie a aplikační služby v úloze `port_task()`.

| Funkce | GPIO |
| --- | --- |
| D1, aktivní v nule | 9 |
| Zelená a červená LED, aktivní v jedničce | 10 a 11 |
| TCAN330 RX, TX, S, SHDN | 38, 39, 40, 41 |
| I²C SDA, SCL | 2, 1 |

Definice jsou v [carmon_platform.h](include/carmon_platform.h).
Zapojení UART1 a SDMMC je v [popisu periferií](../devices/README.md).

## I²C a inicializace

[i2c_hal.c](i2c_hal.c) vytváří sběrnici `I2C_NUM_0` s externími pull-up
rezistory. Jednotlivé ovladače používají přímo synchronní API ESP-IDF
z kontextu úlohy. Selhání inicializace sběrnice ukončí inicializaci aplikace.
Chyby jednotlivých zařízení EEPROM a RTC nastaví `CM_ERR_EEPROM` nebo
`CM_ERR_RTC` a inicializace pokračuje.

[pic_core.c](pic_core.c) obsluhuje mimo jiné systémový čas a parametry EEPROM.
Přímé příkazy `Pi` a `PI` pro přístup na I²C nejsou podporované.
[utils.c](utils.c) počítá CRC softwarově.

## Inicializace uploadu

V [`port_task()`](../../main/app_main.c) proběhne `carmon_app_init()`
před [`network_init()`](../../main/network.c). Díky tomu už při volání
`log_upload_init()` zná [DLFS](../storage/README.md#identifikátor-karty)
výsledek načtení superbloku. Při povoleném uploadu si `log_upload_init()`
zkopíruje platné `device_id` ještě před spuštěním HTTPS úlohy na CPU0.
Přístup ke kartě zůstává v `port_task()` na CPU1.

Pokud `dlfs_get_device_id()` vrátí `NULL`, inicializace uploadu skončí
s `ESP_OK` bez vytvoření úlohy. Wi-Fi a TCP diagnostika se dál spustí,
takže lze [nastavit ID](../../README.md#id-karty-pro-https) i na kartě,
která ho dosud nemá.

## Časování

V [helpers.h](include/helpers.h) ukládá `esp_timer_set()` okamžik expirace
jako `int64_t` v mikrosekundách od startu. `esp_timer_expired()` jej porovnává
s monotónním časem a `esp_timer_remaining()` vrací zbývající čas, po expiraci
nulu. Jde o pomocné funkce projektu. Nevyžadují periodické přerušení.

## CAN

[can_twai.c](esp32s3/can_twai.c) obsluhuje řadič TWAI. Přijímací callback
ukládá do fronty rámce s časem příjmu v mikrosekundách. Při vysílání čeká volající na binární semafor
od callbacku dokončení přenosu. Ovladač řeší také timeout vysílání
a stav BUS_OFF. Přístup k řadiči musí volající koordinovat podle režimu
loggeru.

[can_hal.c](can_hal.c) obsahuje rozhraní pro interaktivní CAN a OBD.
[Časová analýza](../carmon/can_snoop.c) počítá rozestupy z časů příjmu
zpracovaných rámců. Při přeplnění fronty mohou některé rámce chybět.
Autonomní autoscan používá [ISO-TP](../communication/can_isotp.c).

[Hlavní README](../../README.md)
