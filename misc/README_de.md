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
`rampage.rc` (referenziert `rampage.ico`) bindet das Programm-Icon in die
`.exe` ein — beide Dateien liegen im Repo bei. `-ladvapi32` wird für das
interaktive Startmenü benötigt (liest den CPU-Modellnamen aus der Registry).
`-static` bindet `libwinpthread` fest ein — die `.exe` ist damit eigenständig
lauffähig, ohne dass Nutzer zusätzliche DLLs installieren müssen. Für native
Builds direkt unter Windows funktioniert auch MSYS2/MinGW-w64 mit demselben
Befehl. 

## Verwendung

```bash
./rampage                (Linux)
rampage.exe               (Windows)
```

Kein root/Administrator nötig — RAMpage nutzt bewusst nur normale
`mmap`/`VirtualAlloc`-Seiten ohne Sonderrechte. Von `sudo` auf Linux wird
sogar abgeraten: läuft der Prozess über `sudo` (v.a. mit dem verbreiteten
Sudoers-Default `use_pty`), hängt er nicht mehr direkt am echten Terminal,
sondern an einem von sudo bereitgestellten Pseudo-Terminal-Relay — unter der
hier typischen Extremlast kann das zu sichtbaren Artefakten in der
`\r`-aktualisierten Live-Fortschrittszeile führen (siehe Changelog v0.5.11).

