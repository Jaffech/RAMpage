<p align="center">
  <img src="../assets/RAMpage.png" alt="RAMpage Logo" width="500">
</p>

# RAMpage – RAM Stability Tester for Linux & Windows

Aggressiver userspace RAM-Stabilitätstest, inspiriert von der Härte der
TestMem5 "DDR5 Ryzen3D"-Konfiguration. Zielt auf y-cruncher-ähnliche
Testtiefe ab mit abhängigen Zugriffsmustern, FFT-Patterns, IMC-Stress
und Infinity-Fabric-spezifischen Tests (FCLK). Läuft nativ unter Linux
und Windows (identische Test-Logik, gleiche Ergebnisse).

RAMpage ist primär für **Ryzen**-CPUs entwickelt. Intel-CPUs werden für den
Test der DRAM-Timings ebenfalls unterstützt, die FCLK-Tests (FalseShare,
ProdCons, CCDCross, FabricFlood, BidirectFabric, SharedChain) zielen aber auf den AMD
Infinity Fabric und sagen auf Intel nicht dasselbe aus wie auf Ryzen.

## Verwendung

Das Binary für die eigene Plattform aus den Releases laden — je eine Datei,
nichts zu installieren:

```
./RAMpage_v<version>      (Linux)
RAMpage_v<version>.exe  (Windows)
```

Einzige CPU-Voraussetzung ist **AVX2**: jedes AMD Zen (Ryzen 1000 und neuer)
und jedes Intel ab Haswell (2013). Auf allem Älteren stirbt das Binary beim
Start mit einer Illegal-Instruction-Ausnahme.

Unter Linux ist kein root nötig — RAMpage nutzt nur normale `mmap`-Seiten.
`sudo` vermeiden: der Prozess kann dann an einem Pseudo-Terminal-Relay hängen,
was unter der hier typischen Last die Live-Fortschrittszeile verunstalten kann.
Unter Windows fordert das Programm per UAC-Prompt Administratorrechte an
(größerer nutzbarer Puffer). Alle anderen speicherintensiven Anwendungen vorher
schließen.

Die Windows-`.exe` ist **nicht code-signiert** (ein Zertifikat kostet Geld).
Windows SmartScreen kann deshalb beim ersten Start warnen („Weitere
Informationen“ → „Trotzdem ausführen“), und Virenscanner können sie fälschlich
melden — ein statisch gelinktes Speicher-Stresstool, das Administratorrechte
anfordert, sieht für Heuristiken verdächtig aus. Der komplette Quellcode liegt
in diesem Repository; das Binary lässt sich selbst bauen (siehe *Build*).

