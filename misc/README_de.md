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
  Tests selected : 29 / 29
  Est. total     : ~290 min

[1] Quick & Dirty      Est. Time: 1.0h   Tests 0-14           Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 4.8h   Tests 0-28           Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 14.5h  Tests 0-28           Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 1.0h   Tests 11-13,15-17    Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.8h   Tests 0-10,14,18-28  Time/Test: 300s  Iterations: 2
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

## Tests (Index 0–28, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — gestreute, unabhängige Reads mit hoher MLP, kein Prefetch möglich |
| 2  | SSOStorm    | Worst-Case-Schaltmuster auf dem DQ-Bus — gleichzeitiges Schalten, Crosstalk-Opferleitung, Write-DBI-Schwelle |
| 3  | LoadStep    | Getaktete Lastsprünge (1–20 kHz Sweep) — Spannungseinbruch, wenn der Regler nicht folgen kann |
| 4  | RefreshStr  | tREFI-Grenzbereich-Stress (Refresh-Fenster-Timing) |
| 5  | SoakRetain  | Retention-Soak über Sekunden — schwache Zellen, die erst weit nach einem tREFI-Fenster kippen |
| 6  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 7  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 8  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 9  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 10 | WriteStorm  | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 11 | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 12 | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 13 | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 14 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 15 | CCDCross    | Coherency-Sturm über die CCD-Grenze — jeder Transfer zwangsläufig über IOD/Fabric (FCLK, nur Multi-CCD) |
| 16 | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |
| 17 | ShareStorm  | False-Sharing-Storm — MESI-Invalidierungskaskade (FCLK) |
| 18 | FAWStorm    | Maximale Row-Aktivierungsrate — eine Cache-Line je Row, tFAW / tRRD und VPP-Strom |
| 19 | MaskWr      | Partielle Line-Writes — Byte-Maskierung und der On-Die-ECC-Read-Modify-Write-Pfad |
| 20 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 21 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 22 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 23 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 24 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 25 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 26 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 27 | Hammer      | Isolierter Row-Hammer-Aggressor-Stress — Refresh-Marginals ohne anderen Traffic |
| 28 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |

Die 6 FCLK-Tests (11, 12, 13, 15, 16, 17) sind bewusst nicht zusammenhängend
indiziert: die 3 mit der höchsten gemessenen Fabric-Last (FabricFld,
LLCThrash, ProdCons) liegen innerhalb der Quick & Dirty-Auswahl (Tests
0-14), die schwächeren (CCDCross, FabChain, ShareStorm) dahinter. CCDCross
steht dort, weil seine Fabric-Last noch nicht gemessen ist — das geht nur auf
einer Multi-CCD-CPU — und Quick & Dirty genau 3 FCLK-Tests enthalten soll.

Auf Single-CCD-CPUs meldet sich CCDCross als SKIP ab; der Grund steht in der
Ergebnistabelle, im Log und in der CSV. Er wird nicht stillschweigend durch
einen schwächeren Test ersetzt.

Hinweis beim Vergleich mit älteren Läufen: die Index-Zuordnung hat sich in
v0.7.3, in v0.8.0 (SSOStorm/LoadStep auf 2/3) und in v0.8.1 (SoakRetain auf
5, CCDCross auf 15) geändert. Logs und Ergebnis-CSVs führen den Test*namen*
und bleiben damit versionsübergreifend vergleichbar — nur von Hand notierte
Index-Auswahlen bezeichnen danach andere Tests.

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
| 5  | SoakRetain  | Retention über Sekunden — tREFI zu weit gedehnt für die schwächsten Zellen | tREFI -10000 (oder zurück auf 32768) | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 6  | BitReversal | Adressbit-Fehler, Dual-Channel-Interleave-Problem | tRRD_S/tRRD_L +2 und tFAW +8 | VDDIO +0.02V | - |
| 7  | RMWStorm    | Write-Combining-Buffer-Fehler | tWR +6 | - | - |
| 8  | HammerStorm | IMC-Command-Queue-Überlauf | tRRD_S/tRRD_L +2 und tFAW +8 | - | - |
| 9  | CacheEvict  | Write-Back-Timing-Problem | tWTR_S +2 / tWTR_L +2 | - | - |
| 10 | WriteStorm  | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6 | - | - |
| 11 | FabricFld   | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 12 | LLCThrash   | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 13 | ProdCons    | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 14 | BusTurn     | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - |
| 15 | CCDCross    | FCLK/IOD-Marginal — Coherency-Pfad über die CCD-Grenze instabil | - | SoC Voltage +/-0.02V, VDDIO_MEM +0.02V | FCLK -33 MHz; UCLK=MCLK-Kopplung prüfen |
| 16 | FabChain    | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 17 | ShareStorm  | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz |
| 18 | FAWStorm    | Row-Aktivierungsrate zu hoch — Activate-Fenster verletzt | tFAW +8, tRRD_S/tRRD_L +2, tRC +1 | VPP +0.02V | - |
| 19 | MaskWr      | Teil-Write-Pfad — Byte-Maskierung / On-Die-ECC-Read-Modify-Write | tWR +6, tWTR_S/tWTR_L +2 | - | - |
| 20 | RdRdStr     | Bus-Kollision bei dicht aufeinanderfolgenden Reads (Sub-Channel-/Rank-Wechsel) | tRDRD_SC/SCL/SD/DD +1 | - | - |
| 21 | WrWrStr     | Bus-Kollision bei dicht aufeinanderfolgenden Writes (Sub-Channel-/Rank-Wechsel) | tWRWR_SC/SCL/SD/DD +1 | - | - |
| 22 | BankConfl   | Precharge/Activate-Zyklus zu kurz bei wiederholtem Zugriff auf dieselbe Bank | tRP/tRAS +1 und tRC +1/2 | - | - |
| 23 | TLBStress   | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff | tCL/tRCD/tRP +1 | VDD(Q) +0.02V | - |
| 24 | SeqStorm    | Refresh-Zyklus zu kurz — IMC-Write-Buffer läuft während der Refresh-Pause über | tRFC +15 | - | - |
| 25 | RowCross    | Row-Aktivierungsrate zu hoch — Precharge/Activate-Zyklus zwischen benachbarten Rows verletzt | tRAS/tRC +1, tRRD_S/tRRD_L +2, ggf. tFAW +8 | - | - |
| 26 | TwoLane     | Sub-Channel-Synchronisationsfehler (DDR5 2×32-bit-IMC) | Sub-Channel-Timings angleichen | VDDQ/VDDIO_MEM leicht erhöhen | - |
| 27 | Hammer      | Refresh-Marginal (Retention) unter isoliertem Hammering | tREFI -5000 | - | RAM-Temperatur senken (Airflow) |
| 28 | Random      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - |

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
