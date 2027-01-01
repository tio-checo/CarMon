# CarMon a OBD

[carmon.c](carmon.c) řídí režimy loggeru a zpracovává vzorky.
[obd.c](obd.c) obsluhuje dotazy na ECU. Po startu je aktivní
`CM_MODE_AUTONOMOUS`. V tomto režimu používá CAN úloha `obd_autoscan_task()`
na CPU1. Mimo autonomní režim se interaktivní OBD a [analyzátor](can_snoop.c)
obsluhují z `port_task()`.

## Perioda a seznam PIDů

| Parametr EEPROM | Význam | Výchozí hodnota |
| --- | --- | --- |
| `01` | Perioda jednoho dotazu v ms, dva bajty od vyššího | `000A` (10 ms) |
| `02` | Počty PIDů ve třech skupinách a seznam PIDů | 9, 6 a 6 PIDů podle [carmon.h](include/carmon.h) |

Periodu načítá úloha jednou při startu. Po změně parametru `01` logger
restartuj. Při nedostupné nebo nulové periodě použije 10 ms. Každá expirace
`esp_timer` přidá jednu notifikaci. Při pomalé odpovědi se další dotazy
mohou spustit těsně po sobě. Celý seznam zabere více period.

## Od dotazu k záznamu

1. Logger vysílá na `0x7DF` při 500 kbit/s. Pro odpovědi přijímá standardní
   ID `0x7E8–0x7EF` (maska `0x7F8`). Vícerámcový přenos obsluhuje
   [ISO-TP](../communication/can_isotp.c).
2. Při ztrátě komunikace přepne CAN do pasivního příjmu. Po zachycení rámce
   `0x2C0–0x2CF` zopakuje stejný PID.
3. Po dokončení odpovědi uloží úloha vzorek s časem příjmu a příznakem
   platnosti času do fronty v PSRAM. Fronta pojme 256 vzorků. Při zaplnění
   nový vzorek zahodí, aby neblokovala další dotazy.
4. `cm_main_svc()` v `port_task()` vyprazdňuje frontu. `cm_obd_pid_callback()`
   aktualizuje údaje vozidla, indikaci DPF a předává data do [DLFS](../storage/README.md).
   Záznam nese čas příjmu i při zpoždění zápisu.

## Změna ID při běžícím autoscanu

Místní záznam potřebuje otevřený log v DLFS, platný čas a autonomní režim.
`device_id` potřebuje až [HTTPS upload](../communication/README.md#https-upload).

Před [nastavením ID přes TCP](../../README.md#id-karty-pro-https) nebo
interaktivní prací s CAN přepni logger příkazem `<LC02>` do asistovaného
režimu a počkej na `<LA>`. Při přechodu z autonomního režimu se dokončí
rozpracovaný dotaz, zpracují se zbývající vzorky a `cm_log_sync()` uloží
i neúplný sektor logu. Samotné `<Dt>` tento přechod neprovede.

Po úspěšném nastavení ID se logger restartuje v autonomním režimu.
Pokud změnu zrušíš, ukonči diagnostiku a pošli `<LC01>` pro obnovení
autoscanu.

[Hlavní README](../../README.md)
