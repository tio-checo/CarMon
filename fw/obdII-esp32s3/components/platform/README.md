# Platforma ESP32-S3

[board.c](esp32s3/board.c) připravuje desku. [app.c](esp32s3/app.c)
inicializuje sběrnice, periferie a aplikační služby před spuštěním
periodického přerušení RTL.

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

## CAN

[can_twai.c](esp32s3/can_twai.c) obsluhuje řadič TWAI. Přijímací callback
předává rámce do fronty. Při vysílání čeká volající na binární semafor
od callbacku dokončení přenosu. Ovladač řeší také timeout vysílání
a stav BUS_OFF. Přístup k řadiči musí volající koordinovat podle režimu
loggeru.

[can_hal.c](can_hal.c) obsahuje rozhraní pro interaktivní CAN a OBD.
Autonomní autoscan používá [ISO-TP](../communication/can_isotp.c).

[Hlavní README](../../README.md)
