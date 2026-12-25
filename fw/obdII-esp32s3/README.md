# CarMon pro ESP32-S3

Firmware pro OBD-II logger s modulem **ESP32-S3-WROOM-1-N16R8** (16 MB flash,
8 MB Octal PSRAM). Po zapnutí přejde logger do autonomního režimu. Čte PIDy
z ECU přes CAN, přijímá GPS a zapisuje časované záznamy na microSD. Přes Wi-Fi
lze používat TCP diagnostiku a volitelně odesílat uložené logy na server.

## Sestavení a nahrání

Projekt používá ESP-IDF 6.1.1. V novém terminálu na macOS aktivuj odpovídající
prostředí. Cestu k aktivačnímu skriptu a port uprav podle instalace.

```bash
source ~/.espressif/tools/activate_idf_v6.1.1.sh
cd ~/projects/CarMon/fw/obdII-esp32s3
idf.py --version
idf.py menuconfig
idf.py build
idf.py -p /dev/cu.usbmodem1301 flash monitor
```

Pro nový projekt se načte [sdkconfig.defaults](sdkconfig.defaults).
Existující `sdkconfig` má přednost. Při prvním sestavení může správce
komponent potřebovat síť pro stažení [cJSON](components/carmon/idf_component.yml).
USB Serial/JTAG slouží k nahrávání a sledování konzole. Monitor ukončíš
kombinací `Ctrl+]`.

V nabídce **CarMon network** nastav SSID a heslo primární sítě. Záložní síť
a HTTPS upload jsou volitelné. Bez platné konfigurace Wi-Fi může logger
pracovat lokálně. Hesla a token se ukládají do `sdkconfig` a jsou součástí
firmwaru. Soubory s přístupovými údaji nepublikuj.

## První spuštění

- Pro záznam potřebuješ kartu s [DLFS](components/storage/README.md)
  a platný systémový čas. **Formátování DLFS smaže obsah karty.**
- Chybějící EEPROM nebo RTC nezastaví autoscan. Logger umí použít výchozí
  parametry a získat čas z GPS nebo NTP. Bez dostupné karty zůstává
  diagnostika přístupná.
- Zelené blikání označuje čekání na ECU. Po první úspěšné odpovědi zhasne.
  [Přehled signalizace](components/rtl/README.md) vysvětluje také červené
  záblesky a žlutou indikaci regenerace DPF.

## TCP diagnostika

V USB konzoli zjisti IP adresu přidělenou přes DHCP. Připoj se z důvěryhodné
sítě na nakonfigurovaný port, například `nc 192.168.0.132 3333`. Server přijímá
jednoho klienta a příkazy přenáší bez šifrování a autentizace.

| Příkaz | Výsledek |
| --- | --- |
| `<PC00>` | Vypnutí CRC protokolu, potvrzení `<PA>` |
| `<Pd>` | Systémový čas v UTC včetně milisekund, i když ještě není platný |
| `<Pe01>` | Hodnota parametru periody autoscanu v EEPROM |
| `<Dt>` | Vstup do textového diagnostického menu přes TCP |

V menu použij `e` pro EEPROM, `r` pro RTC, `g` pro GPS a `1` pro SD kartu.
Klávesou `0` se vrátíš o úroveň výš nebo ukončíš diagnostiku. Pro běžný
provoz diagnostiku ukonči. Po dobu jejího běhu je část služeb včetně
pravidelného zápisu na SD pozastavená.

## Uspořádání firmwaru

[main/app_main.c](main/app_main.c) spouští na CPU1 úlohu `port_task()`.
Ta inicializuje desku, RTL, aplikaci a [síť](main/network.c). Mezi průchody
čeká 10 ms. Periodu dotazů na ECU řídí samostatný časovač autoscanu.

| Komponenta | Odpovědnost |
| --- | --- |
| [carmon](components/carmon/README.md) | Režimy loggeru, OBD autoscan a zpracování vzorků |
| [communication](components/communication/README.md) | ISO-TP, Wi-Fi, TCP, diagnostika, NTP a HTTPS |
| [devices](components/devices/README.md) | EEPROM, RTC, LCD, GPS a microSD |
| [platform](components/platform/README.md) | Inicializace desky, GPIO a ovladače ESP-IDF |
| [rtl](components/rtl/README.md) | Periodické přerušení, softwarové časovače a LED |
| [storage](components/storage/README.md) | Formát DLFS, zápis a čtení logů |

Kvůli vzájemným závislostem sestavuje [CMakeLists.txt](components/carmon/CMakeLists.txt)
všech šest adresářů jako jednu komponentu ESP-IDF.
[IMPORT_MANIFEST.json](IMPORT_MANIFEST.json) zachycuje původní import
z Mercurialu. Aktuální seznam zdrojů určuje CMake.

## Testy a samostatné aplikace

V kořeni firmwaru spusť `python3 tests/run_host_tests.py`. Testy potřebují
překladač C a lokální TCP sockety. Ověřují CRC, RTL včetně LED, Wi-Fi,
TCP protokol a inicializaci sítě. Náhrady API ESP-IDF neověřují časování
na desce ani fyzické periferie.

- [ECU simulátor](examples/ecu_simulator/README.md) pro test CAN a GPS na druhé desce.
- [SavvyCAN adaptér](examples/savvycan_adapter/README.md) pro pasivní sledování CAN.
- [Hardwarový test](examples/hardware_test/README.md) pro kontrolu periferií.
  **Test zápisu přepisuje obsah EEPROM.** Před použitím zálohuj konfiguraci.
