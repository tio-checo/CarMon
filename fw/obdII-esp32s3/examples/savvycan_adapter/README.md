# SavvyCAN Wi-Fi adapter

Samostatná aplikace pro pasivní sledování jedné sběrnice Classical CAN
pomocí SavvyCAN. Přijímá standardní i rozšířené datové rámce a předává je
binárním protokolem GVRET přes **TCP port 23**. Výchozí rychlost je
**500 kbit/s**. Do CAN sběrnice neposílá rámce ani ACK.

## Sdílený kód

Z hlavního projektu se přímo překládají `board.c`, `can_twai.c`, `wifi.c`
a nový kodek `components/communication/gvret.c`. Soubory se nekopírují.
Adaptér nepoužívá RTL, CarMon master protokol, OBD/ISO-TP, EEPROM, RTC ani SD.

CAN obsluhuje jediná úloha na CPU1. Sdílený backend zůstává v režimu
`MODE_LISTEN_ALL_MESSAGES`: TWAI je listen-only a TCAN330 má stále aktivní
pin S. Wi-Fi a neblokující TCP server běží na CPU0. D1 bliká 500 ms / 500 ms.

## Sestavení a konfigurace

```sh
source ~/.espressif/tools/activate_idf_v6.1.1.sh
cd ~/projects/CarMon/fw/obdII-esp32s3/examples/savvycan_adapter
idf.py menuconfig
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash monitor
```

V menu **SavvyCAN adapter** zvol režim Wi-Fi, SSID, heslo a rychlost CAN.
Heslo musí mít 8 až 63 bajtů; výchozí hodnota je prázdná a musí se doplnit.
Bez platného hesla se vypíše chyba a Wi-Fi se nespustí. SSID má 1 až 32 bajtů.

- **Access point** (výchozí): Mac připoj k síti `CarMon-CAN`, IP adaptéru je
  `192.168.4.1`. Mac může hlásit, že síť nemá přístup k internetu.
- **Station**: zadej údaje routeru/hotspotu. IP přidělená adaptéru se vypíše
  do USB konzole. Používá se existující automatické opakování připojení.

Každá aplikace má vlastní `sdkconfig` a `build`. Heslo je v ignorovaném
lokálním `sdkconfig` a ve firmwaru; tyto soubory nezveřejňuj. NVS se při
chybě automaticky nemaže a Wi-Fi ovladač do ní neukládá další kopii hesla.

## Připojení SavvyCAN

1. Připoj Mac k access pointu adaptéru, případně oba přístroje ke stejnému
   routeru v režimu Station.
2. V SavvyCAN otevři **Connection → Open Connection Window**, přidej
   připojení typu **Network Connection (GVRET)** a zadej IP adaptéru.
   SavvyCAN používá pro toto připojení TCP port 23 automaticky.
3. Adaptér ohlásí jednu aktivní listen-only sběrnici. Po příjmu CAN provozu
   se začnou zobrazovat rámce. DBC lze načíst a dekódovat na Macu.

Označení voleb se může mezi verzemi SavvyCAN mírně lišit. Připojen může být
jeden TCP klient. Po odpojení nebo změně Wi-Fi relace se stará data neposílají
novému klientovi. Adaptér průběžně odebírá CAN i bez připojeného klienta.

## Rozsah první verze

- Rychlost CAN se nastavuje přes `menuconfig`: 125/250/500 kbit/s nebo 1 Mbit/s.
  Příkazy GVRET měnící konfiguraci se spotřebují a ignorují. Dotaz na stav
  vždy vrací skutečnou pevnou rychlost a listen-only režim. Požadavek na
  normální režim ani odeslání rámce nikdy nezapne vysílač.
- Implementované dotazy: čas, konfigurace CAN, informace o zařízení,
  keepalive, počet sběrnic, informace o nepřítomných rozšířených sběrnicích
  a nepodporovaném CAN FD. Vstup může být rozdělen mezi libovolné TCP čtení.
  Nedokončený příkaz po sekundě bez vstupu ukončí TCP relaci.
- Časová značka je softwarově odebraná v RX ISR, v mikrosekundách od startu.
  GVRET přenáší spodních 32 bitů; přetečou přibližně po 71,6 minutách.
  Nejde o hardwarovou značku začátku rámce ani o absolutní UTC čas.
  Stávající 16bitový milisekundový `CMSGTS` pro logger zůstává zachován.
- ISR fronta má pro tento příklad 256 položek, fronta pro TCP 512.
  TCP zápisy se dávkují a obsluhují částečná odeslání. Při zahlcení se
  zahazují celé nové rámce; nečeká se v CAN úloze na síť. Ztráty předchozího
  připojení se nereprodukují v nové relaci. Ztrátově neomezený záznam není
  zaručen, zejména při dlouhém výpadku nebo pomalém klientovi.
- USB konzole při připojeném TCP klientovi každých 10 s vypisuje `RX`,
  `TWAI drops`, `TCP queue drops`, `RTR skipped`, `TX ignored` a
  `config ignored`. RX/drop statistiky jsou od startu, ignored od TCP relace.
- RTR se vynechávají a počítají: běžný GVRET CAN záznam je neumí odlišit od
  datových rámců. CAN FD, aktivní vysílání, UDP discovery a ukládání na SD
  zatím nejsou implementovány. IP se zadává ručně.

## Ověření

Nejdříve ověř příjem na stole na již fungující sběrnici. Protože je adaptér
pasivní, sám nepotvrzuje rámce; jediný normální vysílač s ním nemusí úspěšně
odeslat rámec. V sestavě se simulátorem použij i další aktivní uzel, například
OBD logger. Potom lze zachytit jejich požadavky a odpovědi včetně více rámců.
Při odbočení do již zakončené automobilové sběrnice nepřidávej další 120 Ω.

Hostitelský test skutečného kodeku (z adresáře této aplikace):

```sh
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I../../components/communication/include \
    -I../../components/platform/include \
    tests/test_gvret.c ../../components/communication/gvret.c \
    -o /tmp/test_carmon_gvret
/tmp/test_carmon_gvret
```

Test kontroluje startup SavvyCAN, odpovědi na dotazy, fragmentovaný vstup,
ignorování TX a konfigurace, standardní/rozšířené ID, DLC 0 až 8 a přetečení
časové značky. Nenahrazuje ověření na desce ani test propustnosti Wi-Fi.

Formát protokolu:
https://github.com/collin80/M2RET/blob/master/CommProtocol.txt
a https://github.com/collin80/SavvyCAN/blob/QT6WIP/connections/gvretserial.cpp
