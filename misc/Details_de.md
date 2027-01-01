# RAMpage – Details

Ergänzung zur [README](README_de.md): alles, was man für einen ersten Lauf
nicht braucht.

- [Einstellungen](#einstellungen): Signaltöne, Full Coverage, Profile, Größenskalierung
- [Kommandozeile](#kommandozeile)
- [Testreihenfolge und Presets](#testreihenfolge-und-presets)
- [Fixe Stress-Fenster](#fixe-stress-fenster)
- [Live-Anzeige](#live-anzeige)
- [Logdateien](#logdateien)
- [Was der Test-Name bei einem Fehler verrät](#was-der-test-name-bei-einem-fehler-verrät)
- [DQ-Analyse](#dq-analyse)
- [Hinweise](#hinweise)
- [Build](#build)

## Einstellungen

### RAM-Frequenz

Über `[7]` lässt sich die RAM-Frequenz eingeben; sie steht nur im Log-Kopf.
HotRetain braucht keine Eingabe: seine Zellen ruhen vier Refresh-Fenster der
Obergrenze (tREFW = 8192 × tREFI bei 65535 nCK und 5600 MT/s, 0,77 s), das
deckt jede AM5-Einstellung ab.

### Signaltöne

`[9]` schaltet Signaltöne ein (standardmäßig aus): zwei kurze hohe Piepser je
fehlgeschlagenem Test, eine Melodie hoch-hoch-tief-hoch-hoch dreimal am Ende
eines fehlgeschlagenen Laufs und ein aufsteigendes C-E-G-C-Arpeggio am Ende
eines vollständigen Laufs mit 0 Fehlern (nicht nach Abbruch). Ohne
Mainboard-Buzzer spielen stattdessen die Systemsounds (Fehlersound zweimal je
fehlgeschlagenem Test, dreimal am Ende eines fehlgeschlagenen Laufs, ein
„complete"-Sound bei sauberem Lauf). Unter Windows piept der Mainboard-Buzzer,
wenn `inpoutx64.dll` neben der `.exe` liegt (nicht mitgeliefert; braucht
Adminrechte und deaktivierte Speicher-Integrität), sonst spielt Windows die
Systemsounds. Unter Linux wird `pcspkr` genutzt, falls schreibbar (root oder
Gruppe `input`), sonst die Terminal-Bell und, falls installiert, die
freedesktop-Sounds. Die Menüzeile zeigt, welcher Weg aktiv ist.

### Full Coverage

`[10]` schaltet den Full-Coverage-Modus ein (standardmäßig aus, mit jedem
Preset kombinierbar). Elf Tests arbeiten je Aufruf nur auf einem Fenster
ihres Puffers (64 MiB; RandomRowMix 256 MiB, DependentChain und
PointerChase 512 MiB, AddrBitReverse der größte passende Zweierpotenz-Block,
2 GiB bei 3,4 GiB je Thread): ActBurst, RowHopping, FullRowConflict,
RowActSweep, PMICLoadStep, PartialWrite, RandomRowMix, DependentChain,
PointerChase, AddrBitReverse und QueueOverflow (siehe
[Fixe Stress-Fenster](#fixe-stress-fenster)). Normalerweise bleibt so ein Test
je Aufruf auf einer Fensterlage und erreicht den Rest des Puffers nur über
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

### Profile

`[11]` speichert die aktuelle Testkonfiguration (RAM %, Time/Test, Iterations,
Testauswahl und Reihenfolge) als benanntes Profil, `[12]` lädt eines wieder.
Profile liegen als einfache `key=value`-Textdateien im Ordner `Profiles/` neben
dem Programm und lassen sich so weitergeben. Namen: Buchstaben, Ziffern, `_`,
`-`, `.` (bis 32 Zeichen). RAM-Frequenz (`[7]`) und die Schalter `[9]`/`[10]`
gehören nicht zum Profil.

### Größenskalierung

Die Presets sind auf etwa 3,5 GiB Puffer je Thread ausgelegt (2×32 GiB, 16
Threads). Ab etwa 5,25 GiB je Thread besuchen die Fenstertests *k*
Fensterlagen je Aufruf und laufen *k* × Time/Test, jede Lage mit der vollen
Time/Test (Härte und Abdeckung je Pass bleiben die der Referenz). *k* ist der
Puffer je Thread geteilt durch 3,5 GiB, gerundet (2×64 GiB mit 16 Threads:
×2). AddrBitReverse und RdRdStress skalieren mit, weil ihre Iterationsdauer mit
dem Puffer wächst. Menü, Banner und Log zeigen den Faktor, Est. total rechnet
ihn ein.

## Kommandozeile

Ohne Optionen öffnet das Programm das Menü. Mit einer beliebigen Option startet
es sofort einen einzelnen Lauf und beendet sich danach, ohne Rückfrage davor
oder danach.

| Option | Bedeutung |
|--------|-----------|
| `--preset NAME` | `quick`, `standard`, `overnight`, `fclk`, `non-fclk` oder die Menünummer 1–5 |
| `--profile NAME` | Profil aus `Profiles/`, gespeichert mit `[11]` |
| `-m`, `--mem PCT` | Anteil des freien RAM in Prozent |
| `-d`, `--duration SEC` | Time/Test in Sekunden |
| `-p`, `--passes N` | Iterations |
| `-T`, `--tests LIST` | Testnamen, Indizes und Bereiche, durch Kommas getrennt, oder `all` |
| `--full-coverage` | wie `[10]` |
| `--sound` | wie `[9]` |
| `--ram-speed MTS` | wie `[7]`, nur für den Log-Kopf |
| `-l`, `--list` | Tests auflisten |
| `-h`, `--help` | Kurzhilfe |
| `--version` | Programmversion |

`--preset` oder `--profile` ist die Grundlage (Vorgabe: `standard`), `-m`, `-d`,
`-p` und `-T` ändern einzelne Werte davon, in beliebiger Reihenfolge auf der
Kommandozeile. Im Log steht dann wie nach `[8]` der Modus `Custom`. In Skripten
besser Testnamen als Indizes verwenden: Ein Index kann sich zwischen Versionen
verschieben, der Name bleibt.

| Exit-Code | Bedeutung |
|-----------|-----------|
| 0 | Lauf vollständig, keine Fehler |
| 1 | nicht gestartet: ungültige Option, Profil nicht gefunden, zu wenig freier RAM |
| 2 | Speicherfehler gefunden |
| 3 | vorzeitig abgebrochen (Q, Strg+C, SIGTERM), bis dahin ohne Fehler |

```
./RAMpage_v<version>_linux --preset quick && echo stabil
./RAMpage_v<version>_linux --preset overnight -p 8 --full-coverage
./RAMpage_v<version>_linux -m 80 -d 120 -p 2 -T 0-4,HotRetain
```

`Errorlogs/` und `Profiles/` liegen relativ zum aktuellen Verzeichnis. Unter
Windows ein Terminal mit Administratorrechten verwenden; sonst öffnet UAC ein
eigenes Fenster, das sich am Ende des Laufs schließt, und der Exit-Code geht
verloren.

## Testreihenfolge und Presets

Die Reihenfolge beruht auf Messung (Row-Activate-Zähler, Loaded-Latency-Sonde,
Miss-Queue-Belegung, Store-Queue-Sättigung, Uncore-Leistung), sortiert nach
gemessener Last, gewichtet damit, wie einzigartig ein Test seinen
Fehlermechanismus abdeckt. Drei Tests (SSOToggle, PMICLoadStep, ActBurst)
stehen höher, als ihre Zahlen allein hergeben, weil ihre Belastung für keinen
verfügbaren Zähler sichtbar ist. Die 6 FCLK-Tests (13, 15, 16, 22, 26, 29)
teilen sich einen Belastungsmechanismus, daher zieht die
Einzigartigkeits-Gewichtung sie in der Reihenfolge weit auseinander.

Quick & Dirty ist eine explizite Liste von 15 Tests — 0-4, 6-10, 12-14 plus
WriteFlood (21) und BidirectFabric (26) — und läuft nach gemessener
Erkennungsrate statt nach Index, damit der erste FAIL früh kommt. Enthalten
sind zwei FCLK-Tests (FalseShare, BidirectFabric) plus der tREFI-Test
HotRetain; TLBWalk und ProdCons fehlen, weil sie im gesamten Errorlog-Bestand
nie etwas gefunden haben. Alle anderen Presets laufen in Indexreihenfolge (die
gemessene Härtesortierung).

Jeder Pass läuft die gewählten Tests komplett durch, bevor der nächste
beginnt — spätere Passes laufen auf warmen DIMMs.

## Fixe Stress-Fenster

ActBurst, QueueOverflow, FullRowConflict, RowHopping, RowActSweep,
PMICLoadStep, PartialWrite und RandomRowMix arbeiten in einem festen Fenster
statt den kompletten Puffer zu sweepen — 64 MiB (RandomRowMix: 256 MiB, vier
Regionen à 64 MiB). DependentChain, PointerChase (512 MiB) und AddrBitReverse
(größter Zweierpotenz-Block) schieben ihr Fenster von Iteration zu Iteration
durch den Puffer. Die Wiederholrate auf denselben physischen Zellen macht
Retention-/Timing-Marginal-Fehler sichtbar; Coverage über den gesamten Puffer
entsteht über verschiedene Passes (neuer Seed → neues Fenster) oder mit
[Full Coverage](#full-coverage). Niedrige GB/s-Werte bei diesen Tests sind
normal. SameBankCycle hat kein Fenster: er wiederholt stattdessen 3072 Runden
auf demselben gemessenen Bank-Set.

## Live-Anzeige

Während ein Test läuft, zeigt die Fortschrittszeile Prozent, verbleibende
Zeit, den Fehlerzähler des aktuellen Tests und den Durchsatz in GB/s (ein
gleitender Mittelwert, ca. alle 500 ms aktualisiert). Der letzte Wert pro
Test ist der echte Durchschnitt über die komplette Laufzeit (Gesamt-Bytes ÷
Gesamt-Zeit) und steht auch im Log unter `Throughput` — für Vergleiche
zwischen Läufen ist er belastbarer als die live springende Anzeige.

**Das ist keine Speicherbandbreite und nicht mit AIDA64 & Co. vergleichbar.**
Es ist die Datenmenge, die der Testcode angefordert hat (Lesen + Schreiben, alle
Threads), geteilt durch die Wanduhrzeit — inklusive Setup, Verifikation, Flushes
und Wartezeiten. Die Tests sind darauf ausgelegt, den Speicher zu fordern, nicht
schnell zu sein; niedrige Werte sind erwartet. Typische Werte auf einem 9800X3D
mit 8 Threads bei 6000 MT/s:

- Abhängige Ketten und latenzgebundene Tests (SharedChain, BusTurnaround):
  konstruktionsbedingt rund 1 GB/s.
- Gestreute Writes, Teil-Writes, Row-Konflikte, Bank-/Row-Wechsel
  (DependentChain, PointerChase, PartialWrite, RandomRowMix, AddrBitReverse,
  SameBankCycle, ActBurst, FullRowConflict): wenige bis etwa 10 GB/s. Bei den
  Row-Aktivierungs-Tests ist die Kennzahl die Aktivierungsrate.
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

Nach jedem Lauf aus dem Menü, ob fertig oder abgebrochen, fragt das Programm `Return to menu
[y/n]?`: `y` führt mit den Einstellungen dieses Laufs zurück ins Menü, `n`
beendet es (und schließt das Fenster, wenn es per Doppelklick geöffnet wurde).

## Logdateien

Bei einem Fehler:
- Roter `[FAIL]`-Block im Terminal mit Timestamp, Test, Thread, Offset, erwartetem/tatsächlichem Wert, vermuteter Ursache und Lösungsvorschlag (Timings/Voltages/Misc)
- Eine zeitgestempelte `errorlog_DDMMYY_HHMM.log` in `Errorlogs/` (automatisch angelegt; bei Start und Ende jedes Tests und beim ersten Fehler bis auf die Platte geschrieben, überlebt Freeze und Absturz)
- Eine dazu passende `errorlog_DDMMYY_HHMM.csv` (`;`-getrennt, `,` als Dezimaltrennzeichen, CRLF) mit der Pro-Test-Zusammenfassung (`Test;Errors;Speed`), einmal am Laufende geschrieben, unabhängig von PASS/FAIL
- Ein weiterer Lauf in derselben Minute bekommt `_2`, `_3`, … angehängt (`errorlog_DDMMYY_HHMM_2.log`), statt den ersten zu überschreiben

Beide Dateien beginnen mit einem Kopf aus RAMpage-Version, Plattform,
CPU/RAM/Cache, der DRAM-Angabe aus `[7]` und der kompletten Laufkonfiguration
(in der CSV als `#`-Kommentarzeilen), damit Logs mehrerer Maschinen und
Versionen zuordenbar bleiben. Die Timestamps ermöglichen den Abgleich mit
externer Logging-Software (z.B. Temperatur-Logger). Logs und CSVs führen den
Test*namen*, nicht den Index, und bleiben damit versionsübergreifend
vergleichbar.

Ein manueller Abbruch (Q, Strg+C, Schließen des Fensters) schreibt eine
`ABORTED:`-Zeile mit Auslöser, Pass, Test und Laufzeit; die `RESULT:`-Zeile
endet dann auf `aborted`. Erreicht ein Lauf sein Ende nicht (Freeze, Reboot,
BSOD), bricht das Log ohne `RESULT:`-Zeile und DQ-Analyse ab. Der nächste Start
meldet das im Menü, mit dem letzten Test aus dem Log (lief er noch oder war er
fertig), und baut die Analyse aus den `ERROR`-Zeilen des neuesten Logs nach;
beides wird einmalig an dieses Log angehängt. Das geht auch ganz ohne Fehler,
ein Freeze in einem fehlerfreien Lauf zeigt also, wo er passiert ist.

Vor jedem Test bekommt das Log eine `START`-Zeile mit Pass und Uhrzeit, nach
**jedem** abgeschlossenen Test (unabhängig vom Ergebnis) einen Block:
```
START  --    DependentChain   pass 1/2, 2026-12-05 14:03:12
...
==================================================
Test       : DependentChain
Duration   : 150 s
Throughput : 42.81 GB/s
Errors     : 0
==================================================
```

Exit-Codes: `0` – alle Tests bestanden, `2` – Fehler gefunden (RAM oder FCLK
instabil).

## Was der Test-Name bei einem Fehler verrät

`-` bedeutet: für diesen Test kein Vorschlag in dieser Kategorie.

| #  | Test            | Wahrscheinliche Ursache | Timings | Voltages | Misc |
|----|-----------------|--------------------------|---------|----------|------|
| 0  | LLCEvict        | Datenkorruption bei Cache-Write-back + Zurücklesen unter hoher Buslast (kein einzelnes Timing isoliert) | tWTR_S +2 / tWTR_L +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 1  | PartialWrite    | Write→Read-Wechsel auf jeder Line (IMC führt den Teil-Store zusammen: Read + voller Write) | tWTR_L +2, tWTR_S +2, tWR +6 | VDD(Q) +0.02V | - |
| 2  | RdRdStress      | Row-Activate/-Precharge unter dichten Zufalls-Reads | tRCD +2, tRP +2, tRAS +2 | - | Widerstände: DRAM-DQ-Drive-Strength (auch RttNomRd) |
| 3  | DependentChain  | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V | - |
| 4  | PointerChase    | Latenz-Marginal | tCL +2 / tRCD +2 | VDD(Q) +0.02V / VDDP +0.02V | - |
| 5  | TLBWalk         | Allgemeine Datenkorruption (sequentielles Schreiben, dünnes Zufalls-Zurücklesen) | tCL +2, tRCD/tRP +2 | VDD(Q) +0.02V | - |
| 6  | AddrBitReverse  | Gestreute Reads + Bit-Reversal-gestreute Writes (Read + Write je Store, sehr hohe Activate-Rate) | tCL +2 / tRCD +2; gegen die Activate-Rate tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VDDIO +0.02V, VDD(Q) +0.02V, VDDP +0.02V | - |
| 7  | SSOToggle       | Signalintegrität — Umschaltrate, Stromsprung beim Schalten oder Übersprechen (das Log nennt das Muster: SSOSolid / SSOFullSwing / SSOVictim / SSOCheck) | - | VDDQ +0.02V / VDDIO +0.02V | - |
| 8  | RMWStorm        | Read-Modify-Write auf derselben Line — Turnaround und Write-Recovery | tWR +6, tWTR_S/tWTR_L +2, tRDWR/tWRRD +2 | VDD(Q) +0.02V | Widerstände: DRAM-DQ-Drive-Strength (auch RttNomRd) |
| 9  | SubChannelPair  | Allgemeine Datenkorruption unter zwei verschränkten Zufallsdaten-Strömen (das Log nennt Hälfte und Phase: SubChPairLo / SubChPairHi = untere / obere Pufferhälfte, SubChPairSwLo / SubChPairSwHi = dasselbe, nachdem die Hälften ihre Muster getauscht haben) | tCL +2 / tRCD +2 | VDDQ/VDDIO +0.02V | DQ-Analyse im Log lesen; Widerstände: RttNomRd |
| 10 | RandomRowMix    | Row-Activate/Precharge unter Zufalls-Reads und Teil-Line-Stores (höchste Activate-Rate) | tRCD +2, tRP +2, tRAS +2 | - | Widerstände: ProcDqDs / RttWr |
| 11 | SameBankCycle   | Refresh-Zyklus zu kurz (Activate in eine Bank, die noch refresht); seltener Row-Zyklus innerhalb einer Bank zu kurz | tRFC +15; tRP +2, tRAS +2 (tRC folgt), tRCD +2 | VDD +0.02V, VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 12 | RowActSweep     | Row-Activate/Precharge bei hoher Activate-Rate (eine Line je Row) | tRC +1, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 13 | FalseShare      | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 14 | HotRetain       | Retention bei voller Hitze — tREFI zu lang für die schwächsten Zellen | tREFI -5000, tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 15 | ProdCons        | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | tRP +2, tCL +2 | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 16 | CCDCross        | FCLK/IOD-Marginal — Coherency-Pfad über die CCD-Grenze instabil | tRP +2, tCL +2 | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V, VDDIO +0.02V | FCLK -33 MHz; UCLK=MCLK-Kopplung prüfen; PBO/CO zurücknehmen |
| 17 | FullRowConflict | Datenfehler in gepaarten 4K-Seiten mit inversen Mustern | tRP/tRAS +1 und tRC +1/2 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 18 | RandomData      | Allgemeine Datenkorruption, breites Timing-Spektrum | Primäre Timings lockern und Tests einzeln nachtesten | VDD/VDDQ leicht erhöhen | - |
| 19 | PMICLoadStep    | Spannungseinbruch bei Lastsprüngen — Regler kann nicht folgen | - | VDD/VDDQ +0.02V | VDDIO leicht anheben; PMIC-Spannungssperre mancher Kits beachten |
| 20 | RowHopping      | Row-Activate/Precharge beim Schreiben ganzer 4K-Seiten und spaltenweisen Lesen | tRAS/tRC +1, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | VPP +0.02V | RAM-Temperatur senken (Airflow) |
| 21 | WriteFlood      | IMC-Write-Queue-Überlauf bei anhaltendem Schreibdruck | tWR +6, tCCDL_WR2 +4 | - | Widerstände: ProcDqDs / RttWr |
| 22 | FabricFlood     | FCLK-Marginal — Fabric instabil/in Fehlerkorrektur | - | SoC Voltage +/-0.02V | FCLK -33 MHz; PBO/CO zurücknehmen |
| 23 | ActBurst        | Row-Cycle-Marginal in einer Bank — Sense-Amp/Charge-Restore bei maximaler Activate-Rate (das Log nennt ActBurstAgg für die beiden gehämmerten Lines: Row-Cycle-Marginal an den gehämmerten Rows selbst, Restore/Precharge zu kurz) | tRP +2, tRAS +2, tRC +2 | VPP/VDD leicht anheben | RAM-Temperatur senken (Airflow) |
| 24 | SoakRetain      | Retention über Sekunden — tREFI zu weit gedehnt für die schwächsten Zellen | tREFI -10000 (oder zurück auf 32768), tRFC +15 | VDD +0.02V | RAM-Temperatur senken (Airflow) |
| 25 | QueueOverflow   | IMC-Command-Queue-Überlauf | tRC +2, tRRD_L +2, zuletzt tRRD_S +2 / tFAW +8 | - | RAM-Temperatur senken (Airflow) |
| 26 | BidirectFabric  | FCLK-Marginal — Retry-Kapazität überschritten | - | SoC Voltage +/-0.02V, VDDG_CCD/VDDG_IOD +0.02V | FCLK -33 MHz; PBO/CO zurücknehmen; Widerstände: ProcODT gegen VDDIO (gegenläufig anpassen) |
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
Teil einer Cacheline schreiben (PartialWrite, RMWStorm, FalseShare,
RandomRowMix), holen vorher die ganze Line. Die Analyse zählt deshalb nur und
urteilt darüber nicht. ProdCons und CCDCross haben kein Re-read.

**Wenige Fehler.** Ein oder zwei Fehler erlauben kein Urteil, `DQ pins` und
`Per error` werden trotzdem geschrieben. Eine Leitung, die über mehrere Logs,
Tests und Einstellungen immer wieder auftaucht, ist eine Hardware-Schwachstelle,
kein Timing.

Hinweise: `DQn` ist die Bitposition aus Sicht des Speichercontrollers, nicht die
Pin-Nummer am Speicherchip (die Leitungsführung vertauscht Leitungen innerhalb
einer Byte-Lane). Mit aktivem Data Scrambling verliert `Prior beat` seine
Aussage. Bei ProdCons und CCDCross sucht RAMpage den Erwartungswert aus dem
gelesenen Wert heraus. Liegen die gekippten Bits in einer Byte-Lane, ist er
eindeutig und der Fehler zählt normal mit. Sonst steht im Log `exp~=` und die
Analyse lässt den Fehler aus, weil der Wert nichts darüber sagt, welche Bits
gekippt sind.

## Hinweise

**Windows:** ohne Linux-typische Huge Pages gilt die Row-/Bank-Adjazenz-Annahme
(`DRAM_ROW`), auf die FullRowConflict/RowHopping setzen, nicht so zuverlässig
wie unter Linux — Testtiefe ist ansonsten identisch. (Auch unter Linux treffen
die geratenen Abstände von FullRowConflict auf dem gemessenen AM5-Mapping nicht
dieselbe Bank.) SameBankCycle (11), ActBurst (23) und QueueOverflow (25) sind
davon nicht betroffen: sie messen, welche Adressen tatsächlich dieselbe Bank
treffen (Row-Conflict-Latenzkanal), und arbeiten auf beiden Plattformen gleich.

## Build

Nur nötig, wenn man die fertigen Binaries aus den Releases nicht nutzen will.

```bash
make            # Entwicklungsbuild ./rampage (-march=native, an diese Maschine gebunden)
make dist       # RAMpage_v<version>_linux + RAMpage_v<version>.exe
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
