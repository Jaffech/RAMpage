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

**Linux (per Makefile, empfohlen):**
```bash
make
```
Baut `rampage` im aktuellen Ordner. `make clean` räumt auf, `make install`
kopiert nach `/usr/local/bin/`.

**Linux (manuell, ohne Makefile):**
```bash
gcc -O2 -march=native -Wall -Wextra -std=c11 -o rampage rampage.c -lpthread -lm
```

**Windows (Cross-Compile unter Linux mit MinGW-w64):**
```bash
sudo apt install gcc-mingw-w64-x86-64
x86_64-w64-mingw32-windres rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -o rampage.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```
`rampage.rc` (referenziert `rampage.ico`) bindet das Programm-Icon in die
`.exe` ein — beide Dateien liegen im Repo bei. `-ladvapi32` wird für das
interaktive Startmenü benötigt (liest den CPU-Modellnamen aus der Registry).
`-static` bindet `libwinpthread` fest ein — die `.exe` ist damit eigenständig
lauffähig, ohne dass Nutzer zusätzliche DLLs installieren müssen. Für native
Builds direkt unter Windows funktioniert auch MSYS2/MinGW-w64 mit demselben
Befehl. Der Windows-Build ist bewusst nicht im Makefile — er wird nicht
parallel zur Linux-Version gepflegt, sondern nur bei Bedarf einmalig erzeugt.

## Verwendung

**Ohne Argumente**: interaktives Startmenü (Linux & Windows identisch) —
zeigt System-Infos (CPU, Kerne, RAM) und die aktuell gewählten
Testeinstellungen, per Zifferntaste umschaltbar auf einen der
vordefinierten Presets, ohne die CLI-Flags von Hand eintippen zu müssen:

```
Actual Testsettings
  Preset         : Standard Test
  RAM Usage      : 90%
  Time/Test      : 300s
  Iterations     : 2
  Tests selected : 23 / 23
  Est. total     : ~230 min

[1] Quick Test         Est. Time: 1.0h   Tests 0-11        Time/Test: 300s  Iterations: 1
[2] Standard Test      Est. Time: 3.8h   Tests 0-22        Time/Test: 300s  Iterations: 2
[3] Overnight Burn-In  Est. Time: 11.5h  Tests 0-22        Time/Test: 600s  Iterations: 3
[4] FCLK Tests         Est. Time: 25m    Tests 7-11        Time/Test: 300s  Iterations: 1
[5] Non-FCLK Tests     Est. Time: 1.5h   Tests 0-6,12-22   Time/Test: 300s  Iterations: 1
[6] List available tests
[7] Edit settings (RAM%/Time per Test/Iterations/Tests)
[8] Help
[0] Start Test
[9] Exit
```

Presets `[1]`–`[5]` setzen nur die Konfiguration (mehrfach wechselbar,
bevor man startet) — die Settings-Anzeige aktualisiert sich live, und die
Preset-Zeilen selbst zeigen bereits konsistent geschätzte Gesamtzeit,
Testbereich, Time/Test und Iterationen. `[7]` öffnet einen kleinen
Assistenten, der der Reihe nach RAM-Nutzung, Time/Test, Iterationen und
Test-Indizes abfragt — Enter behält jeweils den aktuellen Wert, bei den
Test-Indizes ist zusätzlich `all` als Kurzform für alle 23 Tests möglich.
`[0]` startet den Testlauf mit der aktuell angezeigten Konfiguration,
`[9]` beendet ohne zu testen. Sobald irgendein Flag übergeben wird (auch
nur `-h` oder `-l`), erscheint das Menü **nicht** — Skripte und
Automation, die feste Parameter übergeben, verhalten sich unverändert.

**Mit Argumenten**: klassischer CLI-Betrieb, wie gewohnt:

```
sudo ./rampage [Optionen]          (Linux)
rampage.exe [Optionen]             (Windows, als Administrator empfohlen)

Optionen:
  -m <%>    % des freien RAMs (Standard: 90)
  -t <n>    Threads (Standard: Anzahl logischer CPUs)
  -p <n>    Durchläufe – komplette Testsuiten (Standard: 2)
  -d <sec>  Sekunden pro Test pro Durchlauf (Standard: 300 = 5 min)
  -T <list> Kommagetrennte Test-Indizes (0–22, Standard: alle)
  -l        Verfügbare Tests auflisten
  -h        Hilfe
```

### Empfohlene Läufe

**Schnelltest – nur die 12 härtesten Tests (~60 min):**
```bash
sudo ./rampage -d 300 -T 0,1,2,3,4,5,6,7,8,9,10,11
```

**Standardtest – alle Tests, 2 Passes (~3,8 h):**
```bash
sudo ./rampage
```

**Overnight-Burnin (~11,5 h):**
```bash
sudo ./rampage -p 3 -d 600
```

