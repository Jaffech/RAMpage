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
  Tests selected : 27 / 27
  Est. total     : ~270 min

[1] Quick & Dirty      Est. Time: 56m    Tests 0-13          Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 4.5h   Tests 0-26          Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 13.5h  Tests 0-26          Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 50m    Tests 10-12,14-15   Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.7h   Tests 0-9,13,16-26  Time/Test: 300s  Iterations: 2
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

## Tests (Index 0–26, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — gestreute, unabhängige Reads mit hoher MLP, kein Prefetch möglich |
| 2  | SSOStorm    | Worst-Case-Schaltmuster auf dem DQ-Bus — gleichzeitiges Schalten, Crosstalk-Opferleitung, Write-DBI-Schwelle |
| 3  | LoadStep    | Getaktete Lastsprünge (1–20 kHz Sweep) — Spannungseinbruch, wenn der Regler nicht folgen kann |
| 4  | RefreshStr  | tREFI-Grenzbereich-Stress (Refresh-Fenster-Timing) |
| 5  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 6  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 7  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 8  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 9  | WriteStorm  | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 10 | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 11 | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 12 | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 13 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 14 | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |
| 15 | ShareStorm  | False-Sharing-Storm — MESI-Invalidierungskaskade (FCLK) |
| 16 | FAWStorm    | Maximale Row-Aktivierungsrate — eine Cache-Line je Row, tFAW / tRRD und VPP-Strom |
| 17 | MaskWr      | Partielle Line-Writes — Byte-Maskierung und der On-Die-ECC-Read-Modify-Write-Pfad |
| 18 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 19 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 20 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 21 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 22 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 23 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 24 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 25 | Hammer      | Isolierter Row-Hammer-Aggressor-Stress — Refresh-Marginals ohne anderen Traffic |
| 26 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |

Die 5 FCLK-Tests (10, 11, 12, 14, 15) sind bewusst nicht zusammenhängend
indiziert: die 3 mit der höchsten gemessenen Fabric-Last (FabricFld,
LLCThrash, ProdCons) liegen innerhalb der Quick & Dirty-Auswahl (Tests
0-13), die 2 schwächeren (FabChain, ShareStorm) dahinter. Hinweis beim
Vergleich mit Logs älterer Versionen: die Index-Zuordnung hat sich in
v0.7.3 und erneut in v0.8.0 geändert (SSOStorm/LoadStep sitzen jetzt auf
2/3, alles dahinter ist um zwei verschoben) — alte Ergebnis-CSVs sind mit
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
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem/tatsächlichem Wert, vermuteter Ursache und Lösungsvorschlag (Timings/Voltages/Misc)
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

Die "Lösung" ist in 3 Unterkategorien aufgeteilt. `-` bedeutet: für diesen
Test bisher kein Vorschlag in dieser Kategorie.

| #  | Test        | Wahrscheinliche Ursache | Timings | Voltages | Misc |
|----|-------------|--------------------------|---------|----------|------|
| 0  | DepChain    | Latenz-Marginal | tCL +2 / tRCD +1 | VDD(Q) +0.02V | - |
| 1  | PtrChase    | Latenz-Marginal | tCL +2 / tRCD +1 | VDD(Q) +0.02V | - |
| 2  | SSOStorm    | Signalintegrität — Schaltstrom, Übersprechen oder Write-DBI-Schwelle (das Log nennt das Muster: SSOSolid / SSOSolidInv / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | DQ Drive Strength / Termination prüfen (board-spezifisch) |
| 3  | LoadStep    | Spannungseinbruch bei Lastsprüngen — Regler kann nicht folgen | - | VDD/VDDQ +0.02V | VDDIO_MEM leicht anheben; PMIC-Spannungssperre mancher Kits beachten |
| 4  | RefreshStr  | Retention (temperaturabhängig) | tREFI -5000 | - | RAM-Temperatur senken (Airflow) |
| 5  | BitReversal | Adressbit-Fehler, Dual-Channel-Interleave-Problem | tRRD_S/tRRD_L +2 und tFAW +8 | VDDIO +0.02V | - |
| 6  | RMWStorm    | Write-Combining-Buffer-Fehler | tWR +6 | - | - |
| 7  | HammerStorm | IMC-Command-Queue-Überlauf | tRRD_S/tRRD_L +2 und tFAW +8 | - | - |
| 8  | CacheEvict  | Write-Back-Timing-Problem | tWTR_S +2 / tWTR_L +2 | - | - |
| 9  | WriteStorm  | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6 | - | - |
| 10 | FabricFld   | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 11 | LLCThrash   | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 12 | ProdCons    | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 13 | BusTurn     | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - |
| 14 | FabChain    | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 15 | ShareStorm  | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 16 | FAWStorm    | Row-Aktivierungsrate zu hoch — Activate-Fenster verletzt | tFAW +8, tRRD_S/tRRD_L +2, tRC +1 | VPP +0.02V | - |
| 17 | MaskWr      | Teil-Write-Pfad — Byte-Maskierung / On-Die-ECC-Read-Modify-Write | tWR +6, tWTR_S/tWTR_L +2 | - | - |
| 18 | RdRdStr     | Bus-Kollision bei dicht aufeinanderfolgenden Reads (Sub-Channel-/Rank-Wechsel) | tRDRD_SC/SCL/SD/DD +1 | - | - |
| 19 | WrWrStr     | Bus-Kollision bei dicht aufeinanderfolgenden Writes (Sub-Channel-/Rank-Wechsel) | tWRWR_SC/SCL/SD/DD +1 | - | - |
| 20 | BankConfl   | Precharge/Activate-Zyklus zu kurz bei wiederholtem Zugriff auf dieselbe Bank | tRP/tRAS +1 und tRC +1/2 | - | - |
| 21 | TLBStress   | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff | tCL/tRCD/tRP +1 | VDD(Q) +0.02V | - |
| 22 | SeqStorm    | Refresh-Zyklus zu kurz — IMC-Write-Buffer läuft während der Refresh-Pause über | tRFC +15 | - | - |
| 23 | RowCross    | Row-Aktivierungsrate zu hoch — Precharge/Activate-Zyklus zwischen benachbarten Rows verletzt | tRAS/tRC +1, tRRD_S/tRRD_L +2, ggf. tFAW +8 | - | - |
| 24 | TwoLane     | Sub-Channel-Synchronisationsfehler (DDR5 2×32-bit-IMC) | Sub-Channel-Timings angleichen | VDDQ/VDDIO_MEM leicht erhöhen | - |
| 25 | Hammer      | Refresh-Marginal (Retention) unter isoliertem Hammering | tREFI -5000 | - | RAM-Temperatur senken (Airflow) |
| 26 | Random      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - |

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM oder FCLK instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- **Programmsprache:** die sichtbare Ausgabe des Programms selbst (Menü,
  Fortschrittsanzeige, `[FAIL]`-Block) ist seit v0.5.7 durchgehend Englisch,
  unabhängig davon, welche Sprache dieses README verwendet
- Reihenfolge: jeder Pass läuft Test 0–26 komplett durch, bevor der nächste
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
