# Komunikace

## Wi-Fi a TCP

[network.c](../../main/network.c) načte nastavení z nabídky **CarMon network**.
[wifi.c](wifi.c) zkouší nejprve primární síť, při neúspěchu záložní.
Prázdné záložní SSID druhou síť vypne. SSID má mít 1–32 bajtů a heslo
8–63 bajtů. Na přidělení adresy přes DHCP se čeká nejvýše 30 sekund.
[ntp.c](ntp.c) umožňuje inicializovat dosud neplatný systémový čas přes síť.

[tcp.c](tcp.c) obsluhuje jednoho klienta na portu 3333 (výchozí hodnota).
Příjem a vysílání oddělují od [master_comm.c](master_comm.c) dvě FIFO.
Nové spojení začíná s vypnutým CRC a bez rozpracovaných rámců minulé relace.
Odpovědi jsou ohraničené znaky `<` a `>` bez konce řádku.

Příkaz `<Dt>` přepne spojení do [diagnostického menu](mon.c).
`port_task()` dál volá `mcom_svc()`, `pcore_svc()` a `ntp_svc()`.
Během diagnostiky vynechává mimo jiné obsluhu GPS, LCD a běžné čtení
a zápis DLFS. Samostatnou úlohu autoscanu tento test nezastavuje.

## Odesílání logů přes HTTPS

1. Na serveru zkopíruj [tokens.example.php](../../../../www/carmon/tokens.example.php)
   do `data/tokens.php` a nahraď zástupné hodnoty. Ověř, že webový server
   blokuje přímý přístup k adresáři `data/`.
2. V `menuconfig` zapni **CarMon network → Upload CSV logs over HTTPS**.
   Nastav úplné HTTPS adresy [upload.php](../../../../www/carmon/upload.php)
   a [progress.php](../../../../www/carmon/progress.php), společný token
   pro oba požadavky a identifikátor zařízení.
3. **Po výměně nebo přeformátování karty použij nový identifikátor zařízení.**
   Server rozlišuje logy podle dvojice identifikátor zařízení a číslo I-nodu.
   Po formátování se čísla I-nodů opakují.

[log_upload.c](log_upload.c) čeká na Wi-Fi a nastavení hodin. Od serveru
získá poslední I-node, potvrzený bajtový posun v CSV a číslo další dávky.
Pokud server zatím žádný log nemá, začne číst od I-nodu 0.

[log_upload_dlfs.c](log_upload_dlfs.c) v `port_task()` čte po nejvýše
20 sektorech a skládá celé CSV řádky přes hranice sektorů. Dva binární
semafory předávají jeden 32KiB buffer v PSRAM mezi čtečkou a HTTPS úlohou.
`port_task()` na dokončení HTTPS nečeká. Neúspěšný přenos se opakuje se
stejnou dávkou. Po úspěchu si úloha znovu vyžádá potvrzenou pozici.
Po dočtení logu pokračuje dalším I-nodem.

Seznam a obsah logů poskytují [list.php](../../../../www/carmon/list.php)
a [download.php](../../../../www/carmon/download.php).

## CAN

[can_isotp.c](can_isotp.c) zajišťuje synchronní přenos ISO-TP včetně
vícerámcových zpráv a Flow Control. Sdílí jej logger a ECU simulátor.
[gvret.c](gvret.c) slouží samostatnému adaptéru pro SavvyCAN.

[Hlavní README](../../README.md)