**Nur FCLK-Tests (~25 min):**
```bash
sudo ./rampage -d 300 -T 7,8,9,10,11
```

## Tests (Index 0–22, sortiert nach Härtegrad)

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
| 9  | FabChain    | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |
| 10 | LLCThrash   | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 11 | ShareStorm  | False-Sharing-Storm an Thread-Regionsgrenzen — MESI-Invalidierung über den Fabric (FCLK) |
| 12 | RefreshStr  | tREFI-Grenzbereich-Stress — temperaturrelevant, Refresh-Marginals |
| 13 | BusTurn     | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 14 | RdRdStr     | Verschränkte Cross-Region-Reads — tRDRD_SC / tRDRD_SD / tRDRD_DD |
| 15 | WrWrStr     | Verschränkte Cross-Region-Writes — tWRWR_SC / tWRWR_SD / tWRWR_DD |
| 16 | BankConfl   | DRAM-Bank-Konflikt-Stress — tRC/tRAS/tRP unter kontinuierlicher Konflikt-Last |
| 17 | TLBStress   | TLB-Thrashing + Page-Walk-IMC-Last — 4K-Page-Stride mit zufälliger Lesereihenfolge |
| 18 | SeqStorm    | NT-Store-Burst + Flush — IMC-Write-Buffer und tRFC unter Volllast |
| 19 | RowCross    | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 20 | TwoLane     | Dual-Buffer-Interleave — DDR5 Sub-Channel-IMC (2×32 bit) |
| 21 | Hammer      | Isolierter Row-Hammer-Aggressor-Stress — Refresh-Marginals ohne anderen Traffic |
| 22 | Random      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile neben Prozent, verbleibender
Zeit und Fehlerzähler auch den aktuellen Durchsatz in GB/s an — berechnet aus
den tatsächlich pro Test gelesenen/geschriebenen Bytes, nicht aus einer
pauschalen Schätzung. Die Zahl variiert stark zwischen Tests: latenzgebundene
Tests (DepChain, PtrChase) zeigen bewusst niedrige Werte, da sie auf
Zufallszugriffe statt Durchsatz optimiert sind; reine Bandbreiten-Tests
(Random, WriteStorm) zeigen Werte nahe der tatsächlichen Speicherbandbreite.

Damit die Anzeige während des Laufs nicht bei jedem Refresh springt, wird ein
gleitender Mittelwert der letzten 10 Messungen (alle ~500ms eine) angezeigt.
Nach Abschluss eines Tests erscheint zusätzlich eine Zeile
`Ø X.X GB/s über Ys` — das ist der echte Durchschnitt über die komplette
Testlaufzeit (Gesamt-Bytes ÷ Gesamt-Zeit), nicht nur über die letzten 10
Samples. Für Vergleiche zwischen Testläufen oder Systemen ist dieser
Ø-Wert die belastbarere Zahl.

## Fehlerverhalten

Das Programm bricht beim **ersten Fehler sofort ab** — kein unkontrolliertes
Weiterschreiben bei instabilem RAM. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem und tatsächlichem Wert, vermuteter Ursache und einem in 4 Unterkategorien (Timings/Voltages/Misc/Resistance) aufgeschlüsselten Lösungsvorschlag
- `rampage_errors.log` im aktuellen Verzeichnis (sofort geflusht, überlebt Systemabsturz)

Der Timestamp ermöglicht den Abgleich mit externer Logging-Software (z.B. Temperatur-Logger).

## Was der Test-Name bei einem Fehler verrät

Die "Lösung" ist in 4 Unterkategorien aufgeteilt. `-` bedeutet: für diesen
Test bisher kein Vorschlag in dieser Kategorie (kein Freitext-Feld leer
lassen wäre unübersichtlicher als ein klares "nichts hier").

