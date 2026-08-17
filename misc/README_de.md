<p align="center">
  <img src="assets/RAMpage.png" alt="RAMpage Logo" width="500">
</p>

# RAMpage – RAM Stability Tester for Linux & Windows

Aggressiver userspace RAM-Stabilitätstest, inspiriert von der Härte der
TestMem5 "DDR5 Ryzen3D"-Konfiguration. Zielt auf y-cruncher-ähnliche
Testtiefe ab mit abhängigen Zugriffsmustern, FFT-Patterns, IMC-Stress
und Infinity-Fabric-spezifischen Tests (FCLK). Läuft nativ unter Linux
und Windows (identische Test-Logik, gleiche Ergebnisse).

## Build

**Linux (Makefile):**
```bash
make
```
Baut `rampage` im aktuellen Ordner. `make clean` räumt auf, `make install`
kopiert nach `/usr/local/bin/`.

**Windows (Cross-Compile unter Linux mit MinGW-w64):**
```bash
sudo apt install gcc-mingw-w64-x86-64
make windows
```
Baut `rampage.exe` inklusive Icon-Ressource (`rampage.rc`/`rampage.ico`).
Entspricht diesen manuellen Schritten, falls kein `make` zur Hand ist:
```bash
x86_64-w64-mingw32-windres rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -o rampage.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```
`-ladvapi32` wird für das interaktive Startmenü benötigt (liest den
CPU-Modellnamen aus der Registry). `-static` bindet `libwinpthread` fest
ein, sodass die `.exe` ohne zusätzliche DLLs lauffähig ist. Native Builds
direkt unter Windows funktionieren genauso über MSYS2/MinGW-w64.

## Verwendung

```bash
./rampage                (Linux)
rampage.exe               (Windows)
```

Kein root/Administrator nötig — RAMpage nutzt nur normale
`mmap`/`VirtualAlloc`-Seiten. `sudo` auf Linux vermeiden: je nach
Sudoers-Konfiguration hängt der Prozess dann an einem
Pseudo-Terminal-Relay statt am echten Terminal, was unter der hier
typischen Extremlast die Live-Fortschrittszeile verunstalten kann.

