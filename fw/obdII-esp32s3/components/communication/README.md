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
Během diagnostiky vynechává mimo jiné obsluhu GPS, LCD, pravidelný zápis
na kartu a přípravu nových dávek pro HTTPS. Samotný vstup do diagnostiky
autoscan nezastaví. Před [změnou ID karty](../../README.md#id-karty-pro-https)
proto pošli `<LC02>` a počkej na `<LA>`.

## HTTPS upload

1. Na serveru zkopíruj [tokens.example.php](../../../../www/carmon/tokens.example.php)
   do `data/tokens.php` a nahraď zástupné hodnoty. Ověř, že webový server
   blokuje přímý přístup k adresáři `data/`.
2. V `menuconfig` zapni **CarMon network → Upload CSV logs over HTTPS**.
   Nastav úplné HTTPS adresy [upload.php](../../../../www/carmon/upload.php)
   a [progress.php](../../../../www/carmon/progress.php). Token ve firmwaru
   musí odpovídat oběma konstantám `UPLOAD_TOKEN` a `PROGRESS_TOKEN`.
3. V [nabídce SD karty](../storage/README.md#diagnostika) ověř nebo nastav
   `device_id`. Logger ho při startu převezme z DLFS. Pokud platné ID chybí,
   vypíše `SD card device ID unavailable, upload disabled` a úlohu pro
   odesílání logů nespustí. TCP diagnostika zůstane dostupná.

Po připojení k Wi-Fi a nastavení hodin posílá [log_upload.c](log_upload.c)
stejné ID v hlavičce `X-Device-ID` při čtení pozice (`GET progress.php`)
i při odesílání dávek (`POST upload.php`). Pokud se pole `device` v odpovědi
na GET liší, logger vrácenou pozici odmítne.

Server určí relaci podle `device_id` a čísla I-nodu. Pro každou novou
relaci přidělí pořadové číslo. První dávku uloží například do
`data/rav4-sd7/obd-001-20270101085812/00000001.csv`.
Pro známé ID vrátí poslední relaci, číslo I-nodu, potvrzený bajtový posun
a číslo příští dávky. U nového ID začne logger od I-nodu 0 a posunu 0.
Změnou ID na kartě s daty tak můžeš stejné logy odeslat znovu do jiné složky.

[log_upload_dlfs.c](log_upload_dlfs.c) v `port_task()` čte po nejvýše
20 sektorech a skládá celé CSV řádky přes hranice sektorů. Dva binární
semafory předávají jeden 32KiB buffer v PSRAM mezi čtečkou a HTTPS úlohou.
`port_task()` na dokončení HTTPS nečeká. Neúspěšný přenos se opakuje se
stejnou dávkou. Po úspěchu si úloha znovu vyžádá potvrzenou pozici.
Po dočtení logu pokračuje dalším I-nodem.

### Kontrola uploadu

Po restartu zkontroluj v USB konzoli `log_upload: Device ID: rav4-sd7`
a `Progress: ESP_OK, HTTP=200`. Při odesílání znamená `HTTP=201` uložení
nové dávky a `HTTP=200` potvrzení už uložené shodné dávky.

Pro kontrolu na serveru nastav v shellu `PROGRESS_URL` na úplnou HTTPS
adresu `progress.php` a `PROGRESS_TOKEN` na jeho token. V příkazu použij
ID z USB konzole. Dotaz zopakuj po odeslání nové dávky.

```bash
printf 'Authorization: Bearer %s\n' "$PROGRESS_TOKEN" |
    curl -fsS -H @- -H 'X-Device-ID: rav4-sd7' "$PROGRESS_URL"
```

Ve stejné relaci vzrostou hodnoty `offset` a `next_batch`. Při přechodu
na další log se změní `session`. Samotné pole `device` jen opakuje ID
z dotazu. Dokud server žádnou relaci nezná, je `session` rovna `null`.

Uložené dávky ověříš přes [list.php](../../../../www/carmon/list.php)
s parametrem `?device=rav4-sd7` a tokenem `LIST_TOKEN`. Celé CSV poskytuje
[download.php](../../../../www/carmon/download.php) s parametry `device`
a `session` a tokenem `DOWNLOAD_TOKEN`.

## CAN

[can_isotp.c](can_isotp.c) zajišťuje synchronní přenos ISO-TP včetně
vícerámcových zpráv a Flow Control. Sdílí jej logger a ECU simulátor.
[gvret.c](gvret.c) slouží samostatnému adaptéru pro SavvyCAN.

[Hlavní README](../../README.md)
