# RTL a signalizace LED

[rt_light.c](rt_light.c) obsluhuje softwarové časovače, registrované služby
a heartbeat. GPTimer na CPU1 má rozlišení 1 µs a vyvolává přerušení každých
500 µs. Obsluha provede jeden průchod službami. Při zpoždění přerušení se
proto mohou prodloužit intervaly softwarových časovačů.

V přerušení nepoužívej blokující operace. Synchronní I²C, SD a síťovou
komunikaci obsluhují úlohy FreeRTOS. Služby RTL nejsou připravené na běh
při vypnuté cache. Volba `CONFIG_GPTIMER_ISR_CACHE_SAFE` musí zůstat vypnutá.

## Dvoubarevná LED

Při bezchybném startu se ihned použije běžná indikace. Zelená bliká při
čekání na ECU a zhasne po úspěšném načtení PIDu. Žlutá vzniká současným
rozsvícením obou barev a indikuje možnou regeneraci DPF podle teploty
výfukových plynů.

Při chybě během startu má prvních devět sekund přednost červená.
Třísekundová sekvence se třikrát opakuje. Každý záblesk trvá 100 ms.

| Část sekvence | Červené záblesky | Chyba |
| --- | --- | --- |
| 1. sekunda | 1 | SD karta |
| 2. sekunda | 2 | EEPROM |
| 3. sekunda | 3 | RTC |

Při souběhu chyb se zobrazí všechny příslušné skupiny. V čase vyhrazeném
pro zařízení bez chyby zůstane LED zhasnutá. Pokud nová chyba SD vznikne
až za provozu, signalizuje ji jeden červený záblesk každé tři sekundy
po dobu až deseti minut. Mezi záblesky pokračuje běžná indikace.

[Hlavní README](../../README.md)