Eine Ausnahme: die automatische RAM-Frequenz-Erkennung (genutzt für
RefreshStr's tREFI-Sondierung) braucht auf den meisten Linux-Distributionen
root, um `/sys/firmware/dmi/tables/DMI` zu lesen. Ohne root fällt sie
einfach auf einen Hedge über drei gängige Geschwindigkeiten zurück — keine
Funktionseinbuße, nur weniger Präzision. So oder so lässt sich der Wert
über `[7] Edit RAM Frequency + tREFI` manuell eingeben oder korrigieren —
und optional zusätzlich der tatsächlich im BIOS programmierte tREFI-Wert
(nCK): sind beide bekannt, sondiert RefreshStr nur noch genau diesen einen
realen Punkt statt zu hedgen.

Das Menü zeigt System-Infos und die aktuellen Testeinstellungen, per
Zifferntaste umschaltbar auf einen der vordefinierten Presets:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 300s
  Iterations     : 2
  Tests selected : 23 / 23
  Est. total     : ~230 min

[1] Quick & Dirty      Est. Time: 48m    Tests 0-11          Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 3.8h   Tests 0-22          Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 11.5h  Tests 0-22          Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 50m    Tests 8-10,12-13    Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.0h   Tests 0-7,11,14-22  Time/Test: 300s  Iterations: 2
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

## Tests (Index 0–22, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — gestreute, unabhängige Reads mit hoher MLP, kein Prefetch möglich |
| 2  | RefreshStr  | tREFI-Grenzbereich-Stress (Refresh-Fenster-Timing) |
| 3  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 4  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 5  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 6  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 7  | WriteStorm  | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 8  | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 9  | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 10 | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 11 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 12 | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |
| 13 | ShareStorm  | False-Sharing-Storm — MESI-Invalidierungskaskade (FCLK) |
| 14 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 15 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 16 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 17 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 18 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 19 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 20 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 21 | Hammer      | Isolierter Row-Hammer-Aggressor-Stress — Refresh-Marginals ohne anderen Traffic |
| 22 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |

Die 5 FCLK-Tests (8, 9, 10, 12, 13) sind bewusst nicht zusammenhängend
indiziert: die 3 mit der höchsten gemessenen Fabric-Last (FabricFld,
LLCThrash, ProdCons) liegen innerhalb der Quick & Dirty-Auswahl (Tests
0-11), die 2 schwächeren (FabChain, ShareStorm) dahinter. Hinweis beim
Vergleich mit Logs von vor v0.7.3: die Index-Zuordnung für 8/10/12/13 hat
sich damals geändert (siehe Changelog) — alte Ergebnis-CSVs sind mit
aktuellen Läufen nicht index-vergleichbar.

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile Prozent, verbleibende
Zeit, den Fehlerzähler des aktuellen Tests und den Durchsatz in GB/s (ein
gleitender Mittelwert, ca. alle 500ms aktualisiert). Der letzte Wert pro
Test ist der echte Durchschnitt über die komplette Testlaufzeit (Gesamt-
Bytes ÷ Gesamt-Zeit) — steht auch im Log unter `Bandwidth`; für Vergleiche
zwischen Läufen ist dieser Wert belastbarer als die live springende
Anzeige. Die Zahl variiert stark zwischen Tests: latenzgebundene Tests
(DepChain, PtrChase) zeigen bewusst niedrige Werte, da sie auf
Zufallszugriffe statt Durchsatz optimiert sind; reine Bandbreiten-Tests
(Random, WriteStorm) zeigen Werte nahe der tatsächlichen Speicherbandbreite.

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem/tatsächlichem Wert, vermuteter Ursache und Lösungsvorschlag (Timings/Voltages/Misc/Resistance)
- Eine zeitgestempelte `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (automatisch angelegt; sofort geflusht, überlebt Systemabsturz)
- Eine dazu passende `errorlog_DDMMYY_HHMM.csv` (`;`-getrennt, `,` als Dezimaltrennzeichen, CRLF) mit der Pro-Test-Zusammenfassung (`Test;Errors;Speed`), einmal am Laufende geschrieben, unabhängig von PASS/FAIL

Der Timestamp ermöglicht den Abgleich mit externer Logging-Software (z.B. Temperatur-Logger).

Zusätzlich schreibt das Programm nach **jedem** abgeschlossenen Test
(unabhängig vom Ergebnis) einen Block ins Log:
```
==================================================
Test       : DepChain
Duration   : 300 s
Bandwidth  : 42.81 GB/s
Errors     : 0
==================================================
```

## Was der Test-Name bei einem Fehler verrät

Die "Lösung" ist in 4 Unterkategorien aufgeteilt. `-` bedeutet: für diesen
Test bisher kein Vorschlag in dieser Kategorie.

| #  | Test        | Wahrscheinliche Ursache | Timings | Voltages | Misc | Resistance |
|----|-------------|--------------------------|---------|----------|------|------------|
| 0  | DepChain    | Latenz-Marginal | tCL +2 / tRCD +1 | - | - | - |
| 1  | PtrChase    | Latenz-Marginal | tCL +2 / tRCD +1 | - | - | - |
| 2  | RefreshStr  | Retention (temperaturabhängig) | tREFI -5000 | - | RAM-Temperatur senken (Airflow) | - |
| 3  | BitReversal | Adressbit-Fehler, Dual-Channel-Interleave-Problem | tRRD_S/tRRD_L +2 und tFAW +8 | VDDIO/VDD(Q) leicht erhöhen | - | - |
| 4  | RMWStorm    | Write-Combining-Buffer-Fehler | tWR +6 | - | - | - |
| 5  | HammerStorm | IMC-Command-Queue-Überlauf | tRRD_S/tRRD_L +2 und tFAW +8 | - | - | - |
| 6  | CacheEvict  | Write-Back-Timing-Problem | tWTR_S +2 / tWTR_L +2 | - | - | - |
| 7  | WriteStorm  | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6 | - | - | - |
| 8  | FabricFld   | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 9  | LLCThrash   | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 10 | ProdCons    | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 11 | BusTurn     | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - | - |
| 12 | FabChain    | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 13 | ShareStorm  | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 14 | RdRdStr     | Bus-Kollision bei dicht aufeinanderfolgenden Reads (Sub-Channel-/Rank-Wechsel) | tRDRD_SC/SCL/SD/DD +1 | - | - | - |
| 15 | WrWrStr     | Bus-Kollision bei dicht aufeinanderfolgenden Writes (Sub-Channel-/Rank-Wechsel) | tWRWR_SC/SCL/SD/DD +1 | - | - | - |
| 16 | BankConfl   | Precharge/Activate-Zyklus zu kurz bei wiederholtem Zugriff auf dieselbe Bank | tRP/tRAS +1 und tRC +1/2 | - | - | - |
| 17 | TLBStress   | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff | tCL/tRCD/tRP +1 | VDD(Q) leicht erhöhen | - | - |
| 18 | SeqStorm    | Refresh-Zyklus zu kurz — IMC-Write-Buffer läuft während der Refresh-Pause über | tRFC +15 | - | - | - |
| 19 | RowCross    | Row-Aktivierungsrate zu hoch — Precharge/Activate-Zyklus zwischen benachbarten Rows verletzt | tRAS/tRC +1, tRRD_S/tRRD_L +2, ggf. tFAW +8 | - | - | - |
| 20 | TwoLane     | Sub-Channel-Synchronisationsfehler (DDR5 2×32-bit-IMC) | Sub-Channel-Timings angleichen | VDDQ/VDDIO_MEM leicht erhöhen | - | - |
| 21 | Hammer      | Refresh-Marginal (Retention) unter isoliertem Hammering | tREFI -5000 | - | RAM-Temperatur senken (Airflow) | - |
| 22 | Random      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - | - |

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM oder FCLK instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- **Programmsprache:** die sichtbare Ausgabe des Programms selbst (Menü,
  Fortschrittsanzeige, `[FAIL]`-Block) ist seit v0.5.7 durchgehend Englisch,
  unabhängig davon, welche Sprache dieses README verwendet
- Reihenfolge: jeder Pass läuft Test 0–22 komplett durch, bevor der nächste
  beginnt — spätere Passes laufen auf warmen DIMMs
- **Fixe Stress-Fenster:** Hammer, HammerStorm, BankConfl und RowCross
  arbeiten in einem festen 64-MiB-Fenster (RefreshStr in 4 MiB) statt den
  kompletten Puffer zu sweepen — die Wiederholrate auf denselben
  physischen Zellen ist es, die Retention-/Timing-Marginal-Fehler überhaupt
  sichtbar macht; Coverage über den gesamten Puffer entsteht stattdessen
  über verschiedene Passes (neuer Seed → neues Fenster). Niedrige GB/s-Werte
  bei diesen Tests sind dadurch normal, kein Bug.
- **Windows:** administrative Rechte werden empfohlen, aber nicht zwingend
  benötigt (größerer nutzbarer Puffer). Ohne Linux-typische Huge Pages gilt
  die Row-/Bank-Adjazenz-Annahme (`DRAM_ROW`), auf die Hammer/HammerStorm/
  BankConfl/RowCross setzen, nicht so zuverlässig wie unter Linux —
  Testtiefe ist ansonsten identisch.
