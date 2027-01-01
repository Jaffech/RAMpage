<p align="center">
  <img src="../assets/RAMpage.png" alt="RAMpage Logo" width="500">
</p>

# RAMpage – RAM Stability Tester for Linux & Windows

*English version: [README.md](../README.md)*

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
(Einstellungen im Detail, Live-Anzeige, Logformat, Lösungsvorschläge je Test,
DQ-Analyse, Build) steht in
**[Details_de.md](Details_de.md)**.

## Unterstützen

RAMpage ist kostenlos und quelloffen. Wem das Programm nützt, der kann die
Entwicklung unterstützen: <a href="https://ko-fi.com/jaffech"><img src="https://storage.ko-fi.com/cdn/kofi2.png?v=6" alt="RAMpage auf Ko-fi unterstützen" height="36" align="absmiddle"></a><br>
Das ist völlig freiwillig; alle Funktionen stehen so oder so zur Verfügung.

## Verwendung

Das Binary für die eigene Plattform aus den Releases laden — je eine Datei,
nichts zu installieren:

```
./RAMpage_v<version>_linux  (Linux)
RAMpage_v<version>.exe      (Windows)
```

- Einzige CPU-Voraussetzung ist **AVX2**: jedes AMD Zen (Ryzen 1000 und neuer)
  und Intel Core ab Haswell (2013); vielen Pentium- und Celeron-Modellen fehlt
  es.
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

### Kommandozeile

Mit einer beliebigen Option entfällt das Menü, und es startet sofort ein
einzelner Lauf, z. B. aus einem Skript:

```
./RAMpage_v<version>_linux --preset quick
./RAMpage_v<version>_linux -m 80 -d 120 -p 2 -T 0-4,HotRetain
```

`--help` listet alle Optionen; Exit-Codes und Beispiele stehen in
[Details_de.md](Details_de.md#kommandozeile).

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
| 20 | RowHopping      | 4K-Rows, sofort geflusht und spaltenweise zurückgelesen — stresst tRAS, tRC, tRRD_L |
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
Lösungsvorschlag (Timings/Spannungen/Sonstiges). Alle Vorschläge je Test:
[Details_de.md](Details_de.md#was-der-test-name-bei-einem-fehler-verrät).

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

## Feedback

Fehlerberichte, Testergebnisse und Fragen gerne als
[GitHub Issues](https://github.com/Jaffech/RAMpage/issues). Bei einem
fehlgeschlagenen Lauf bitte die `errorlog_*.log` (und die passende `.csv`) aus
`Errorlogs/` anhängen: Der Kopf enthält bereits RAMpage-Version, Plattform,
CPU/RAM und die Lauf-Konfiguration. Dazu das RAM-Kit und die getesteten
Timings/Spannungen nennen.

---

## Lizenz

RAMpage steht unter der Apache License 2.0. Der vollständige Text liegt in
[`LICENSE`](../LICENSE); der Copyright- und Attribution-Vermerk in
[`NOTICE`](../NOTICE). Der Quellbaum enthält keinen Fremdcode; die
Release-Binaries enthalten Laufzeitbibliotheken, deren Lizenzhinweise in `misc/`
liegen:
- Windows: [MinGW-w64-Runtime](COPYING.MinGW-w64-runtime.txt) und
  [winpthreads](COPYING.winpthreads.txt)
- Linux: [musl](COPYING.musl.txt)

---

*Hinweis: Dieses Projekt steht in keiner Verbindung zum
[Online-Speichertester RAMpage](https://github.com/schirmeier/rampage) der TU
Dortmund; beide teilen nur den Namen.*

Entwickelt mit Unterstützung von Claude (Anthropic).