Eine Ausnahme: die automatische Erkennung der RAM-Frequenz (genutzt für
RefreshStr's tREFI-Sondierung, siehe unten) liest unter Linux
`/sys/firmware/dmi/tables/DMI`, was die meisten Distributionen auf root
beschränken. Ohne root schlägt das still fehl, RAMpage fällt dann auf einen
Hedge über drei gängige Geschwindigkeiten zurück — keine Funktionseinbuße,
nur weniger Präzision. Unter Windows funktioniert dieselbe Erkennung ohne
erhöhte Rechte. So oder so lässt sich der Wert über `[7] Edit RAM Frequency`
manuell eingeben oder korrigieren.

Das Menü zeigt System-Infos (CPU, Kerne, RAM, erkannte RAM-Frequenz) und die
aktuell gewählten Testeinstellungen, per Zifferntaste umschaltbar auf einen
der vordefinierten Presets:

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
[7] Edit RAM frequency (used by RefreshStr's tREFI probing)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[0] Start Test
[9] Exit
```

Im echten Terminal ist die Zeile des aktuell aktiven Presets (hier `[2]
Standard Test`) komplett grün hinterlegt — im obigen Text-Beispiel ohne
Farbunterstützung nicht sichtbar, aber im Menü selbst auf einen Blick
erkennbar, welches Preset gerade gewählt ist.


## Tests (Index 0–22, sortiert nach Härtegrad)

| #  | Name        | Was wird getestet |
|----|-------------|-------------------|
| 0  | DepChain    | Abhängige Lesekette — Fehler propagieren, ein Bitfehler bricht die gesamte Kette |
| 1  | PtrChase    | Zufälliges Pointer-Chasing — gestreute, unabhängige Reads mit hoher MLP, kein Prefetch möglich |
| 2  | RefreshStr  | tREFI-Grenzbereich-Stress — hier platziert, da laut User-Temperatur-Tracking das thermische Peak direkt nach DepChain/PtrChase liegt und Retention-Fehler temperaturabhängig sind |
| 3  | BitReversal | FFT-Bit-Reversal-Zugriffsmuster — stresst Adressbits und Dual-Channel-Interleave |
| 4  | RMWStorm    | Read-Modify-Write Sturm (XOR/ADD/AND/OR) — Cache-Coherency und Write-Combining |
| 5  | HammerStorm | Row-Hammer + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 6  | CacheEvict  | Organische LLC-Evictions ohne clflush — unkontrollierte Write-Back-Bursts |
| 7  | WriteStorm  | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 8  | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK, härtester der 5 FCLK-Tests: kombiniert Latenzkette + Cross-Thread-Konflikt) |
| 9  | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 10 | ShareStorm  | False-Sharing-Storm an Thread-Regionsgrenzen — MESI-Invalidierung über den Fabric (FCLK) |
| 11 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 12 | FabricFld   | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK, einfacher reiner Flood-Mechanismus, schwächer als FabChain/LLCThrash/ShareStorm) |
| 13 | ProdCons    | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK, ebenfalls einfacher Flood-Mechanismus) |
| 14 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 15 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 16 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 17 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 18 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 19 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 20 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 21 | Hammer      | Isolierter Row-Hammer-Aggressor-Stress — Refresh-Marginals ohne anderen Traffic |
| 22 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |

Die 5 FCLK-Tests (8, 9, 10, 12, 13) sind bewusst nicht mehr zusammenhängend
indiziert: die 3 härtesten (FabChain, LLCThrash, ShareStorm — jeweils zwei
Stressmechanismen gleichzeitig) liegen innerhalb der Quick & Dirty-Auswahl
(Tests 0-11), die 2 schwächeren reinen Flood-Tests (FabricFld, ProdCons)
dahinter.

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile neben Prozent, verbleibender
Zeit und dem Fehlerzähler **des aktuellen Tests** auch den aktuellen Durchsatz
in GB/s an — berechnet aus den tatsächlich pro Test gelesenen/geschriebenen
Bytes, nicht aus einer pauschalen Schätzung. Die Zahl variiert stark zwischen
Tests: latenzgebundene Tests (DepChain, PtrChase) zeigen bewusst niedrige
Werte, da sie auf Zufallszugriffe statt Durchsatz optimiert sind; reine
Bandbreiten-Tests (Random, WriteStorm) zeigen Werte nahe der tatsächlichen
Speicherbandbreite.

Damit die Anzeige während des Laufs nicht bei jedem Refresh springt, wird ein
gleitender Mittelwert der letzten 10 Messungen (alle ~500ms eine) angezeigt.
Die letzte Aktualisierung pro Test zeigt den **echten Durchschnitt** über die
komplette Testlaufzeit (Gesamt-Bytes ÷ Gesamt-Zeit, nicht nur die letzten 10
Samples) — dieser Wert steht zusätzlich in der `errorlog_*.log`-Datei im
Pro-Test-Block (`Bandwidth`, siehe unten), für Vergleiche zwischen Testläufen
oder Systemen ist das die belastbarere Zahl als die live springende Anzeige.

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem und tatsächlichem Wert, vermuteter Ursache und einem in 4 Unterkategorien (Timings/Voltages/Misc/Resistance) aufgeschlüsselten Lösungsvorschlag
- Eine zeitgestempelte `errorlog_DDMMYY_HHMM.log`-Datei im Unterordner `Errorlogs/` (wird beim Start automatisch angelegt, falls noch nicht vorhanden; sofort geflusht, überlebt Systemabsturz)
- Eine dazu passende `errorlog_DDMMYY_HHMM.csv` (`;`-getrennt, `,` als Dezimaltrennzeichen, CRLF-Zeilenenden) daneben mit der Pro-Test-Zusammenfassung (`Test;Errors;Speed`) für den direkten Import in eine Tabellenkalkulation — wird einmal am Laufende geschrieben, unabhängig von PASS/FAIL

Der Timestamp ermöglicht den Abgleich mit externer Logging-Software (z.B. Temperatur-Logger).

Zusätzlich schreibt das Programm nach **jedem** abgeschlossenen Test (unabhängig
vom Ergebnis) einen Block ins Log:
```
==================================================
Test       : DepChain
Duration   : 300 s
Bandwidth  : 42.81 GB/s
Errors     : 0
==================================================
```
Damit lässt sich der komplette Testlauf (Bandbreite pro Test, nicht nur im
Terminal sichtbar) im Nachhinein auswerten, z.B. in einer Tabellenkalkulation.
Die danebenliegende `errorlog_*.csv` (siehe oben) deckt dieselben Pro-Test-
Daten in einem echten, `;`-getrennten CSV-Format ab, direkt importierbar.

## Was der Test-Name bei einem Fehler verrät

Die "Lösung" ist in 4 Unterkategorien aufgeteilt. `-` bedeutet: für diesen
Test bisher kein Vorschlag in dieser Kategorie (kein Freitext-Feld leer
lassen wäre unübersichtlicher als ein klares "nichts hier").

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
| 8  | FabChain    | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 9  | LLCThrash   | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 10 | ShareStorm  | FCLK-Marginal — Retry-Kapazität überschritten | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 11 | BusTurn     | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - | - |
| 12 | FabricFld   | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
| 13 | ProdCons    | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | VDDCR_SOC erhöhen | FCLK-Takt senken | - |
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
- **Programmsprache:** Die sichtbare Ausgabe des Programms selbst (Menü,
  Fortschrittsanzeige, Hilfe, `[FAIL]`-Block inkl. Ursache/Lösungsvorschlag)
  ist seit v0.5.7 durchgehend auf Englisch, unabhängig davon, welche Sprache
  dieses README verwendet. Diese README bleibt bewusst auf Deutsch (Doku für
  deutschsprachige Leser), beschreibt aber ein englischsprachiges Programm.
- Reihenfolge: jeder Pass läuft Test 0–22 komplett durch, dann beginnt Pass 2 —
  thermische Coverage ist damit gewährleistet (spätere Passes laufen auf warmen DIMMs)
- RefreshStr (Test 2) läuft bewusst direkt nach DepChain/PtrChase — laut
  User-Temperatur-Tracking liegt das thermische Peak dort, nicht in der
  Suiten-Mitte wie ursprünglich angenommen; Retention-Fehler sind
  temperaturabhängig (korrigierter Hinweis, war hier bis v0.5.0 noch mit dem
  alten Index 12/"Mitte" aus der Zeit vor der 0.4.9-Umsortierung stehengeblieben)
- **Fixe Stress-Fenster (seit v0.5.0):** Hammer, HammerStorm, BankConfl und
  RowCross arbeiten unabhängig von der eingestellten Puffergröße in einem
  festen 64-MiB-Fenster (RefreshStr in 4 MiB), das für die komplette
  Testdauer stabil bleibt, statt einmal komplett durch den (bei großem RAM
  oft mehrere GB großen) Thread-Puffer zu sweepen. Hintergrund: TM5/anta777
  ("Ryzen3D DDR5", "Absolut") allokiert zwar ebenfalls ~85-90% des
  verfügbaren RAM, arbeitet innerhalb dieser Allokation aber mit einem
  festen, viel kleineren Fenster ("Testing Window Size (Mb)=1024" in beiden
  Configs) — die Wiederholrate auf denselben physischen Zellen ist es, die
  Retention-/Coupling-/Marginal-Timing-Fehler überhaupt sichtbar macht. Bei
  vollem Sweep über einen Multi-GB-Puffer wurde jede Row/Bank-Kombination
  nur ein einziges Mal für Sekundenbruchteile angefasst; Coverage über den
  gesamten Puffer entsteht jetzt über verschiedene Passes (neuer Seed →
  neues Fenster) statt innerhalb eines einzelnen Testlaufs. Niedrige GB/s-
  Werte bei diesen Tests sind dadurch normal, kein Bug.
- **Windows:** administrative Rechte werden nicht zwingend benötigt, aber
  empfohlen (größerer nutzbarer Testpuffer, ansonsten begrenzt Windows das
  Working Set des Prozesses stärker). Große Buffer (mehrere GiB) werden über
  `VirtualAlloc` reserviert und committet — kein Huge-Pages-Support wie unter
  Linux (`MADV_HUGEPAGE`), da das unter Windows `SeLockMemoryPrivilege`
  voraussetzen würde. **Row-/Bank-Adjazenz (Hammer, HammerStorm, BankConfl,
  RowCross)**: `DRAM_ROW = 4096` setzt voraus, dass benachbarte virtuelle
  Adressen auch physisch benachbarte DRAM-Zellen sind — ohne Huge Pages gilt
  das nicht, jede normale 4-KiB-Page kann an einer beliebigen physischen
  Adresse liegen. Diese vier Tests treffen unter Windows dadurch nicht
  zuverlässig dieselben physischen Row-/Bank-Grenzen wie unter Linux mit
  Transparent Huge Pages; Testtiefe/-verhalten ist ansonsten identisch zu
  Linux.