Die RAM-Frequenz wird nicht automatisch erkannt (die SMBIOS-/DMI-Reader
lieferten auf manchen Systemen falsche Werte). Über `[7]` lässt sie sich
manuell eingeben; sie steht nur im Log-Kopf. HotRetain braucht keine Eingabe:
seine Zellen ruhen vier Refresh-Fenster der Obergrenze (tREFW = 8192 × tREFI
bei 65535 nCK und 5600 MT/s, 0,77 s), das deckt jede AM5-Einstellung ab.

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
[7] Edit RAM frequency (for the log header)
[8] Edit settings (RAM%/Time per Test/Iterations/Tests)
[9] Sound: OFF
[10] Full coverage: OFF (check README for details)
[11] Save current test profile
[12] Load test profile
[0] Start Test
```

`[9]` schaltet Signaltöne ein (standardmäßig aus): zwei kurze hohe Piepser je
fehlgeschlagenem Test, eine Melodie hoch-hoch-tief-hoch-hoch dreimal am Ende
eines fehlgeschlagenen Laufs und ein aufsteigendes C-E-G-C-Arpeggio am Ende
eines vollständigen Laufs mit 0 Fehlern (nicht nach Abbruch). Ohne Mainboard-Buzzer spielen
stattdessen die Systemsounds (Fehlersound zweimal je fehlgeschlagenem Test,
dreimal am Ende eines fehlgeschlagenen Laufs, ein „complete"-Sound bei
sauberem Lauf). Unter Windows piept der
Mainboard-Buzzer, wenn `inpoutx64.dll` neben der `.exe` liegt (nicht
mitgeliefert; braucht Adminrechte und deaktivierte Speicher-Integrität), sonst
spielt Windows die Systemsounds. Unter Linux wird `pcspkr` genutzt, falls
schreibbar (root oder Gruppe `input`), sonst die Terminal-Bell und, falls installiert, die freedesktop-Sounds. Die Menüzeile
zeigt, welcher Weg aktiv ist.

`[10]` schaltet den Full-Coverage-Modus ein (standardmäßig aus, mit jedem
Preset kombinierbar). Elf Tests arbeiten je Aufruf nur auf einem Fenster
ihres Puffers (64 MiB; RandomRowMix 256 MiB, DependentChain und
PointerChase 512 MiB, AddrBitReverse der größte passende Zweierpotenz-Block, 2 GiB bei
3,4 GiB je Thread): ActBurst, RowHopping, FullRowConflict, RowActSweep,
PMICLoadStep, PartialWrite, RandomRowMix, DependentChain, PointerChase, AddrBitReverse und QueueOverflow
(siehe *Fixe Stress-Fenster* unten). Normalerweise bleibt so ein Test je
Aufruf auf einer Fensterlage und erreicht den Rest des Puffers nur über
weitere Passes — nach einem Overnight-Lauf rund 10 % je 64-MiB-Test. Mit dem
Modus wandert das Fenster kachelweise durch den ganzen Thread-Puffer, jede
Kachel bekommt denselben Anteil von Time/Test, ein einziger Pass deckt damit
100 % ab — auf Kosten von weniger Wiederholungen je Row. Alle übrigen Tests
fassen ohnehin in jeder Iteration 100 % des Puffers an; für sie ändert der
Schalter nichts.

Die Gesamtdauer ändert sich nicht, Time/Test wird nur aufgeteilt. Beispiel:
2×32 GiB bei 90 % RAM und 16 Threads sind rund 3,4 GiB je Thread, ein
64-MiB-Test läuft damit über etwa 55 Kacheln; bei 150 s Time/Test sind das
etwa 2,7 s je Kachel statt 150 s auf einem Fenster.

Faustregel: einschalten, wenn ortsgebundene Defekte irgendwo im Puffer gefunden
werden sollen (dann Time/Test großzügig wählen); aus lassen, wenn es um
möglichst viele Wiederholungen auf denselben Zellen geht — das macht
Timing- und Retention-Grenzfehler sichtbar.

Die Ergebnistabelle bekommt eine Spalte *Coverage* (schlechtester Pass je
Test); unter 100 % heißt: Iterationen länger als der Anteil je Kachel —
Time/Test erhöhen — oder ein Aufruf, der am ersten Fehler abgebrochen wurde
(in derselben Zeile steht dann ein Fehler, der Wert sagt nichts über
Time/Test). QueueOverflow zeigt immer 75 %: Sein Aggressor-Viertel wird in
diesem Pass nicht geprüft, wandert aber mit jedem Pass weiter, nach zwei
Passes ist jede Adresse geprüft.

`[11]` speichert die aktuelle Testkonfiguration (RAM %, Time/Test, Iterations,
Testauswahl und Reihenfolge) als benanntes Profil, `[12]` lädt eines wieder.
Profile liegen als einfache `key=value`-Textdateien im Ordner `Profiles/` neben
dem Programm und lassen sich so weitergeben. Namen: Buchstaben, Ziffern, `_`,
`-`, `.` (bis 32 Zeichen). RAM-Frequenz (`[7]`) und die Schalter `[9]`/`[10]`
gehören nicht zum Profil.

**Größenskalierung.** Die Presets sind auf etwa 3,5 GiB Puffer je Thread
ausgelegt (2×32 GiB, 16 Threads). Ab etwa 5,25 GiB je Thread besuchen die
Fenstertests *k* Fensterlagen je Aufruf und laufen *k* × Time/Test, jede Lage
mit der vollen Time/Test (Härte und Abdeckung je Pass bleiben die der
Referenz). *k* ist der Puffer je Thread geteilt durch 3,5 GiB, gerundet
(2×64 GiB mit 16 Threads: ×2). AddrBitReverse und RdRdStress skalieren mit, weil ihre
Iterationsdauer mit dem Puffer wächst. Menü, Banner und Log zeigen den Faktor,
Est. total rechnet ihn ein.

## Tests (Index 0–29, sortiert nach Härtegrad)

Die Reihenfolge beruht auf Messung (Row-Activate-Zähler, Loaded-Latency-Sonde,
Miss-Queue-Belegung, Store-Queue-Sättigung, Uncore-Leistung), sortiert nach
gemessener Last, gewichtet damit, wie einzigartig ein Test seinen
Fehlermechanismus abdeckt. Drei Tests (SSOToggle, PMICLoadStep, ActBurst) stehen
höher, als ihre Zahlen allein hergeben, weil ihre Belastung für keinen
verfügbaren Zähler sichtbar ist.

| #  | Name            | Was wird getestet |
|----|-----------------|-------------------|
| 0  | LLCEvict        | Organische LLC-Evictions ohne clflush — eine Pufferhälfte wird blockweise geprüft, während die andere neu geschrieben wird; Prüf-Reads, RFOs und Write-Backs überlappen |
| 1  | PartialWrite    | Partielle NT-Stores — der Controller liest die Line und schreibt sie voll zurück, ein Write→Read-Wechsel je Line (tWTR_L) |
| 2  | RdRdStress      | Zufalls-Reads ganzer Lines über vier Regionen, acht Leserunden je Schreibdurchgang — Activate-lastig, tRCD / tRP / tRAS |
| 3  | DependentChain  | Abhängige Kette über Lines (ein Zeigerwort, sieben Prüfwörter) nach gestreutem Schreibdurchgang — immer nur ein Read unterwegs |
| 4  | PointerChase    | Gestreuter Schreibdurchgang, danach unabhängige Reads ganzer Lines in permutierter Reihenfolge |
| 5  | TLBWalk         | Sequentiell schreiben, dann je 4K-Seite ein Wort in Zufallsreihenfolge zurücklesen (kein Page-Walk-Test: der Puffer liegt auf Huge Pages) |
| 6  | AddrBitReverse  | Bit-Reversal-Zugriffsfolge — Reads ganzer Lines, danach gestreute Stores, die je einen DRAM-Read plus vollen Write kosten (sehr hohe Activate-Rate) |
| 7  | SSOToggle       | Worst-Case-Schaltmuster auf dem DQ-Bus — volle Umschaltrate, Vollhub-Stromsprung, Crosstalk-Opferleitung, Schachbrett |
| 8  | RMWStorm        | Gelocktes Read-Modify-Write (XOR/ADD/AND) auf jedem Wort, thread-lokal — am DRAM ein Read und ein Write-back je Line |
| 9  | SubChannelPair  | Zwei verschränkte Zufallsdaten-Ströme je Thread über die beiden Hälften seines Abschnitts (trotz des Namens kein gezielter Sub-Channel-Test) |
| 10 | RandomRowMix    | Zufalls-Reads plus gestreute 8-Byte-Stores (je ein DRAM-Read plus voller Write) über vier Regionen — höchste Activate-Rate der Suite (bis v0.12.0 WrWrStress) |
| 11 | SameBankCycle   | Row-Konflikte innerhalb EINER Bank — tRP / tRAS / tRC auf **gemessenen** Same-Bank-Adressen |
| 12 | RowActSweep     | Eine Cache-Line je Row, geleert und zurückgelesen — hohe Activate-Rate und VPP-Strom, bankparallel (bis v0.12.0 FourActWindow) |
| 13 | FalseShare      | False Sharing auf einer festen Arena von doppelter L3-Größe — acht Threads je Line; auf einer CPU mit einem CCD vor allem ein DRAM-Test mit sehr hoher Wiederholrate auf denselben Zellen |
| 14 | HotRetain       | Retention bei voller Hitze — feste Muster ruhen vier Refresh-Fenster, während die andere Pufferhälfte gestreamt wird |
| 15 | ProdCons        | Producer/Consumer Coherency-Storm — Fabric-Invalidierungen (FCLK) |
| 16 | CCDCross        | Coherency-Sturm über die CCD-Grenze — jeder Transfer zwangsläufig über IOD/Fabric (FCLK, nur Multi-CCD) |
| 17 | FullRowConflict | Paare aus 4K-Rows mit inversen Mustern, der Row-Versatz wandert alle 16 Iterationen — auf dem gemessenen AM5-Mapping liegen die Paare nicht in derselben Bank |
| 18 | RandomData      | Pseudo-zufällige Datenmuster, neuer Seed jede Iteration |
| 19 | PMICLoadStep    | Getaktete Lastsprünge (1–20 kHz Sweep) — Spannungseinbruch, wenn der Regler nicht folgen kann |
| 20 | RowHopping      | Cross-Row-Aktivierungen — stresst tRAS, tRC, tRRD_S/tRRD_L |
| 21 | WriteFlood      | NT-Store Write-Queue-Flood — tWR unter maximalem Schreibdruck |
| 22 | FabricFlood     | Parallele zufällige Cache-Line-Requests — Infinity Fabric Flood (FCLK) |
| 23 | ActBurst        | Maximale Activate-/Precharge-Rate auf einer GEMESSENEN Bank, plus Verifikation der Zellen dieser Bank |
| 24 | SoakRetain      | Retention-Soak über Sekunden — schwache Zellen, die erst weit nach einem tREFI-Fenster kippen |
| 25 | QueueOverflow   | Row-Konflikte auf gemessenem Bank-Set + simultaner Random-Write — maximaler IMC-Command-Queue-Stress |
| 26 | BidirectFabric  | Simultaner LLC-Eviction + NT-Write-Flood — bidirektionaler Fabric-Stress (FCLK) |
| 27 | BusTurnaround   | Read↔Write Bus-Turnaround-Stress — tRDWR / tWRRD |
| 28 | NTBurstFlush    | NT-Store-Schreibflut mit invertiertem Durchgang — dieselbe Last wie WriteFlood, eine zweite Laufzeit dafür (kein Flush, kein Refresh-Bezug) |
| 29 | SharedChain     | Abhängige Ketten durch geteilte Region — Fabric Retry-Stress (FCLK) |

Die 6 FCLK-Tests (13, 15, 16, 22, 26, 29) teilen sich einen Belastungsmechanismus,
daher zieht die Einzigartigkeits-Gewichtung sie in der Reihenfolge weit
auseinander.

Quick & Dirty ist eine explizite Liste von 15 Tests — 0-4, 6-10, 12-14 plus
WriteFlood (21) und BidirectFabric (26) — und läuft nach gemessener Erkennungsrate
statt nach Index, damit der erste FAIL früh kommt. Enthalten sind zwei
FCLK-Tests (FalseShare, BidirectFabric) plus der tREFI-Test HotRetain; TLBWalk
und ProdCons fehlen, weil sie im gesamten Errorlog-Bestand nie etwas gefunden
haben. Alle anderen Presets laufen in Indexreihenfolge (die gemessene
Härtesortierung).

Auf Single-CCD-CPUs meldet sich CCDCross als SKIP ab (Grund in Ergebnistabelle,
Log und CSV); er wird nicht stillschweigend durch einen schwächeren Test ersetzt.

Die Index-Zuordnung hat sich in v0.7.3, v0.8.0, v0.8.1, v0.8.2 und v0.9.1
geändert. Logs und Ergebnis-CSVs führen den Test*namen* und bleiben damit
versionsübergreifend vergleichbar — nur von Hand notierte Index-Auswahlen
bezeichnen danach andere Tests.

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile Prozent, verbleibende
Zeit, den Fehlerzähler des aktuellen Tests und den Durchsatz in GB/s (ein
gleitender Mittelwert, ca. alle 500 ms aktualisiert). Der letzte Wert pro
Test ist der echte Durchschnitt über die komplette Laufzeit (Gesamt-Bytes ÷
Gesamt-Zeit) und steht auch im Log unter `Throughput` — für Vergleiche
zwischen Läufen ist er belastbarer als die live springende Anzeige.

Mit **Q** lassen sich alle Tests abbrechen (Strg+C geht ebenso). Der Lauf endet
dann mit den RESULTS aller bis dahin gelaufenen Tests und wird im Log als
abgebrochen vermerkt.

Nach jedem Lauf, ob fertig oder abgebrochen, fragt das Programm `Return to menu
[y/n]?`: `y` führt mit den Einstellungen dieses Laufs zurück ins Menü, `n`
beendet es (und schließt das Fenster, wenn es per Doppelklick geöffnet wurde).

**Das ist keine Speicherbandbreite und nicht mit AIDA64 & Co. vergleichbar.**
Es ist die Datenmenge, die der Testcode angefordert hat (Lesen + Schreiben, alle
Threads), geteilt durch die Wanduhrzeit — inklusive Setup, Verifikation, Flushes
und Wartezeiten. Die Tests sind darauf ausgelegt, den Speicher zu fordern, nicht
schnell zu sein; niedrige Werte sind erwartet. Typische Werte auf einem 9800X3D
mit 8 Threads bei 6000 MT/s:

- Abhängige Ketten und latenzgebundene Tests (SharedChain, BusTurnaround):
  konstruktionsbedingt rund 1 GB/s.
- Gestreute Writes, Teil-Writes, Row-Konflikte, Bank-/Row-Wechsel (DependentChain,
  PointerChase, PartialWrite, RandomRowMix, AddrBitReverse, SameBankCycle, ActBurst,
  FullRowConflict): wenige bis etwa 10 GB/s. Bei den Row-Aktivierungs-Tests ist die
  Kennzahl die Aktivierungsrate.
- Alle übrigen (LLCEvict, RdRdStress, SSOToggle, SubChannelPair, WriteFlood,
  NTBurstFlush, RandomData, ...): grob 15–60 GB/s.

Der Wert hängt von der Threadzahl ab und zählt, was der Code angefasst hat,
nicht was über den DRAM-Bus lief — Cache-Treffer blähen ihn auf. Er taugt als
grober Gesundheitsindikator je Test, nicht als Spezifikation.

Die Restzeit je Test (`Xs left`) gilt nur für diesen Test. Nach jedem
abgeschlossenen Test zeigt `Run remaining : Xh Ym  (ETA HH:MM)`, was vom
gesamten Lauf noch übrig ist (einmalig auch am Anfang als `Est. finish`). Die
Schätzung beruht auf der konfigurierten Testanzahl/-dauer; ein übersprungener
Test macht den Lauf früher fertig.

## Fehlerverhalten

Beim ersten Fehler bricht das Programm **den betroffenen Test sofort ab** und
macht mit dem nächsten weiter. Ein Fehler entscheidet diesen Test; der Rest
des Laufs zeigt, welche weiteren Tests mit derselben Einstellung scheitern.
**Q** beendet den ganzen Lauf. Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem/tatsächlichem Wert, vermuteter Ursache und Lösungsvorschlag (Timings/Voltages/Misc)
- Eine zeitgestempelte `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (automatisch angelegt; sofort geflusht, überlebt Systemabsturz)
- Eine dazu passende `errorlog_DDMMYY_HHMM.csv` (`;`-getrennt, `,` als Dezimaltrennzeichen, CRLF) mit der Pro-Test-Zusammenfassung (`Test;Errors;Speed`), einmal am Laufende geschrieben, unabhängig von PASS/FAIL
- Ein weiterer Lauf in derselben Minute bekommt `_2`, `_3`, … angehängt (`errorlog_DDMMYY_HHMM_2.log`), statt den ersten zu überschreiben

