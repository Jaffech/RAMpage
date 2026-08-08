# ramstress – RAM Stability Tester for Linux

Aggressiver userspace RAM-Stabilitätstest, inspiriert von der Härte der
TestMem5 "DDR5 Ryzen3D"-Konfiguration. Zielt auf y-cruncher-ähnliche
Testtiefe ab mit abhängigen Zugriffsmustern, FFT-Patterns und IMC-Stress.

## Build

```bash
gcc -O2 -march=native -o ramstress ramstress.c -lpthread -lm
```

## Verwendung

```
sudo ./ramstress [Optionen]

Optionen:
  -m <%>    % des freien RAMs (Standard: 90)
  -t <n>    Threads (Standard: Anzahl logischer CPUs)
  -p <n>    Durchläufe – komplette Testsuiten (Standard: 2)
  -d <sec>  Sekunden pro Test pro Durchlauf (Standard: 300 = 5 min)
  -T <list> Kommagetrennte Test-Indizes (0–21, Standard: alle)
  -l        Verfügbare Tests auflisten
  -h        Hilfe
```

### Empfohlene Läufe

**Schnelltest – nur die 10 härtesten Tests (~50 min):**
```bash
sudo ./ramstress -d 300 -T 0,1,2,3,4,5,6,7,8,9
```

**Standardtest – alle Tests, 2 Passes (~3,7 h):**
```bash
sudo ./ramstress
```

**Overnight-Burnin (~11 h):**
```bash
sudo ./ramstress -p 3 -d 600
```

## Tests (Index 0–21, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren |
| 1  | PtrChase    | Zufälliges Pointer-Chasing |
| 2  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 3  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 4  | HammerStorm | Row-Hammer + simultaner Random-Write |
| 5  | CacheEvict  | Organische LLC-Evictions ohne clflush - unkontrollierte Write-Back-Bursts |
| 6  | WriteStorm  | NT-Store Write-Queue-Flood|
| 7  | RefreshStr  | tREFI-Grenzbereich-Stress - temperaturrelevant, Refresh-Marginals |
| 8  | BusTurn     | Read↔Write Bus-Turnaround-Stress|
| 9  | RdRdStr     | Verschränkte Cross-Region-Reads|
| 10 | WrWrStr     | Verschränkte Cross-Region-Writes|
| 11 | BankConfl   | DRAM-Bank-Konflikt-Stress|
| 12 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 13 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 14 | RowCross    | Cross-Row-Aktivierungen|
| 15 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 16 | Stride      | Variabler Stride R/W — IMC-Prefetcher, tRCD/tRP unter nicht-linearer Last |
| 17 | Hammer      | Row-Hammer-Aggressor-Stress — Refresh-Marginals |
| 18 | Invert      | Schreiben → in-place invertieren → verifizieren |
| 19 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |
| 20 | WalkBit     | Walking 0 und Walking 1 durch alle Bits |
| 21 | BitFade     | Retention-Test — Schreiben, kurze Pause, Verifizieren |

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Test, Thread, Offset, erwartetem und tatsächlichem Wert
- `ramstress_errors.log` im aktuellen Verzeichnis (sofort geflusht, überlebt Systemabsturz)

## Was der Test-Name bei einem Fehler verrät

| Test                | Wahrscheinliche Ursache |
|---------------------|-------------------------|
| DepChain / PtrChase | Primäre Timings (tCL, tRCD) zu eng — Latenz-Marginal |
| BitReversal         | Adressbit-Fehler, Dual-Channel-Interleave-Problem, hoher IMC Stress |
| RMWStorm            | Write-Combining-Buffer-Fehler, tWR zu eng |
| HammerStorm         | IMC-Command-Queue-Überlauf, tRRDS/L zu eng, maximaler IMC-Command-Queue-Stress |
| CacheEvict          | Write-Back-Timing-Problem, tWTRS/L zu eng |
| WriteStorm          | tWR / tWTRS/L zu eng, IMC-Write-Queue-Überlauf |
| RefreshStr          | tREFI zu aggressiv, Retention-Problem (temperaturabhängig) |
| BusTurn             | tRDWR / tWRRD zu eng — Bus-Kollision bei Richtungswechsel |
| RdRdStr             | tRDRD_SC / tRDRD_SD / tRDRD_DD zu eng |
| WrWrStr             | tWRWR_SC / tWRWR_SD / tWRWR_DD zu eng |
| BankConfl           | tRC / tRAS / tRP zu eng unter Bank-Konflikt-Last |
| TLBStress           | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff |
| SeqStorm            | tRFC zu eng, IMC-Write-Buffer-Überlauf |
| RowCross            | tRAS / tRC / tRRD_S/L zu aggressiv |
| TwoLane             | Dual-Channel-Synchronisation, Sub-Channel-Timing |
| Stride / Invert     | Klassische Timing-Instabilität (tCL, tRCD, tRP) |
| Random              | Allgemeine Datenkorruption, breites Timing-Spektrum |
| Hammer              | Refresh-Marginal, tREFI zu aggressiv |
| WalkBit             | VDD(Q) zu niedrig — einzelne Bits kippen weg |
| BitFade             | Retention-Problem, tREFI zu aggressiv |

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- Reihenfolge: jeder Pass läuft Test 0–21 komplett durch, dann beginnt Pass 2 —
  thermische Coverage ist damit gewährleistet (spätere Passes laufen auf warmen DIMMs)
- RefreshStr (Test 7) ist bewusst in der Mitte platziert — greift bei warmem RAM
  besser als kalt, da Retention-Fehler temperaturabhängig sind
