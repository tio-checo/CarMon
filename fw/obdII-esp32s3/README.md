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
je volitelná. Pro [odesílání logů](components/communication/README.md#https-upload)
zapni **Upload CSV logs over HTTPS**. Vyplň obě HTTPS adresy
(`upload.php`, `progress.php`) a společný token. Hesla a token se ukládají
do `sdkconfig` a jsou součástí firmwaru. Soubory s přístupovými údaji
nepublikuj.

Nastavení [ID karty](#id-karty-pro-https) se přesunulo z `menuconfig`
do TCP diagnostiky. Bez Wi-Fi nebo platného `device_id` může logger dál
zapisovat lokálně.

## První spuštění

- Pro záznam potřebuješ kartu s [DLFS](components/storage/README.md)
  a platný systémový čas. **Formátování DLFS smaže obsah karty.**
- Chybějící EEPROM nebo RTC nezastaví autoscan. Logger umí použít výchozí
  parametry a získat čas z GPS nebo NTP. Bez dostupné karty zůstává
  diagnostika přístupná.
- Zelené blikání označuje čekání na ECU. Po první úspěšné odpovědi zhasne.
  [Přehled signalizace](components/devices/README.md#signalizace-led) vysvětluje také červené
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
| `<LC02>` | Přechod do asistovaného režimu a dokončení zápisu logu |
| `<LC01>` | Návrat do autonomního režimu |
| `<Dt>` | Vstup do textového diagnostického menu přes TCP |

V menu použij `e` pro EEPROM, `r` pro RTC, `g` pro GPS a `1` pro SD kartu.
Klávesou `0` se vrátíš o úroveň výš nebo ukončíš diagnostiku. Pro běžný
provoz diagnostiku ukonči. Po dobu jejího běhu je část služeb včetně
pravidelného zápisu na SD a přípravy dávek pro upload pozastavená.

## ID karty pro HTTPS

Logger ukládá `device_id` do superbloku DLFS na microSD. Server rozlišuje
logy podle ID karty a čísla I-nodu.

- **Karta s logy na serveru** má používat původní ID. Pokud už máš logy
  v `data/rav4-sd7/`, zadej přesně `rav4-sd7`. Kartu kvůli tomu neformátuj.
- **Nové nebo přeformátované kartě** přiděl dosud nepoužité ID, například
  `rav4-sd8`.

1. Přes TCP pošli `<LC02>` a počkej na `<LA>`. Logger zastaví autoscan
   a uloží i poslední rozpracovaný sektor.
2. Pošli `<Dt>`, zvol `1` pro SD kartu a znovu `1` pro stav média.
   Zkontroluj řádek `Device ID`. Pokud ID souhlasí, přejdi rovnou
   k ukončení diagnostiky.
3. Pro nastavení zvol v nabídce SD karty `5`. Zadej samotné ID bez uvozovek
   a stiskni Enter. Pro zrušení napiš samotnou pomlčku `-` a stiskni Enter.
   Volba `9` zobrazí výzvu k [formátování karty](components/storage/README.md#formátování-karty).
   Samotný Enter akci zruší. **Zadáním `FORMAT` a stisknutím Enter
   smažeš všechny logy na kartě i její ID.**
4. Po hlášce `Device ID saved. Restarting...` se TCP spojení ukončí.
   Logger po restartu sám přejde do autonomního režimu. Při zapnutém
   uploadu ověř v USB konzoli například `log_upload: Device ID: rav4-sd7`.

Pokud jsi ID neměnil, z nabídky SD karty se vrať pomocí `0`, dalším `0`
ukonči diagnostiku a pošli `<LC01>` pro obnovení autoscanu.

Karty vyměňuj při vypnutém loggeru. Při příštím startu si logger přečte
ID vložené karty. Firmware kvůli výměně nemusíš překládat ani nahrávat.
Viz také [pravidla pro ID](components/storage/README.md#identifikátor-karty)
a [kontrolu uploadu](components/communication/README.md#kontrola-uploadu).

## Uspořádání firmwaru

[app_main()](main/app_main.c) spustí na CPU1 úlohu `port_task()`.
Ta inicializuje desku, aplikaci, [LED](components/devices/README.md#signalizace-led)
a [síť](main/network.c). Mezi průchody smyčkou čeká 10 ms. Doba zpracování
jednotlivých služeb se k této prodlevě přičítá.

| Úloha | Práce |
| --- | --- |
| `port_task()` | Zpracování příkazů, režimy loggeru, GPS, LCD a přístup k DLFS |
| `tcp_task()` | Obsluha socketů na CPU0 a přenos bajtů přes dvě neblokující FIFO |
| `log_upload_task()` | Dotazy na potvrzenou pozici a odesílání CSV dávek přes HTTPS na CPU0 |
| `obd_autoscan_task()` | V autonomním režimu čte PIDy a předává vzorky do fronty |
| `hb_task()` | Řídí D1 a vnější dvoubarevnou LED |

Periodu autoscanu určuje samostatný časovač `esp_timer`. Každá jeho expirace
přidá jednu notifikaci úloze autoscanu. Pro kontrolu časových limitů používají
služby [pomocné funkce](components/platform/include/helpers.h) založené na
`esp_timer_get_time()`.

| Komponenta | Odpovědnost |
| --- | --- |
| [carmon](components/carmon/README.md) | Režimy loggeru, OBD autoscan a zpracování vzorků |
| [communication](components/communication/README.md) | ISO-TP, Wi-Fi, TCP, diagnostika, NTP a HTTPS |
| [devices](components/devices/README.md) | LED, EEPROM, RTC, LCD, GPS a microSD |
| [platform](components/platform/README.md) | Inicializace desky, GPIO a ovladače ESP-IDF |
| [storage](components/storage/README.md) | Formát DLFS, zápis a čtení logů |

Kvůli vzájemným závislostem sestavuje [CMakeLists.txt](components/carmon/CMakeLists.txt)
všech pět adresářů jako jednu komponentu ESP-IDF.
[IMPORT_MANIFEST.json](IMPORT_MANIFEST.json) zachycuje původní import
z Mercurialu. Aktuální seznam zdrojů určuje CMake.

## Testy a samostatné aplikace

V kořeni firmwaru spusť `python3 tests/run_host_tests.py`. Testy potřebují
překladač C a lokální TCP sockety. Ověřují CRC, časování signalizace LED, Wi-Fi,
TCP protokol a inicializaci sítě. Náhrady API ESP-IDF neověřují časování
na desce ani fyzické periferie.

- [ECU simulátor](examples/ecu_simulator/README.md) pro test CAN a GPS na druhé desce.
- [SavvyCAN adaptér](examples/savvycan_adapter/README.md) pro pasivní sledování CAN.
- [Hardwarový test](examples/hardware_test/README.md) pro kontrolu periferií.
  **Test zápisu přepisuje obsah EEPROM.** Před použitím zálohuj konfiguraci.
