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

Diese README enthält, was man für einen ersten Lauf braucht. Alles Weitere
(Einstellungen im Detail, Live-Anzeige, Logformat, DQ-Analyse, Build) steht in
**[Details_de.md](Details_de.md)**.

## Verwendung

Das Binary für die eigene Plattform aus den Releases laden — je eine Datei,
nichts zu installieren:

```
./RAMpage_v<version>      (Linux)
RAMpage_v<version>.exe  (Windows)
```

- Einzige CPU-Voraussetzung ist **AVX2**: jedes AMD Zen (Ryzen 1000 und neuer)
  und jedes Intel ab Haswell (2013).
- Unter Linux ist kein root nötig. `sudo` vermeiden: es kann die
  Live-Fortschrittszeile verunstalten. Unter Windows fordert das Programm per
  UAC Administratorrechte an (größerer nutzbarer Puffer).
- Alle anderen speicherintensiven Anwendungen vorher schließen.
- Die Windows-`.exe` ist **nicht code-signiert**. SmartScreen kann beim ersten
  Start warnen („Weitere Informationen“ → „Trotzdem ausführen“), Virenscanner
  können sie fälschlich melden. Der komplette Quellcode liegt in diesem
  Repository, das Binary lässt sich [selbst bauen](Details_de.md#build).

Das Menü zeigt System-Infos und die aktuellen Testeinstellungen, umschaltbar
auf einen der vordefinierten Presets:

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

- **Quick & Dirty** läuft seine 15 Tests nach gemessener Erkennungsrate ab,
  damit der erste FAIL früh kommt. Alle anderen Presets laufen in
  Indexreihenfolge.
- `[7]` Die RAM-Frequenz wird nicht automatisch erkannt; sie steht nur im
  Log-Kopf.
- `[9]` Signaltöne bei fehlgeschlagenen Tests und am Laufende (standardmäßig
  aus).
- `[10]` **Full Coverage** (standardmäßig aus): Elf Tests bearbeiten je Pass
  normalerweise ein Fenster ihres Puffers. Mit dem Modus wandert das Fenster
  innerhalb eines Passes durch den ganzen Puffer, auf Kosten von weniger
  Wiederholungen je Row. Einschalten, um ortsgebundene Defekte zu suchen; aus
  lassen für möglichst viele Wiederholungen auf denselben Zellen
  (Timing-Grenzfälle, Retention). Die Gesamtdauer bleibt gleich.
- `[11]`/`[12]` speichern und laden Profile (RAM %, Time/Test, Iterations,
  Testauswahl) als Textdateien in `Profiles/`.
- **Q** (oder Strg+C) bricht den Lauf ab; die Ergebnisse bis dahin werden
  angezeigt und geloggt.

Mehr zu Signaltönen, Full Coverage, Profilen und der Größenskalierung bei
großen Kits: [Details_de.md](Details_de.md#einstellungen).

## Tests (Index 0–29, sortiert nach Härtegrad)

Die Reihenfolge beruht auf Messung, gewichtet damit, wie einzigartig ein Test
seinen Fehlermechanismus abdeckt ([Details](Details_de.md#testreihenfolge-und-presets)).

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

Auf Single-CCD-CPUs meldet sich CCDCross als SKIP ab (Grund in Ergebnistabelle,
Log und CSV); er wird nicht stillschweigend durch einen schwächeren Test ersetzt.

## Während und nach dem Lauf

Die Fortschrittszeile zeigt Prozent, Restzeit, den Fehlerzähler des aktuellen
Tests und den Durchsatz in GB/s. **Der GB/s-Wert ist keine Speicherbandbreite
und nicht mit AIDA64 & Co. vergleichbar**: Es ist die Datenmenge, die der
Testcode angefordert hat, geteilt durch die Wanduhrzeit. Die Tests sind darauf
ausgelegt, den Speicher zu fordern, nicht schnell zu sein; niedrige Werte sind
erwartet ([typische Werte](Details_de.md#live-anzeige)).

Beim ersten Fehler bricht das Programm **den betroffenen Test ab** und macht
mit dem nächsten weiter; der Rest des Laufs zeigt, welche weiteren Tests mit
derselben Einstellung scheitern. Ein roter `[FAIL]`-Block nennt Test, Thread,
Offset, erwarteten und gelesenen Wert, die vermutete Ursache und einen
Lösungsvorschlag.

Jeder Lauf schreibt `errorlog_DDMMYY_HHMM.log` und eine passende `.csv` nach
`Errorlogs/`. Der Kopf enthält Version, Plattform, CPU/RAM und die
Laufkonfiguration. Das Log wird sofort geschrieben und überlebt einen Absturz;
nach einem Freeze oder Reboot baut der nächste Start die Analyse daraus nach
([Logformat](Details_de.md#logdateien)).

Ein Lauf mit Fehlern endet mit einer **DQ-Analyse**: auf welcher Byte-Lane und
Datenleitung die Bits gekippt sind, ob ein schwacher Chip oder Pin immer wieder
ausfällt oder ein Timing überall knapp ist, und ob ein erneutes Lesen den
richtigen Wert liefert (Lesepfad) oder denselben falschen (Schreibpfad oder
Zelle). Wie man sie liest: [Details_de.md](Details_de.md#dq-analyse).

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
