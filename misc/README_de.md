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

**Entwicklungsbuild (Linux):**
```bash
make
```
Baut `rampage` im aktuellen Ordner mit `-march=native` — am schnellsten, aber
an die Build-Maschine gebunden. `make clean` räumt auf.

**Verteilbare Binaries** — voll statisch, gestrippt, eine einzige Datei ohne
Laufzeitabhängigkeit. Eines je Plattform:

```bash
make static     # → rampage_<version>_linux
make windows    # → rampage_<version>_windows.exe
make dist       # beide auf einmal
```

Beide werden mit `-march=x86-64-v3` (AVX2/FMA/BMI) gebaut: jedes Zen, jedes
Intel ab Haswell (2013). Das deckt jede DDR5-Plattform und jedes DDR4-Ryzen
ab, also die komplette Zielgruppe eines RAM-OC-Tools. Ein
`-march=native`-Build von einem Zen-5-Rechner würde anderswo per `SIGILL`
sterben — deshalb nutzen die Distributionen es nie.

Einen eigenen AVX-512-Build gibt es bewusst nicht. Der komplette
DRAM-Verkehr läuft über handgeschriebene SSE2-Intrinsics
(`_mm_stream_si64/si32`, `_mm_clflush`, Fences), die auf jedem ISA-Level zur
identischen Instruktion compilieren, und alles darüber endet an der
64-Byte-Cacheline-Granularität — der Memory-Controller sieht dieselbe Line,
dasselbe Activate, dieselbe Burst, egal ob die CPU sie mit 8× `mov`, 2× `ymm`
oder 1× `zmm` befüllt hat. Über alle 30 Tests gemessen war ein
AVX-512-Build vom AVX2-Build nicht zu unterscheiden.

```bash
make install      # → ~/.local  (kein root)
make uninstall
```
Installiert das statische Binary nach `~/.local/bin/rampage`, das Logo
als Themen-Icon und einen `.desktop`-Starter (absoluter `Exec`-Pfad,
`Terminal=true`) — danach taucht RAMpage im Anwendungsmenü auf und startet
beim Doppelklick in einem Terminal. Rein user-lokal, kein root. Zielpfad über
`PREFIX=…` überschreibbar. `make uninstall` entfernt exakt diese drei Dateien.

**Windows-Cross-Compile** braucht MinGW-w64 (`sudo apt install
gcc-mingw-w64-x86-64`); `make windows` baut zusätzlich die Icon-Ressource
(`rampage.rc`/`rampage.ico`). Entspricht diesen manuellen Schritten, falls
kein `make` zur Hand ist:
```bash
x86_64-w64-mingw32-windres rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -s -march=x86-64-v3 -o rampage_windows.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```
`-ladvapi32` wird für das interaktive Startmenü benötigt (liest den
CPU-Modellnamen aus der Registry). `-static` bindet `libwinpthread` fest
ein, sodass die `.exe` ohne zusätzliche DLLs lauffähig ist. Native Builds
direkt unter Windows funktionieren genauso über MSYS2/MinGW-w64.

## Verwendung

```bash
./rampage_<version>_linux       (Linux)
rampage_<version>_windows.exe   (Windows)
```

