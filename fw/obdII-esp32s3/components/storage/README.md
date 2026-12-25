# Logy na kartě microSD

[dlfs.c](dlfs.c) používá vlastní formát DLFS nad 512bajtovými sektory.
K médiu přistupuje přes [carmon_media.h](../platform/include/carmon_media.h)
a [ovladač SDMMC](../devices/sd.c). Logy se na kartě neukládají jako
soubory ve FAT. Pro export CSV na počítači slouží
[dlfsdump](../../../../sw/app/dlfs/Makefile).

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

Přes TCP zadej `<Dt>` a poté `1` pro nabídku SD karty.

| Klávesa | Operace |
| --- | --- |
| `1` | Informace o médiu |
| `2` | Seznam logů |
| `3` | Tabulka I-nodů |
| `4` | Statistiky I/O |
| `C` | Vynulování statistik |
| `0` | Návrat do hlavního menu |

**Klávesa `9` okamžitě spustí formátování DLFS bez dalšího potvrzení.**
Předem zálohuj data. Po pokusu o formátování se logger restartuje.
Při zapnutém uploadu změň identifikátor zařízení před opětovným použitím
čísel I-nodů.

[Hlavní README](../../README.md)