| #  | Test        | Wahrscheinliche Ursache | Timings | Voltages | Misc | Resistance |
|----|-------------|--------------------------|---------|----------|------|------------|
| 0  | DepChain    | Primäre Timings (tCL, tRCD) zu eng — Latenz-Marginal | tCL +2 (DDR5 nur gerade Werte, AM4 nur mit GDM off) und tRCD +1 | - | - | - |
| 1  | PtrChase    | Primäre Timings (tCL, tRCD) zu eng — Latenz-Marginal | tCL +2 (DDR5 nur gerade Werte, AM4 nur mit GDM off) und tRCD +1 | - | - | - |
| 2  | BitReversal | Adressbit-Fehler, Dual-Channel-Interleave-Problem | tRRD_S/tRRD_L +1 und tFAW +4 (tFAW hängt von tRRD ab) | VDDIO_MEM/VDDQ leicht erhöhen | - | - |
| 3  | RMWStorm    | Write-Combining-Buffer-Fehler, tWR zu eng | tWR in 6er-Schritten lockern (z.B. 48 → 54 → 60) | - | - | - |
| 4  | HammerStorm | IMC-Command-Queue-Überlauf, tRRD zu eng | tRRD_S / tRRD_L +1 und tFAW +4 | - | - | - |
| 5  | CacheEvict  | Write-Back-Timing-Problem, tWTR zu eng | tWTR_S / tWTR_L +1 | - | - | - |
| 6  | WriteStorm  | tWR / tWTR zu eng, IMC-Write-Queue-Überlauf | tWR in 6er-Schritten lockern (z.B. 48 → 54 → 60), danach tWTR_S / tWTR_L +1 | - | - | - |
| 7  | FabricFld   | FCLK-Marginal — Infinity Fabric instabil oder in Fehlerkorrektur | - | SoC-Spannung (VDDCR_SOC) erhöhen | FCLK-Takt senken | - |
| 8  | ProdCons    | FCLK-Marginal — Infinity Fabric instabil oder in Fehlerkorrektur | - | SoC-Spannung (VDDCR_SOC) erhöhen | FCLK-Takt senken | - |
| 9  | FabChain    | FCLK-Marginal — Retry-Kapazität des Fabric überschritten | - | SoC-Spannung (VDDCR_SOC) erhöhen | FCLK-Takt senken | - |
| 10 | LLCThrash   | FCLK-Marginal — Retry-Kapazität des Fabric überschritten | - | SoC-Spannung (VDDCR_SOC) erhöhen | FCLK-Takt senken | - |
| 11 | ShareStorm  | FCLK-Marginal — Retry-Kapazität des Fabric überschritten | - | SoC-Spannung (VDDCR_SOC) erhöhen | FCLK-Takt senken | - |
| 12 | RefreshStr  | tREFI zu aggressiv, Retention-Problem (temperaturabhängig) | tREFI senken (häufigerer Refresh = stabiler) | - | RAM-Temperatur senken (Airflow) | - |
| 13 | BusTurn     | tRDWR / tWRRD zu eng — Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +1 | - | - | - |
| 14 | RdRdStr     | tRDRD_SC / tRDRD_SD / tRDRD_DD zu eng | tRDRD_SC / tRDRD_SCL / tRDRD_SD / tRDRD_DD +1 | - | - | - |
| 15 | WrWrStr     | tWRWR_SC / tWRWR_SD / tWRWR_DD zu eng | tWRWR_SC / tWRWR_SCL / tWRWR_SD / tWRWR_DD +1 | - | - | - |
| 16 | BankConfl   | tRC / tRAS / tRP zu eng unter Bank-Konflikt-Last | tRP / tRAS +1 und tRC +1/2 (tRC = tRAS + tRP) | - | - | - |
| 17 | TLBStress   | Allgemeine Datenkorruption unter kombiniertem Page-Walk + Datenzugriff | Primäre Timings lockern (tCL/tRCD/tRP) | VDD/VDDQ leicht erhöhen | - | - |
| 18 | SeqStorm    | tRFC zu eng, IMC-Write-Buffer-Überlauf | tRFC +15 (bei 6000 MT/s ca. 5 ns) — bei Hynix-Chips mit 120–160ns Basis meist unproblematisch | - | - | - |
| 19 | RowCross    | tRAS / tRC / tRRD_S zu aggressiv | tRAS / tRC / tRRD_S +1, ggf. zusätzlich tFAW +4 | - | - | - |
| 20 | TwoLane     | Dual-Channel-Synchronisation, Sub-Channel-Timing | Sub-Channel-Timings angleichen | VDDQ/VDDIO_MEM leicht erhöhen | - | - |
| 21 | Hammer      | Refresh-Marginal, tREFI zu aggressiv | tREFI senken (häufigerer Refresh = stabiler) | - | RAM-Temperatur senken (Airflow) | - |
| 22 | Random      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - | - |


## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM oder FCLK instabil)

## Hinweise

- Root ist nicht zwingend erforderlich, wird aber empfohlen (größerer Testpuffer)
- Alle anderen speicherintensiven Anwendungen vorher schließen
- Reihenfolge: jeder Pass läuft Test 0–22 komplett durch, dann beginnt Pass 2 —
  thermische Coverage ist damit gewährleistet (spätere Passes laufen auf warmen DIMMs)
- RefreshStr (Test 12) ist bewusst in der Mitte platziert — greift bei warmem RAM
  besser als kalt, da Retention-Fehler temperaturabhängig sind
- **Windows:** administrative Rechte werden nicht zwingend benötigt, aber
  empfohlen (größerer nutzbarer Testpuffer, ansonsten begrenzt Windows das
  Working Set des Prozesses stärker). Große Buffer (mehrere GiB) werden über
  `VirtualAlloc` reserviert und committet — kein Huge-Pages-Support wie unter
  Linux (`MADV_HUGEPAGE`), da das unter Windows `SeLockMemoryPrivilege`
  voraussetzen würde. Testtiefe/-verhalten ist ansonsten identisch zu Linux.
