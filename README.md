# ramstress – RAM Stability Tester for Linux

Aggressiver userspace RAM-Stabilitätstest, inspiriert von der Härte der
TestMem5 "DDR5 Ryzen3D"-Konfiguration. Zielt auf y-cruncher-ähnliche
Testtiefe ab mit abhängigen Zugriffsmustern, FFT-Patterns, IMC-Stress
und Infinity-Fabric-spezifischen Tests (FCLK).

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
  -T <list> Kommagetrennte Test-Indizes (0–23, Standard: alle)
  -l        Verfügbare Tests auflisten
  -h        Hilfe
```

### Empfohlene Läufe

**Schnelltest – nur die 10 härtesten Tests (~50 min):**
```bash
sudo ./ramstress -d 300 -T 0,1,2,3,4,5,6,7,8,9
```

**Standardtest – alle Tests, 2 Passes (~4 h):**
```bash
sudo ./ramstress
```

**Overnight-Burnin (~12 h):**
```bash
sudo ./ramstress -p 3 -d 600
```

## Tests (Index 0–23, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — maximaler IMC-Latenz-Stress, kein Prefetch möglich |
| 2  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 3  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 4  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 5  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 6  | WriteStorm  | NT-Store Write-Queue-Flood — tWR/tWTR unter maximalem Schreibdruck |
| 7  | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 8  | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 9  | RefreshStr  | tREFI-Grenzbereich-Stress — temperaturrelevant, Refresh-Marginals |
| 10 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 11 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 12 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 13 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 14 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 15 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 16 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 17 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 18 | Stride      | Variabler Stride R/W — IMC-Prefetcher, tRCD/tRP unter nicht-linearer Last |
| 19 | Hammer      | Row-Hammer-Aggressor-Stress — Refresh-Marginals |
| 20 | Invert      | Schreiben → in-place invertieren → verifizieren |
| 21 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |
| 22 | WalkBit     | Walking 0 und Walking 1 durch alle Bits |
| 23 | BitFade     | Retention-Test — Schreiben, kurze Pause, Verifizieren |

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Test, Thread, Offset, erwartetem und tatsächlichem Wert
- `ramstress_errors.log` im aktuellen Verzeichnis (sofort geflusht, überlebt Systemabsturz)

## Was der Test-Name bei einem Fehler verrät

| Test                | Wahrscheinliche Ursache |
|---------------------|-------------------------|
| DepChain / PtrChase | Primäre Timings (tCL, tRCD) zu eng — Latenz-Marginal |
| BitReversal         | Adressbit-Fehler, Dual-Channel-Interleave-Problem |
| RMWStorm            | Write-Combining-Buffer-Fehler, tWR zu eng |
| HammerStorm         | IMC-Command-Queue-Überlauf, tRRD zu eng |
| CacheEvict          | Write-Back-Timing-Problem, tWTR zu eng |
| WriteStorm          | tWR / tWTR zu eng, IMC-Write-Queue-Überlauf |
| FabricFld / ProdCons| FCLK-Marginal — Infinity Fabric in Fehlerkorrektur oder instabil |
| RefreshStr          | tREFI zu aggressiv, Retention-Problem (temperaturabhängig) |
| BusTurn             | tRDWR / tWRRD zu eng — Bus-Kollision bei Richtungswechsel |
| RdRdStr             | tRDRD_SC / tRDRD_SD / tRDRD_DD zu eng |
| WrWrStr             | tWRWR_SC / tWRWR_SD / tWRWR_DD zu eng |
| BankConfl           | tRC / tRAS / tRP zu eng unter Bank-Konflikt-Last |
| TLBStress           | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff |
| SeqStorm            | tRFC zu eng, IMC-Write-Buffer-Überlauf |
| RowCross            | tRAS / tRC / tRRD_S zu aggressiv |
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
- Reihenfolge: jeder Pass läuft Test 0–23 komplett durch, dann beginnt Pass 2 —
  thermische Coverage ist damit gewährleistet (spätere Passes laufen auf warmen DIMMs)
- RefreshStr (Test 9) ist bewusst in der Mitte platziert — greift bei warmem RAM
  besser als kalt, da Retention-Fehler temperaturabhängig sind
- FabricFld und ProdCons (Tests 7–8) sind FCLK-spezifisch — sie decken
  Instabilitäten auf die klassische RAM-Tests nicht sehen, weil die Fehlerkorrektur
  des Infinity Fabric einzelne Übertragungsfehler still repariert
