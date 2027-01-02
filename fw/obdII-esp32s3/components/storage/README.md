# Logy na kartě microSD

[dlfs.c](dlfs.c) používá vlastní formát DLFS nad 512bajtovými sektory.
K médiu přistupuje přes [carmon_media.h](../platform/include/carmon_media.h)
a [ovladač SDMMC](../devices/sd.c). Logy se na kartě neukládají jako
soubory ve FAT. Pro export CSV na počítači slouží
[dlfsdump](../../../../sw/app/dlfs/Makefile).

## Identifikátor karty

Hodnota `device_id` určuje cílový adresář pro
[HTTPS upload](../communication/README.md#https-upload).
Ukládá se do [superbloku DLFS](include/dlfs.h) v sektoru 2048. Má 1 až 64
znaků ASCII. Prvním znakem musí být písmeno nebo číslice, na dalších
pozicích jsou povolené také `-` a `_`. Příkladem je `rav4-sd7`.

- **Používaná karta** si ID uchovává i po přenesení do jiného loggeru.
  Pokud už má logy na serveru, při prvním nastavení použij přesně název
  dosavadního adresáře. Pro doplnění ID není potřeba kartu formátovat.
- **Nová nebo přeformátovaná karta** potřebuje vlastní, dosud nepoužité ID.
  `dlfs_format()` vytvoří superblok s prázdným ID. Čísla I-nodů začínají
  znovu od nuly, takže staré ID by mohlo navázat na pozici jiného logu.

Při připojení karty DLFS ověří značku `DFSS`, verzi 1, CRC a formát ID.
`dlfs_get_device_id()` vrací ověřený řetězec z RAM, jinak `NULL`.
Chybějící ID samo o sobě nebrání místnímu záznamu na funkční kartu DLFS.

## Zápis a čtení

Každý log začíná I-nodem. Následující datové sektory (D-nody) nesou každý
až 506 bajtů dat. CSV řádek může pokračovat v dalším sektoru. Časová
značka má tvar `YYYYMMDDhhmmssmmm` v UTC.

Logger zapisuje v autonomním režimu s dostupnou kartou a platným časem.
Vzorky OBD přijaté před nastavením hodin se zpětně nedoplňují.
Záznam GPS se ukládá až po zahájení záznamu OBD.

- Vyrovnávací paměť v PSRAM pojme 32 sektorů. `port_task()` volá
  `dlfs_flush_ul_svc()` před čtením dat pro [HTTPS upload](../communication/README.md).
- Diagnostické čtení má vlastní deskriptor a buffer. Výpis logů nebo tabulky
  I-nodů tak nepřepíše rozpracovaný sektor zapisovače.
- Při opuštění autonomního režimu se přes `dlfs_sync()` uloží i poslední
  neúplný sektor. Náhlá ztráta napájení může způsobit ztrátu neuložených
  dat a neúplný poslední řádek.

## Diagnostika

Před změnou ID nebo formátováním pošli přes TCP `<LC02>` a počkej na
potvrzení `<LA>`.
Pak zadej `<Dt>` a zvol `1` pro nabídku SD karty.

| Klávesa | Operace |
| --- | --- |
| `1` | Informace o médiu a aktuální `Device ID` |
| `2` | Seznam logů |
| `3` | Tabulka I-nodů |
| `4` | Statistiky I/O |
| `5` | Nastavení `device_id` a restart po úspěšném zápisu |
| `C` | Vynulování statistik |
| `9` | Výzva k potvrzení formátování karty |
| `0` | Návrat do hlavního menu |

Volba `5` zobrazí současnou hodnotu a vyzve k zadání nové. Pokud ID chybí,
uvidíš `Device ID: (not set or unavailable)`. Nové ID potvrď Enterem.
Samotná pomlčka a Enter zadání zruší. Při chybě se vrátíš do nabídky SD karty.

`dlfs_set_device_id()` před zápisem vyžaduje prázdný sektor 0 a platný
superblok. U starší karty s prázdným sektorem 2048 ověří značku `DFSI`
a CRC prvního I-nodu v sektoru 4096. Za prázdný se považuje sektor
vyplněný výhradně `0x00` nebo výhradně `0xFF`. Při hlášce
`Write refused.` nejprve ověř rozložení karty a zálohuj data.

## Formátování karty

V nabídce SD karty stiskni `9` bez Enteru. Zkontroluj zobrazené
`Device ID`. **Formátování smaže všechny logy na kartě i její ID.**

- Pro potvrzení napiš přesně `FORMAT` velkými písmeny a stiskni Enter.
- Samotný Enter nebo jiný text ukončený Enterem akci zruší a vrátí tě
  do nabídky SD karty.

Na USB konzoli se po potvrzení zobrazí `Formatting SD card` a za každých
1024 dokončených I-nodů přibude jedna tečka. Řádek končí slovem `done`
při úspěchu nebo `failed` při chybě. TCP diagnostika vypíše také případný
chybový kód. Logger se restartuje
i při chybě zápisu, protože část karty už může být přepsaná.
Po úspěšném formátování nastav volbou `5` nové, dosud nepoužité ID.

[Hlavní README](../../README.md)