Ein Binary je Plattform, nichts auszuwählen. Beide sind für **AVX2**
(`x86-64-v3`) gebaut — jedes AMD Zen (Ryzen 1000 und neuer) und jedes Intel
ab Haswell (2013). Das ist die einzige CPU-Voraussetzung; auf allem Älteren
stirbt das Binary beim Start mit einer Illegal-Instruction-Ausnahme. Eine
AVX-512-Variante gibt es bewusst nicht: über alle 30 Tests gemessen machte
sie keinen Unterschied (siehe [Build](#build)).

Kein root/Administrator nötig — RAMpage nutzt nur normale
`mmap`/`VirtualAlloc`-Seiten. `sudo` auf Linux vermeiden: je nach
Sudoers-Konfiguration hängt der Prozess dann an einem
Pseudo-Terminal-Relay statt am echten Terminal, was unter der hier
typischen Extremlast die Live-Fortschrittszeile verunstalten kann.

Die RAM-Frequenz wird nicht mehr automatisch erkannt (in v0.8.5 entfernt —
sowohl der Windows-SMBIOS- als auch der Linux-DMI-Reader lieferten auf
manchen Systemen falsche Werte, z.B. durchgehend 5600 MT/s unabhängig von
der echten Einstellung). Über `[7] Edit RAM Frequency + tREFI` lässt sich
die Frequenz manuell eingeben, optional zusätzlich der tatsächlich im BIOS
programmierte tREFI-Wert (nCK): sind beide bekannt, sondiert RefreshStr nur
noch genau diesen einen realen Punkt; ohne sie hedged der Test stattdessen
über drei gängige Geschwindigkeiten/tREFI-Werte.

Das Menü zeigt System-Infos und die aktuellen Testeinstellungen, per
Zifferntaste umschaltbar auf einen der vordefinierten Presets:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 150s
  Iterations     : 3
  Tests selected : 30 / 30
  Est. total     : ~225 min

[1] Quick & Dirty      Est. Time: 1.0h   Tests 0-4,6-10,12-14,21,26   Time/Test: 120s  Iterations: 2
[2] Standard Test      Est. Time: 3.8h   Tests 0-29                   Time/Test: 150s  Iterations: 3
[3] Overnight Burn-In  Est. Time: 9.0h   Tests 0-29                   Time/Test: 180s  Iterations: 6
[4] FCLK Tests         Est. Time: 1.0h   Tests 13,15-16,22,26,29      Time/Test: 300s  Iterations: 2
[5] Non-FCLK Tests     Est. Time: 3.0h   Tests all except FCLK        Time/Test: 150s  Iterations: 3
[6] List available tests
[7] Edit RAM frequency + tREFI (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[9] Error sound: OFF
[10] Full coverage: OFF
[11] Save current test profile
[12] Load test profile
[0] Start Test
```

`[9]` schaltet einen Fehlerton ein (standardmäßig aus): zwei Töne je fehlgeschlagenem
Test, drei am Ende eines fehlgeschlagenen Laufs. Unter Windows piept der
Mainboard-Buzzer, wenn `inpoutx64.dll` neben der `.exe` liegt (nicht
mitgeliefert; der Treiber braucht beim ersten Start Adminrechte und lädt nicht
bei aktivierter Speicher-Integrität), sonst spielt der Windows-Fehlersound über
die Lautsprecher. Unter Linux wird das `pcspkr`-Gerät genutzt, falls schreibbar
(root oder Gruppe `input`), sonst Terminal-Bell und System-Fehlersound. Die
Menüzeile zeigt, welcher Weg aktiv ist.

`[10]` schaltet den Full-Coverage-Modus ein (standardmäßig aus, mit jedem
Preset kombinierbar). Normalerweise bleibt jeder gefensterte Test (siehe
*Fixe Stress-Fenster* unten) je Aufruf auf einer Fensterlage und erreicht den
Rest des Puffers nur über weitere Passes — nach einem Overnight-Lauf rund
10 % je Test. Mit dem Modus wandert das Fenster innerhalb jedes Aufrufs
kachelweise durch den ganzen Thread-Puffer, jede Kachel bekommt denselben
Anteil von Time/Test, ein einziger Pass deckt damit 100 % ab. Der Preis sind
weniger Wiederholungen je Row. Die Ergebnistabelle bekommt eine Spalte
*Coverage* (schlechtester Pass je Test): bleibt ein Test unter 100 %, dauern
seine Iterationen länger als sein Anteil je Kachel — Time/Test erhöhen.
HammerStorm zeigt immer 75 %, seine Aggressor-Zone wird gehämmert, aber nicht
verifiziert. ActStorm zieht je Kachel Stichproben von Bank-Sets, statt jede
Line anzufassen.

`[11]` speichert die aktuelle Testkonfiguration (RAM %, Time/Test, Iterations,
Testauswahl und Reihenfolge) als benanntes Profil, `[12]` lädt eines wieder.
Profile liegen als einfache `key=value`-Textdateien im Ordner `Profiles/` neben
dem Programm und lassen sich so weitergeben. Namen: Buchstaben, Ziffern, `_`,
`-`, `.` (bis 32 Zeichen). RAM-Frequenz/tREFI (`[7]`) und die Schalter `[9]` und
`[10]` gehören nicht zum Profil. Nach dem Laden zeigen Menü und Log
`Profile: <Name>` als Preset.

**Größenskalierung.** Die Presets sind auf etwa 3,5 GiB Puffer je Thread
ausgelegt (2×32 GiB, 16 Threads). Mit deutlich mehr je Thread deckt ein
Fenster einen kleineren Anteil ab, deshalb besuchen die Fenstertests ab etwa
5,25 GiB je Thread *k* Fensterlagen je Aufruf und laufen *k* × Time/Test —
jede Lage behält die volle Time/Test, die Härte je Row ändert sich nicht, und
die Abdeckung je Pass bleibt die der Referenz. *k* ist der Puffer je Thread
geteilt durch 3,5 GiB, gerundet (2×64 GiB mit 16 Threads: ×2; derselbe RAM
auf 32 Threads: ×1). BitReversal und RdRdStr skalieren mit, weil ihre
Iterationsdauer mit dem Puffer wächst; alle anderen Tests behalten
Time/Test. Menü, Banner und Log zeigen den Faktor, Est. total rechnet ihn
ein — die Preset-Zeilen behalten ihre Referenzschätzung.

## Tests (Index 0–29, sortiert nach Härtegrad)

Seit v0.8.2 beruht die Reihenfolge auf Messung statt auf Schätzung: zwei volle
Durchgänge à 90 s je Test, mit Row-Activate-Zählern aus dem Speichercontroller,
einer Loaded-Latency-Sonde, Miss-Queue-Belegung, Store-Queue-Sättigung und
Uncore-Leistung. Sortiert wird nach gemessener Last, gewichtet damit, wie
einzigartig ein Test seinen Fehlermechanismus abdeckt — ein Test, der als
einziger an einen Mechanismus herankommt, steht vor dem vierten Test derselben
Sorte. Drei Tests (SSOStorm, LoadStep, ActStorm) stehen höher, als ihre Zahlen
allein hergeben, weil ihre Belastung für keinen verfügbaren Zähler sichtbar ist.

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 1  | MaskWr      | Partielle Line-Writes — Byte-Maskierung und der On-Die-ECC-Read-Modify-Write-Pfad |
| 2  | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 3  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 4  | PtrChase    | Zufälliges Pointer-Chasing — gestreute, unabhängige Reads mit hoher MLP, kein Prefetch möglich |
| 5  | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 6  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 7  | SSOStorm    | Worst-Case-Schaltmuster auf dem DQ-Bus — gleichzeitiges Schalten, Crosstalk-Opferleitung, Write-DBI-Schwelle |
| 8  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 9  | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 10 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 11 | RowCycle    | Row-Konflikte innerhalb EINER Bank — tRP / tRAS / tRC auf **gemessenen** Same-Bank-Adressen |
| 12 | FAWStorm    | Maximale Row-Aktivierungsrate — eine Cache-Line je Row, tFAW / tRRD und VPP-Strom |
| 13 | ShareStorm  | False-Sharing-Storm — MESI-Invalidierungskaskade (FCLK) |
| 14 | RefreshStr  | tREFI-Grenzbereich-Stress (Refresh-Fenster-Timing) |
| 15 | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 16 | CCDCross    | Coherency-Sturm über die CCD-Grenze — jeder Transfer zwangsläufig über IOD/Fabric (FCLK, nur Multi-CCD) |
| 17 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 18 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |
| 19 | LoadStep    | Getaktete Lastsprünge (1–20 kHz Sweep) — Spannungseinbruch, wenn der Regler nicht folgen kann |
| 20 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 21 | WriteStorm  | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 22 | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 23 | ActStorm    | Maximale Activate-/Precharge-Rate auf einer GEMESSENEN Bank, plus Verifikation der Zellen dieser Bank |
| 24 | SoakRetain  | Retention-Soak über Sekunden — schwache Zellen, die erst weit nach einem tREFI-Fenster kippen |
| 25 | HammerStorm | Row-Konflikte auf gemessenem Bank-Set + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 26 | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 27 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 28 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 29 | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |

Die 6 FCLK-Tests (13, 15, 16, 22, 26, 29 — ShareStorm, ProdCons, CCDCross,
FabricFld, LLCThrash, FabChain) liegen in der Reihenfolge weit auseinander:
sie teilen sich einen einzigen Belastungsmechanismus, daher zieht die
Abdeckungs-Einzigartigkeit sie trotz vergleichbarer gemessener Last
auseinander. Zwei davon (ShareStorm, LLCThrash) plus der tREFI-Test
RefreshStr (14) gehören zur Quick & Dirty-Auswahl. Vorgabe seit
v0.8.2: mindestens zwei FCLK-Tests plus ein tREFI-Test darin — die ältere
Regel ("genau die 3 härtesten FCLK-Tests") ist entfallen, sie sagte nie, an
welcher Achse "härtest" gemessen wird.

Quick & Dirty ist seit v0.9.0 keine Indexspanne 0-14 mehr, sondern eine
explizite Liste von 15 Tests — 0-4, 6-10, 12-14 plus WriteStorm (21) und
LLCThrash (26) — und läuft sie nach gemessener Erkennungsrate statt nach
Index ab, damit
der erste FAIL früh kommt: es ist das Preset, das am ehesten abgebrochen
wird. Alle anderen Presets behalten die Indexreihenfolge, das ist die
gemessene Härtesortierung. Getauscht wurden die beiden Tests, die im
gesamten Errorlog-Bestand nie etwas gefunden haben: TLBStress (0 Fehler in
85 Pässen) und ProdCons (0 in 43 Voll-Suite-Pässen, und im Median 170 s bis
zum Fund — länger als das 120-s-Fenster selbst).

Auf Single-CCD-CPUs meldet sich CCDCross als SKIP ab; der Grund steht in der
Ergebnistabelle, im Log und in der CSV. Er wird nicht stillschweigend durch
einen schwächeren Test ersetzt.

Hinweis beim Vergleich mit älteren Läufen: die Index-Zuordnung hat sich in
v0.7.3, in v0.8.0 (SSOStorm/LoadStep auf 2/3), in v0.8.1 (SoakRetain auf 5,
CCDCross auf 15), in v0.8.2 (Komplettumsortierung auf die oben
beschriebene Messgrundlage — praktisch jeder Index betroffen) und in v0.9.1
(RowCycle auf 11 einsortiert, alles ab dem früheren 11 um eins nach hinten)
geändert.
Logs und Ergebnis-CSVs führen den Test*namen* und bleiben damit
versionsübergreifend vergleichbar — nur von Hand notierte Index-Auswahlen
bezeichnen danach andere Tests.

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile Prozent, verbleibende
Zeit, den Fehlerzähler des aktuellen Tests und den Durchsatz in GB/s (ein
gleitender Mittelwert, ca. alle 500ms aktualisiert). Der letzte Wert pro
Test ist der echte Durchschnitt über die komplette Testlaufzeit (Gesamt-
Bytes ÷ Gesamt-Zeit) — steht auch im Log unter `Throughput`; für Vergleiche
zwischen Läufen ist dieser Wert belastbarer als die live springende
Anzeige.

**Das ist keine Speicherbandbreite und nicht mit AIDA64 & Co. vergleichbar.**
Die Zahl ist die Datenmenge, die der Testcode selbst angefordert hat
(Lesen + Schreiben, über alle Threads summiert), geteilt durch die
Wanduhrzeit — inklusive Setup, Verifikations-Pässen, Flushes und Wartezeiten.
AIDA misst einen getunten, sequentiellen Streaming-Kernel auf maximale
Bandbreite; RAMpages Tests sind darauf ausgelegt, den Speicher zu fordern,
nicht schnell zu sein. Niedrige Werte sind deshalb erwartet und kein
Hinweis auf ein Problem:

- Abhängige Ketten und latenzgebundene Tests (DepChain, PtrChase, FabChain,
  BusTurn) liegen konstruktionsbedingt bei rund 1 GB/s.
- Tests um Teil-Writes, Row-Konflikte oder Bank-/Row-Wechsel (MaskWr,
  WrWrStr, RdRdStr, BitReversal, RowCycle, ActStorm, BankConfl) landen bei
  wenigen bis etwa 10 GB/s. Bei den Row-Aktivierungs-Tests ist die
  Kennzahl die Aktivierungsrate, nicht GB/s.
- Alle übrigen (CacheEvict, SSOStorm, TwoLane, WriteStorm, SeqStorm,
  Random, ...) laufen bei grob 15–60 GB/s und kommen der praktischen
  Plattform-Bandbreite nahe, enthalten aber weiterhin Verify- und Setup-Zeit.

Typische Werte auf einem 9800X3D mit 8 Threads bei 6000 MT/s, nur zur
Orientierung.

Der Wert hängt außerdem von der Threadzahl ab (unter Linux aus der
Affinitätsmaske) und zählt, was der Code angefasst hat, nicht was über den
DRAM-Bus lief — Cache-Treffer blähen ihn auf. Er taugt als grober
Gesundheitsindikator je Test, nicht als Spezifikation.

Die pro Test angezeigte Restzeit (`Xs left`) gilt nur für diesen einen Test.
Nach jedem abgeschlossenen Test zeigt eine Zeile `Run remaining : Xh Ym
(ETA HH:MM)`, wie viel vom GESAMTEN Lauf (alle verbleibenden Tests ×
Passes) noch übrig ist und wann er voraussichtlich fertig sein wird;
dieselbe Schätzung steht einmalig auch ganz am Anfang des Laufs als
`Est. finish`. Beide sind eine grobe Schätzung auf Basis der konfigurierten
Testanzahl/-dauer, kein Live-Fortschritt — ein übersprungener Test (z.B.
CCDCross auf einer Single-CCD-CPU) macht den Lauf etwas früher fertig als
angezeigt.

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem/tatsächlichem Wert, vermuteter Ursache und Lösungsvorschlag (Timings/Voltages/Misc)
- Eine zeitgestempelte `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (automatisch angelegt; sofort geflusht, überlebt Systemabsturz)
- Eine dazu passende `errorlog_DDMMYY_HHMM.csv` (`;`-getrennt, `,` als Dezimaltrennzeichen, CRLF) mit der Pro-Test-Zusammenfassung (`Test;Errors;Speed`), einmal am Laufende geschrieben, unabhängig von PASS/FAIL

Beide Dateien beginnen mit einem Kopf aus RAMpage-Version, Plattform,
CPU/RAM/Cache, der DRAM-Angabe aus `[7]` und der kompletten Laufkonfiguration
(Threads, Puffer, Iterationen, Sekunden je Test, Testauswahl) — damit bleibt
ein Log zuordenbar, wenn Logs mehrerer Maschinen und Versionen verglichen
werden. In der CSV steht dieser Block als `#`-Kommentarzeilen über der
Kopfzeile `Test;Errors;Speed (GB/s)`.

Ein manueller Abbruch (Strg+C, Schließen des Konsolen- oder Terminalfensters)
schreibt sofort eine `ABORTED:`-Zeile mit Auslöser, Pass, Test und Laufzeit ins
Log; der RESULTS-Block zeigt dann `Aborted : by ...`, und die `RESULT:`-Zeile
endet auf `aborted`. Erreicht ein Lauf sein Ende nicht (Freeze, Reboot, BSOD),
bricht das Log ohne `RESULT:`-Zeile ab und ohne die DQ-Analyse, die sonst am
Laufende steht. Der nächste Start baut diese Analyse
aus den `ERROR`-Zeilen des neuesten Logs in `Errorlogs/` nach, zeigt sie im
Menü und hängt sie einmalig an dieses Log an — so steht sie drin, wenn das Log
weitergegeben wird.

Der Timestamp ermöglicht den Abgleich mit externer Logging-Software (z.B. Temperatur-Logger).

Zusätzlich schreibt das Programm nach **jedem** abgeschlossenen Test
(unabhängig vom Ergebnis) einen Block ins Log:
```
==================================================
Test       : DepChain
Duration   : 150 s
Throughput : 42.81 GB/s
Errors     : 0
==================================================
```

## Was der Test-Name bei einem Fehler verrät

Die "Lösung" ist in 3 Unterkategorien aufgeteilt. `-` bedeutet: für diesen
Test bisher kein Vorschlag in dieser Kategorie.

| #  | Test        | Wahrscheinliche Ursache | Timings | Voltages | Misc |
|----|-------------|--------------------------|---------|----------|------|
| 0  | CacheEvict  | Write-Back-Timing-Problem | tWTR_S +2 / tWTR_L +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 1  | MaskWr      | Teil-Write-Pfad — Byte-Maskierung / On-Die-ECC-Read-Modify-Write | tWR +6, tWTR_S/tWTR_L +2, tCCDL_WR2 +4 | VDD(Q) +0.02V | - |
| 2  | RdRdStr     | Bus-Kollision bei dicht aufeinanderfolgenden Reads (Sub-Channel-/Rank-Wechsel) | tRDRD_SC/SCL/SD/DD +1, tCCDL +4 | - | - |
| 3  | DepChain    | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 4  | PtrChase    | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 5  | TLBStress   | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff | tCL +2, tRCD/tRP +2 | VDD(Q) +0.02V | - |
| 6  | BitReversal | Adressbit-Fehler, Dual-Channel-Interleave-Problem | tCL +2 / tRCD +2; gegen die Activate-Rate tRRD_S/tRRD_L +2, tFAW +8 | VDDIO +0.02V, VDD(Q) +0.02V | CAD-Bus-Drive-Strength prüfen (AddrCmd/Cs/Cke, board-spezifisch) |
| 7  | SSOStorm    | Signalintegrität — Schaltstrom, Übersprechen oder Write-DBI-Schwelle (das Log nennt das Muster: SSOSolid / SSOSolidInv / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | ProcODT / RTT_WR / RTT_PARK und DQ Drive Strength prüfen (board-spezifisch) |
| 8  | RMWStorm    | Read-Modify-Write auf derselben Line — Turnaround und Write-Recovery | tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2 | VDD(Q) +0.02V | - |
| 9  | TwoLane     | Sub-Channel-Synchronisationsfehler (DDR5 2×32-bit-IMC) | tCL +2 / tRCD +2; bei 4 DIMMs (_DD) oder Dual Rank (_SD) tRDRD_SD/DD, tWRWR_SD/DD +1 | VDDQ/VDDIO +0.02V | DQ-Analyse im Log lesen; ProcODT/RTT_WR prüfen (board-spezifisch) |
| 10 | WrWrStr     | Bus-Kollision bei dicht aufeinanderfolgenden Writes (Sub-Channel-/Rank-Wechsel) | tWRWR_SC/SCL/SD/DD +1, tCCDL_WR +4 | - | - |
| 11 | RowCycle    | Row-Zyklus innerhalb einer Bank zu kurz — Precharge/Activate auf gemessenen Same-Bank-Adressen | tRP +2, tRAS +2 (tRC folgt), tRCD +2 | VDD +0.02V, VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 12 | FAWStorm    | Row-Aktivierungsrate zu hoch — Activate-Fenster verletzt | tFAW +8, tRRD_S/tRRD_L +2, tRC +1 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 13 | ShareStorm  | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 14 | RefreshStr  | Retention (temperaturabhängig) | tREFI -5000, tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 15 | ProdCons    | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 16 | CCDCross    | FCLK/IOD-Marginal — Coherency-Pfad über die CCD-Grenze instabil | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; UCLK=MCLK-Kopplung prüfen; PBO/CO zurücknehmen |
| 17 | BankConfl   | Precharge/Activate-Zyklus zu kurz bei wiederholtem Zugriff auf dieselbe Bank | tRP/tRAS +1 und tRC +1/2 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 18 | Random      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - |
| 19 | LoadStep    | Spannungseinbruch bei Lastsprüngen — Regler kann nicht folgen | - | VDD/VDDQ +0.02V | VDDIO leicht anheben; PMIC-Spannungssperre mancher Kits beachten |
| 20 | RowCross    | Row-Aktivierungsrate zu hoch — Precharge/Activate-Zyklus zwischen benachbarten Rows verletzt | tRAS/tRC +1, tRRD_S/tRRD_L +2, ggf. tFAW +8 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 21 | WriteStorm  | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6, tCCDL_WR +4 | - | - |
| 22 | FabricFld   | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 23 | ActStorm    | Row-Cycle-Marginal in einer Bank — Sense-Amp/Charge-Restore bei maximaler Activate-Rate | tRP +2, tRAS +2, tRC +2 | VPP/VDD leicht anheben | RAM-Temperatur senken (Airflow) |
| 24 | SoakRetain  | Retention über Sekunden — tREFI zu weit gedehnt für die schwächsten Zellen | tREFI -10000 (oder zurück auf 32768), tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 25 | HammerStorm | IMC-Command-Queue-Überlauf | tRRD_S/tRRD_L +2 und tFAW +8 | - | RAM-Temperatur senken (Airflow) |
| 26 | LLCThrash   | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 27 | BusTurn     | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - |
| 28 | SeqStorm    | Refresh-Zyklus zu kurz — IMC-Write-Buffer läuft während der Refresh-Pause über | tRFC +15 | - | - |
| 29 | FabChain    | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |

## DQ-Analyse

Am Ende jedes Laufs mit Fehlern (und in einem nach einem Absturz
wiederhergestellten Log) wertet RAMpage aus, **wo** die Bits gekippt sind.
Welcher Test fehlschlug, sagt, welches Zugriffsmuster die Schwachstelle
getroffen hat; die gekippten Bits sagen oft mehr: ob es eine Datenleitung
eines Speicherchips ist oder ein Timing, das überall knapp ist.

**Wie die Bits auf dem Bus liegen.** Ein DDR5-Subchannel ist 32 Bit breit, ein
64-Bit-Wort läuft also in zwei Beats über den Bus: Bit b und Bit b+32 liegen
auf derselben Datenleitung, die Analyse nennt sie `DQb` (DQ0–DQ31). Acht
benachbarte Leitungen bilden eine Byte-Lane, eine je x8-Speicherchip (L0 =
DQ0–7 … L3 = DQ24–31). Eine 64-Byte-Cacheline ist ein Burst aus 16 Beats;
Wort n der Line (W0–W7) liegt auf den Beats 2n und 2n+1, die untere Hälfte auf
dem geraden, die obere auf dem ungeraden Beat.

Beispiel:
```
  DQ analysis (171 error(s) usable, 0 skipped):
    Byte lanes  :  L0 63     L1 0      L2 0      L3 108
    DQ pins     :  DQ1 59 (5/54)       DQ31 42 (7/35)      DQ28 38 (16/22)  ...
                   flips (even/odd beat), strongest first
    Burst words :  W0 17  W1 23  W2 7  W3 49  W4 5  W5 25  W6 15  W7 30   (Wn = beats 2n/2n+1)
    Prior beat  :  DQ1  48 after a toggle, 6 after a hold   (data toggles a pin 49%)
    Flip width  :  147 x single-bit, 24 x multi-bit   (1->0: 72, 0->1: 75)
    Confinement :  171/171 error(s) inside a single byte lane
    Tests       :  22 different test(s), 19 of them hit DQ1
    => DQ1: 54 of 59 flips on odd beats - one half of every beat pair, ...
```

| Zeile | Bedeutung |
|-------|-----------|
| Byte lanes | Fehler je Byte-Lane. Nur eine Lane deutet auf einen Chip oder dessen Leitungsführung |
| DQ pins | Jede gekippte Leitung, stärkste zuerst, mit der Aufteilung auf gerade/ungerade Beats |
| Burst words | Fehler je Wort der Cacheline, also je Position im Burst |
| Prior beat | Für Kipper auf einem ungeraden Beat: hatte die Leitung gerade den Pegel gewechselt oder gehalten? Verglichen damit, wie oft die Testdaten eine Leitung ohnehin wechseln |
| Flip width | Einzelbitfehler sind typisch für eine knappe Einstellung; viele Bits auf einmal (8 und mehr) heißen, dass die Übertragung als Ganzes zusammenbricht |
| Confinement | Fehler, die innerhalb einer Byte-Lane bleiben |
| DBI inverts | Ein komplettes Byte kam invertiert zurück — das Write-DBI-Flag wurde falsch gelesen (nur angezeigt, wenn es vorkommt) |
| Tests | Wie viele verschiedene Tests die stärkste Leitung getroffen haben |
| Per error | Bei bis zu 8 Fehlern: jeder Fehler mit Test, Leitung, Beat und Richtung |

**Urteile (`=>`-Zeilen).** Ab 8 Fehlern. Lane- und Pin-Urteile: alle Fehler
auf einer Leitung → schwacher Chip oder Pin statt Timing; über alle vier
Lanes verteilt → echtes Timing- oder Spannungsmarginal. Viele Tests auf
derselben Leitung → eine Schwachstelle, immer wieder gefunden, nicht viele
getrennte Probleme. Beat- und Burst-Urteile erscheinen nur, wenn das Muster
statistisch eindeutig ist (p < 0,001): eine Leitung fällt fast nur auf
geraden oder nur auf ungeraden Beats aus (eine Strobe-Flanke: Duty Cycle /
Flankenversatz), direkt nach einem Pegelwechsel (langsame Flanke,
Intersymbolinterferenz) oder während sie ihren Pegel hält (Übersprechen
schaltender Nachbarn, Vref-Versatz), Fehler gehäuft im ersten oder letzten
Wort des Bursts (Preamble/DQS-Gating, Postamble/Richtungswechsel).

**Wenige Fehler.** Ein oder zwei Fehler erlauben kein Urteil, die Zeilen
`DQ pins` und `Per error` werden trotzdem geschrieben. Über mehrere Logs
hinweg verglichen zeigen sie, ob seltene Fehler immer wieder auf derselben
Leitung landen — eine Leitung, die unter verschiedenen Tests und Einstellungen
immer wieder auftaucht, ist eine Hardware-Schwachstelle, kein Timing.

Hinweise: `DQn` ist die Bitposition aus Sicht des Speichercontrollers; die
Leitungsführung auf dem Board vertauscht Leitungen innerhalb einer Byte-Lane,
es ist also nicht die Pin-Nummer am Speicherchip. Dass der ungerade Beat die
fallende Strobe-Flanke ist, ist wahrscheinlich, aber nicht verifiziert. Mit
aktivem Data Scrambling im Speichercontroller verliert die Statistik in
`Prior beat` ihre Aussage. Fehler aus ProdCons und CCDCross bleiben außen vor:
ihr Erwartungswert wird aus dem gelesenen Wert rekonstruiert und sagt daher
nichts darüber, welche Bits gekippt sind.

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM oder FCLK instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- **Programmsprache:** die sichtbare Ausgabe des Programms selbst (Menü,
  Fortschrittsanzeige, `[FAIL]`-Block) ist seit v0.5.7 durchgehend Englisch,
  unabhängig davon, welche Sprache dieses README verwendet
- Reihenfolge: jeder Pass läuft Test 0–29 komplett durch, bevor der nächste
  beginnt — spätere Passes laufen auf warmen DIMMs
- **Fixe Stress-Fenster:** ActStorm, HammerStorm, BankConfl, RowCross und
  WrWrStr arbeiten in einem festen Fenster statt den kompletten Puffer zu
  sweepen — 64 MiB (RefreshStr: 4 MiB; WrWrStr: 256 MiB, weil der Test vom
  ABSTAND seiner vier Regionen zueinander lebt und dafür mehr Platz
  braucht) — die Wiederholrate auf denselben physischen Zellen ist es, die
  Retention-/Timing-Marginal-Fehler überhaupt sichtbar macht; Coverage über
  den gesamten Puffer entsteht stattdessen über verschiedene Passes (neuer
  Seed → neues Fenster) oder mit `[10]` Full coverage innerhalb eines Passes. Niedrige GB/s-Werte bei diesen Tests sind dadurch
  normal, kein Bug. RowCycle hat bewusst kein Fenster (seit v0.9.1): seine
  Wiederholrate kommt aus 3072 Runden auf demselben gemessenen Bank-Set, ein
  Fenster hätte ihn nur Rows gekostet.
- **Windows:** das Programm fordert automatisch per UAC-Prompt
  Administratorrechte an (größerer nutzbarer Puffer). Ohne
  Linux-typische Huge Pages gilt die Row-/Bank-Adjazenz-Annahme
  (`DRAM_ROW`), auf die BankConfl/RowCross setzen,
  nicht so zuverlässig wie unter Linux — Testtiefe ist ansonsten
  identisch. RowCycle (11), ActStorm (23) und HammerStorm (25) sind davon
  nicht betroffen: sie nehmen kein Adress-Mapping an, sondern messen, welche
  Adressen tatsächlich dieselbe Bank treffen (Row-Conflict-Latenzkanal),
  und arbeiten auf beiden Plattformen gleich.

---

## Lizenz

RAMpage steht unter der Apache License 2.0. Der vollständige Text liegt in
[`LICENSE`](../LICENSE); der Copyright- und Attribution-Vermerk in
[`NOTICE`](../NOTICE). Der Quellbaum enthält keinen Fremdcode.

---

Entwickelt mit Unterstützung von Claude (Anthropic).