Beide Dateien beginnen mit einem Kopf aus RAMpage-Version, Plattform,
CPU/RAM/Cache, der DRAM-Angabe aus `[7]` und der kompletten Laufkonfiguration
(in der CSV als `#`-Kommentarzeilen), damit Logs mehrerer Maschinen und
Versionen zuordenbar bleiben. Die Timestamps ermöglichen den Abgleich mit
externer Logging-Software (z.B. Temperatur-Logger).

Ein manueller Abbruch (Q, Strg+C, Schließen des Fensters) schreibt eine
`ABORTED:`-Zeile mit Auslöser, Pass, Test und Laufzeit; die `RESULT:`-Zeile
endet dann auf `aborted`. Erreicht ein Lauf sein Ende nicht (Freeze, Reboot,
BSOD), bricht das Log ohne `RESULT:`-Zeile und DQ-Analyse ab. Der nächste Start
baut die Analyse aus den `ERROR`-Zeilen des neuesten Logs nach, zeigt sie im
Menü und hängt sie einmalig an dieses Log an.

Zusätzlich schreibt das Programm nach **jedem** abgeschlossenen Test
(unabhängig vom Ergebnis) einen Block ins Log:
```
==================================================
Test       : DependentChain
Duration   : 150 s
Throughput : 42.81 GB/s
Errors     : 0
==================================================
```

