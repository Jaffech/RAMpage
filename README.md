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
  -T <list> Kommagetrennte Test-Indizes (0–18, Standard: alle)
  -l        Verfügbare Tests auflisten
  -h        Hilfe
```

### Empfohlene Läufe

**Schnelltest (~60 min):**
```bash
sudo ./ramstress -d 180 -T 0,1,2,3,4,5,6,7,8,9
```

**Standardtest (~3 h):**
```bash
sudo ./ramstress
```

**Overnight-Burnin (~9,5 h):**
```bash
sudo ./ramstress -p 3 -d 600
```

## Tests (Index 0–18, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — maximaler IMC-Latenz-Stress, kein Prefetch möglich |
| 2  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 3  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 4  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 5  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 6  | RefreshStr  | tREFI-Grenzbereich-Stress — temperaturrelevant, Refresh-Marginals |
| 7  | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 8  | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 9  | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 10 | Stride      | Variabler Stride R/W — IMC-Prefetcher, tRCD/tRP unter nicht-linearer Last |
| 11 | Invert      | Schreiben → in-place invertieren → verifizieren |
| 12 | Modulo      | Modulo-20-Stride mit rotierendem Offset — Spalten-zu-Spalten-Kopplung |
| 13 | Hammer      | Row-Hammer-Aggressor-Stress — Refresh-Marginals |
| 14 | AddrXOR     | Adress-XOR-Muster — jede Zelle enthält ihre eigene Adresse XOR Key |
| 15 | Checker     | Schachbrettmuster 0xAAAA…/0x5555…, alternierend |
| 16 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |
| 17 | WalkBit     | Walking 0 und Walking 1 durch alle Bits |
| 18 | BitFade     | Retention-Test — Schreiben, kurze Pause, Verifizieren |

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Test, Thread, Offset, erwartetem und tatsächlichem Wert
- `ramstress_errors.log` im aktuellen Verzeichnis (sofort geflusht, überlebt Systemabsturz)

## Was der Test-Name bei einem Fehler verrät

| Test              | Wahrscheinliche Ursache |
|-------------------|-------------------------|
| DepChain / PtrChase | Primäre Timings (tCL, tRCD) zu eng — Latenz-Marginal |
| BitReversal         | Adressbit-Fehler, Dual-Channel-Interleave-Problem |
| RMWStorm            | Write-Combining-Buffer-Fehler, tWR zu eng |
| HammerStorm         | IMC-Command-Queue-Überlauf, tRRD zu eng |
| CacheEvict          | Write-Back-Timing-Problem, tWTR zu eng |
| RefreshStr          | tREFI zu aggressiv, Retention-Problem (temperaturabhängig) |
| SeqStorm            | tRFC zu eng, IMC-Write-Buffer-Überlauf |
| RowCross            | tRAS / tRC / tRRD_S zu aggressiv |
| TwoLane             | Dual-Channel-Synchronisation, Sub-Channel-Timing |
| Stride / Invert     | Klassische Timing-Instabilität (tCL, tRCD, tRP) |
| AddrXOR / Random    | Allgemeine Datenkorruption, tCL/tRCD-Marginals — breites Spektrum |
| Hammer / Checker    | Refresh-Marginal, tREFI zu aggressiv |
| WalkBit             | VDD(Q) zu niedrig — einzelne Bits kippen weg |
| BitFade             | Retention-Problem, tREFI zu aggressiv |

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- Reihenfolge: jeder Pass läuft Test 0–18 komplett durch, dann beginnt Pass 2 —
  thermische Coverage ist damit gewährleistet (spätere Passes laufen auf warmen DIMMs)
- RefreshStr (Test 6) ist bewusst in der Mitte platziert — greift bei warmem RAM
  besser als kalt, da Retention-Fehler temperaturabhängig sind