## Was der Test-Name bei einem Fehler verrät

`-` bedeutet: für diesen Test kein Vorschlag in dieser Kategorie.

| #  | Test            | Wahrscheinliche Ursache | Timings | Voltages | Misc |
|----|-----------------|--------------------------|---------|----------|------|
| 0  | LLCEvict        | Datenkorruption bei Cache-Write-back + Zurücklesen unter hoher Buslast (kein einzelnes Timing isoliert) | tWTR_S +2 / tWTR_L +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 1  | PartialWrite    | Write→Read-Wechsel auf jeder Line (IMC führt den Teil-Store zusammen: Read + voller Write) | tWTR_L +2, tWTR_S +2, tWR +6 | VDD(Q) +0.02V | - |
| 2  | RdRdStress      | Row-Activate/-Precharge unter dichten Zufalls-Reads | tRCD +2, tRP +2, tRAS +2 | - | - |
| 3  | DependentChain  | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 4  | PointerChase    | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 5  | TLBWalk         | Allgemeine Datenkorruption (sequentielles Schreiben, dünnes Zufalls-Zurücklesen) | tCL +2, tRCD/tRP +2 | VDD(Q) +0.02V | - |
| 6  | AddrBitReverse  | Gestreute Reads + Bit-Reversal-gestreute Writes (Read + Write je Store, sehr hohe Activate-Rate) | tCL +2 / tRCD +2; gegen die Activate-Rate tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VDDIO +0.02V, VDD(Q) +0.02V, VDDP +0.02V | - |
| 7  | SSOToggle       | Signalintegrität — Umschaltrate, Stromsprung beim Schalten oder Übersprechen (das Log nennt das Muster: SSOSolid / SSOFullSwing / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | - |
| 8  | RMWStorm        | Read-Modify-Write auf derselben Line — Turnaround und Write-Recovery | tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2 | VDD(Q) +0.02V | - |
| 9  | SubChannelPair  | Allgemeine Datenkorruption unter zwei verschränkten Zufallsdaten-Strömen (das Log nennt Hälfte und Phase: SubChPairLo / SubChPairHi = untere / obere Pufferhälfte, SubChPairSwLo / SubChPairSwHi = dasselbe, nachdem die Hälften ihre Muster getauscht haben) | tCL +2 / tRCD +2 | VDDQ/VDDIO +0.02V | DQ-Analyse im Log lesen |
| 10 | RandomRowMix    | Row-Activate/Precharge unter Zufalls-Reads und Teil-Line-Stores (höchste Activate-Rate) | tRCD +2, tRP +2, tRAS +2 | - | - |
| 11 | SameBankCycle   | Refresh-Zyklus zu kurz (Activate in eine Bank, die noch refresht); seltener Row-Zyklus innerhalb einer Bank zu kurz | tRFC +15; tRP +2, tRAS +2 (tRC folgt), tRCD +2 | VDD +0.02V, VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 12 | RowActSweep     | Row-Activate/Precharge bei hoher Activate-Rate (eine Line je Row) | tRC +1, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 13 | FalseShare      | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 14 | HotRetain       | Retention bei voller Hitze — tREFI zu lang für die schwächsten Zellen | tREFI -5000, tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 15 | ProdCons        | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 16 | CCDCross        | FCLK/IOD-Marginal — Coherency-Pfad über die CCD-Grenze instabil | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; UCLK=MCLK-Kopplung prüfen; PBO/CO zurücknehmen |
| 17 | FullRowConflict | Datenfehler in gepaarten 4K-Seiten mit inversen Mustern | tRP/tRAS +1 und tRC +1/2 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 18 | RandomData      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - |
| 19 | PMICLoadStep    | Spannungseinbruch bei Lastsprüngen — Regler kann nicht folgen | - | VDD/VDDQ +0.02V | VDDIO leicht anheben; PMIC-Spannungssperre mancher Kits beachten |
| 20 | RowHopping      | Row-Aktivierungsrate zu hoch — Precharge/Activate-Zyklus zwischen benachbarten Rows verletzt | tRAS/tRC +1, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 21 | WriteFlood      | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6, tCCDL_WR2 +4 | - | - |
| 22 | FabricFlood     | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 23 | ActBurst        | Row-Cycle-Marginal in einer Bank — Sense-Amp/Charge-Restore bei maximaler Activate-Rate | tRP +2, tRAS +2, tRC +2 | VPP/VDD leicht anheben | RAM-Temperatur senken (Airflow) |
| 24 | SoakRetain      | Retention über Sekunden — tREFI zu weit gedehnt für die schwächsten Zellen | tREFI -10000 (oder zurück auf 32768), tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 25 | QueueOverflow   | IMC-Command-Queue-Überlauf | tRC +2, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | - | RAM-Temperatur senken (Airflow) |
| 26 | BidirectFabric  | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 27 | BusTurnaround   | Bus-Kollision bei Richtungswechsel | tRDWR / tWRRD +2 | - | - |
| 28 | NTBurstFlush    | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck, dieselbe Last wie WriteFlood (das Log nennt NTBurstFlushInv für die Phase mit invertiertem Muster) | tWR +6, tCCDL_WR2 +4 | - | - |
| 29 | SharedChain     | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |

## DQ-Analyse

Am Ende jedes Laufs mit Fehlern (und in einem nach einem Absturz
wiederhergestellten Log) wertet RAMpage aus, **wo** die Bits gekippt sind:
eine Datenleitung eines Speicherchips oder ein Timing, das überall knapp ist.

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
| Beat slip | Eine Byte-Lane lieferte die Daten ihres anderen Beats — der Chip hat eine Bitzeit zu früh oder zu spät abgetastet (nur angezeigt, wenn es vorkommt) |
| Tests | Wie viele verschiedene Tests die stärkste Leitung getroffen haben |
| Re-read | Wie die fehlerhaften Wörter beim erneuten Lesen zurückkamen (siehe unten) |
| Per error | Bei bis zu 8 Fehlern: jeder Fehler mit Test, Leitung, Beat und Richtung, dazu `[re-read korrekt/gleich/anders]` |

**Urteile (`=>`-Zeilen).** Ab 8 Fehlern. Alle Fehler auf einer Leitung →
schwacher Chip oder Pin statt Timing; über alle vier Lanes verteilt → echtes
Timing- oder Spannungsmarginal; viele Tests auf derselben Leitung → eine
Schwachstelle, immer wieder gefunden. Beat- und Burst-Urteile erscheinen nur,
wenn das Muster statistisch eindeutig ist (p < 0,001): eine Leitung fällt fast
nur auf geraden oder nur auf ungeraden Beats aus (eine Strobe-Flanke: Duty
Cycle / Flankenversatz), direkt nach einem Pegelwechsel (langsame Flanke,
Intersymbolinterferenz) oder während sie ihren Pegel hält (Übersprechen,
Vref-Versatz), Fehler gehäuft im ersten oder letzten Wort des Bursts
(Preamble/DQS-Gating, Postamble/Richtungswechsel).

**Re-read.** Bei jedem Fehler wirft RAMpage das fehlerhafte Wort aus dem
Cache und liest es achtmal neu aus dem DRAM. Die Logzeile endet auf
`rr=<korrekt>/<gleich falsch>/<anders falsch>`, z. B. `rr=8/0/0`. Immer korrekt
heißt: Im DRAM steht der richtige Wert, der erste Lesevorgang ging schief
(Lesepfad: DRAM-Drive-Strength, ProcODT). Gemischt heißt: Der Lesepfad ist für
genau diese Daten knapp. Jedes Mal derselbe falsche Wert heißt: Er steht falsch
im Speicher, also Schreibpfad (Controller-Drive, RTT_WR/RTT_PARK) oder eine
Zelle, aber auch ein zurückgeschriebener Lesefehler, denn Tests, die nur einen
Teil einer Cacheline schreiben (PartialWrite, RMWStorm, FalseShare, RandomRowMix), holen
vorher die ganze Line. Die Analyse zählt deshalb nur und urteilt darüber
nicht. ProdCons und CCDCross haben kein Re-read.

**Wenige Fehler.** Ein oder zwei Fehler erlauben kein Urteil, `DQ pins` und
`Per error` werden trotzdem geschrieben. Eine Leitung, die über mehrere Logs,
Tests und Einstellungen immer wieder auftaucht, ist eine Hardware-Schwachstelle,
kein Timing.

Hinweise: `DQn` ist die Bitposition aus Sicht des Speichercontrollers, nicht die
Pin-Nummer am Speicherchip (die Leitungsführung vertauscht Leitungen innerhalb
einer Byte-Lane). Mit aktivem Data Scrambling verliert `Prior beat` seine
Aussage. Fehler aus ProdCons und CCDCross bleiben außen vor: ihr Erwartungswert
wird aus dem gelesenen Wert rekonstruiert und sagt nichts darüber, welche Bits
gekippt sind.

## Exit-Codes

- `0` – Alle Tests bestanden
- `2` – Fehler gefunden (RAM oder FCLK instabil)

## Hinweise

- Reihenfolge: jeder Pass läuft die gewählten Tests komplett durch, bevor der
  nächste beginnt — spätere Passes laufen auf warmen DIMMs
- **Fixe Stress-Fenster:** ActBurst, QueueOverflow, FullRowConflict, RowHopping,
  RowActSweep, PMICLoadStep, PartialWrite und RandomRowMix arbeiten in einem festen Fenster
  statt den kompletten Puffer zu sweepen — 64 MiB (RandomRowMix: 256 MiB,
  vier Regionen à 64 MiB).
  DependentChain, PointerChase (512 MiB) und AddrBitReverse (größter Zweierpotenz-Block)
  schieben ihr Fenster von Iteration zu Iteration durch den Puffer. Die
  Wiederholrate auf denselben physischen Zellen macht Retention-/Timing-Marginal-Fehler sichtbar; Coverage
  über den gesamten Puffer entsteht über verschiedene Passes (neuer Seed →
  neues Fenster) oder mit `[10]` Full coverage. Niedrige GB/s-Werte bei diesen
  Tests sind normal. SameBankCycle hat kein Fenster: er wiederholt stattdessen 3072
  Runden auf demselben gemessenen Bank-Set.
- **Windows:** ohne Linux-typische Huge Pages gilt die Row-/Bank-Adjazenz-
  Annahme (`DRAM_ROW`), auf die FullRowConflict/RowHopping setzen, nicht so
  zuverlässig wie unter Linux — Testtiefe ist ansonsten identisch. (Auch unter
  Linux treffen die geratenen Abstände von FullRowConflict auf dem gemessenen
  AM5-Mapping nicht dieselbe Bank.) SameBankCycle
  (11), ActBurst (23) und QueueOverflow (25) sind davon nicht betroffen: sie
  messen, welche Adressen tatsächlich dieselbe Bank treffen
  (Row-Conflict-Latenzkanal), und arbeiten auf beiden Plattformen gleich.

## Build

Nur nötig, wenn man die fertigen Binaries aus den Releases nicht nutzen will.

```bash
make            # Entwicklungsbuild ./rampage (-march=native, an diese Maschine gebunden)
make dist       # RAMpage_v<version> + RAMpage_v<version>.exe
make install    # ~/.local: Binary, Icon, .desktop-Starter (kein root); make uninstall entfernt sie
```

`make dist` baut voll statische, gestrippte Einzeldateien mit
`-march=x86-64-v3` (AVX2/FMA/BMI) — nie `-march=native` (würde auf anderen CPUs
per `SIGILL` sterben). Einen AVX-512-Build gibt es bewusst nicht: der gesamte
DRAM-Verkehr läuft über SSE2-Intrinsics, die auf jedem ISA-Level identisch
compilieren, und über alle 30 Tests war ein AVX-512-Build nicht zu
unterscheiden.

Das Linux-Binary linkt gegen musl (`musl-gcc`; Arch `musl`, Debian/Ubuntu
`musl-tools`): eine statische glibc kann selbst für eine neuere CPU übersetzt
sein und stürzt dann schon vor `main` per `SIGILL` ab. Der Build bricht ab,
sobald eines der beiden Binaries einen AVX-512-Befehl enthält.

Die Windows-`.exe` wird mit MinGW-w64 cross-compiliert (`sudo apt install
gcc-mingw-w64-x86-64`); native Builds über MSYS2/MinGW-w64 funktionieren genauso.
Ohne `make`:
```bash
x86_64-w64-mingw32-windres assets/rampage.rc -O coff -o rampage_res.o
x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -std=c11 -static -s -march=x86-64-v3 -o RAMpage_windows.exe rampage.c rampage_res.o -lpthread -lm -ladvapi32
```

## Feedback

Fehlerberichte, Testergebnisse und Fragen gerne als
[GitHub Issues](https://github.com/Jaffech/RAMpage/issues). Bei einem
fehlgeschlagenen Lauf bitte die `errorlog_*.log` (und die passende `.csv`) aus
`Errorlogs/` anhängen: Der Kopf enthält bereits RAMpage-Version, Plattform,
CPU/RAM und die Lauf-Konfiguration. Dazu das RAM-Kit und die getesteten
Timings/Spannungen nennen.

## Unterstützen

RAMpage ist kostenlos und bleibt es. Wer damit ein instabiles Setting
gefunden hat und sich bedanken möchte, kann auf
[Ko-fi](https://ko-fi.com/jaffech) einen Kaffee spendieren.

---

## Lizenz

RAMpage steht unter der Apache License 2.0. Der vollständige Text liegt in
[`LICENSE`](../LICENSE); der Copyright- und Attribution-Vermerk in
[`NOTICE`](../NOTICE). Der Quellbaum enthält keinen Fremdcode.

---

Entwickelt mit Unterstützung von Claude (Anthropic).
