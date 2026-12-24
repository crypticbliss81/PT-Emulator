# Aufgaben für den 2026-12-18

Stand am Abend des 2026-12-17: Prozessor, Display, Audio aus und ein, MIDI-Buchsen,
SD-Karte und USB-MIDI laufen. Die Kerntests laufen alle durch. Ab jetzt soll das Projekt
so aufgebaut werden wie BlissDaw und Notemaster.

Reihenfolge: erst 1 bis 3 (Umbau, am Verhalten ändert sich nichts), dann 4 (Logs), dann
neue Funktionen aus 5. Vor dem Umbau eine Sicherung anlegen, denn es gibt kein Git.

---

## 1. Ordner wie bei BlissDaw und Notemaster

Oben liegt nur, was man zum Starten braucht. Alles andere kommt nach `sources`.

| Bleibt in `C:\PT-Emulator` | Kommt nach `C:\PT-Emulator\sources` |
| --- | --- |
| `ptemu.exe`, `ptemu-headless.exe`, `claude.exe` | `src\` (bisher `emulator\src`) |
| `ptemu.ini`, `eeprom.bin`, `ptemu.log`, `ptemu.log.old` | `tests\`, `build\`, `build_windows.ps1`, `test_windows.ps1`, `tools.ps1` |
| `README.md`, `handoff.md` | `toolchain\` (bisher oben) |
| `firmware\`, `sdcard\` (Daten des Nutzers) | `tracker-ce-main\` und die zip (Quellen der Firmware) |
|  | `ROADMAP.md`, `AUFGABEN.md`, `ptemu.profdata` |

- [x] Sicherung: `sources\build\sicherung_2026-12-18` (Quellen, Skripte, Profil, alte exe)
- [x] Referenzwerte vorher aufgenommen: `sources\tests\reference.ps1`, 53 Werte in `tests\ref\reference.txt`
- [x] Verschieben, dann alle Pfade in Skripten, README und Testläufen anpassen. (`build.ps1` heißt jetzt `build_windows.ps1`)
- [x] `ptemu.ini`, `eeprom.bin`, `firmware\` und `sdcard\` nicht anfassen. Die relativen Pfade in der ini müssen danach weiter stimmen.
- [ ] Offen: Ton-Szenario mit echter Wiedergabe einer Note. Das leere Projekt hat kein Instrument, `play`, `midi` und `usb` sind deshalb stumm. Hörbar ist bisher nur `audioin` (Sample Recorder).
- [x] `handoff.md` neben der exe anlegen, wie bei Notemaster:
  - Wünsche des Nutzers
  - Bauen und Testen
  - Aufbau
  - Stolpersteine, z. B.:
    - Kommentare im Code immer englisch.
    - `HostFloat keep;` bei Gleitkomma in Ein-/Ausgabe.
    - `DmaScope` für DMA-Zugriffe.
    - Durchfall-Ketten der `case`-Marken in `ioRead`/`ioWrite`. Daran ist heute der MCG-Hänger entstanden.
    - Skripte mit `--`-Argumenten nicht mit `-File` aufrufen.
  - Offene Punkte
- [x] `ROADMAP.md`: Erledigtes und Ideen. Diese Liste geht danach dort auf.

## 2. Programm in einzeln übersetzte Teile zerlegen

Heute übersetzt `build.ps1` jedes Mal alle Dateien, mit LTO und PGO etwa eine Minute.

- [ ] `tools.ps1` nach dem Muster von BlissDaw und Notemaster:
  - Neben jeder `.o` liegt eine `.key` mit einer Prüfsumme aus Aufruf und Inhalt aller beteiligten Dateien.
  - Nur was nicht passt, wird neu übersetzt, mehrere Teile gleichzeitig.
  - `-Alles` übersetzt alles neu.
  - Ziel: 0 Warnungen. Warnungen von Teilen, die nicht neu übersetzt wurden, werden mitgezählt.
- [ ] Schnellbau zum Arbeiten (ohne LTO und PGO) und Lieferbau (mit LTO und PGO). Die Tempoangabe gilt nur für den Lieferbau.
- [ ] `gui.cpp` (1400 Zeilen) aufteilen:
  - `gui_window` (Fenster, Nachrichten)
  - `gui_panel` (GDI+-Panel, Knöpfe, Pads)
  - `gui_display` (Display in Fenstergröße)
  - `gui_menu`
  - `gui_settings` (ptemu.ini)
  - `gui_keys` (Tastatur und Maus)
  - `gui_sound` (Ausgabe)
  - `gui_soundin` (Aufnahme, Resampler)
  - `gui_midi` (MidiPorts)
  - `gui_machine` (Faden der Maschine)
  - `gui_int.h` für das, was alle brauchen; der Rest bleibt `static`.
- [ ] `soc.cpp` (1100 Zeilen) aufteilen:
  - `soc` (Speicherkarte, Ereignisse, Reset)
  - `soc_dma`
  - `soc_i2s` (Audio-Rahmen)
  - `soc_i2c` (Bus)
  - `soc_uart` (MIDI-Buchsen)
  - `soc_gpio` (Pins, Tastenleitungen)
  - `soc_spi` (Display)
  - `soc_clock` (MCG, PIT, SysTick-Anbindung)
- [ ] `devices.h` in eigene Teile zerlegen:
  - `codec` (SGTL5000)
  - `keyscanner` (TCA8418)
  - `ft812` / `ft812_render`
- [ ] `thumb.cpp` (2100 Zeilen) nach Befehlsgruppen zerlegen.
  - Vorher und nachher das Tempo messen. Die heißen Pfade dürfen dadurch nicht langsamer werden; LTO sollte das auffangen.
- [ ] Danach muss alles gleich sein:
  - Kerntests
  - Screenshots bitgleich (8 Bildschirme)
  - Ton bitgleich (Wiedergabe-Szenario)
  - USB-MIDI wie heute

## 3. Tests in Gruppen, wie `test_windows.ps1 -Nur …`

- [ ] `test_windows.ps1` meldet je Gruppe eine Zeile und am Ende „… Prüfungen, alles ok“. Mehrere Gruppen laufen gleichzeitig, jede in `sources\build\test\GRUPPE` mit eigener Kartenkopie und eigenem `test.log`.
- [ ] Gruppen:
  - `cpu`: die 1072 Befehlsformen und die 87 Ausnahmefälle
  - `boot`: Logo, Start mit und ohne Karte, Software-Reset
  - `screens`: 8 Bildschirme bitgleich mit Referenzbildern in `tests\ref`, dazu einer in 3-fach
  - `audio`: Wiedergabe-Szenario per Prüfsumme der WAV; Line, Mikrofon mit Gain und Radio-Stummschaltung
  - `keys`: Recorder-Tasten (INT_CFG-Pause), Drehrad, Pads
  - `midi`: Note über die Buchse, Clock hinaus
  - `usb`:
    - Anmeldung (16D0:0E9F, MIDI gefunden)
    - Note über USB gleich Note über Buchse
    - Gegenprobe „nur Buchse“ bleibt stumm
    - Clock über USB
    - Kabel ab und wieder an
  - `card`: Karte anlegen, Datei schreiben und wieder lesen
- [ ] Referenzwerte (Bilder, Prüfsummen) liegen in `tests\ref`. Wer absichtlich etwas ändert, erneuert sie mit `-Neu GRUPPE`.
- [ ] Menüfolgen wie „Config > MIDI > Notes in > USB“ als benannte Bausteine in `tests\steps.ps1`, nicht als lange `--press`-Ketten.

## 4. Logdateien mit vielen Logs

Vorbild ist `blog.c` aus BlissDaw und Notemaster. `ptemu.log` liegt neben der exe und ist englisch geschrieben. Die vorige Sitzung bleibt als `ptemu.log.old`.

Gewünschtes Aussehen:

```
==== PT Emulator log, start 2026-12-18 10:00:00 ====
     0.000          SYSTEM    Windows 10.0.19045, 8 cores, screen 3440 x 1440 at 125 dpi, 16342 MB RAM
     0.004          START     settings: C:\PT-Emulator\ptemu.ini
     0.010          FIRMWARE  PolyendTracker_CE_1.1.1.ptf, 1013 KB, CRC 1A2B3C4D, version string "1.1.1"
     0.012          CARD      sdcard\card.vhd, 400 MB, FAT32, label TRACKER
     0.030          AUDIO     out: WASAPI 44118 Hz, buffer 1024, about 23 ms
     0.031          MIDI      jack in: MOTU M Series MIDI In (open)
     2.415  1200.0  USB       bus reset, address 0
     2.416  1201.3  USB       device 16D0:0E9F "Polyend" "Tracker", EP0 64 bytes
     2.418  1203.0  USB       configured: CDC (EP1-3), MIDI (IN 4, OUT 5), RawHID (EP6-7)
    10.000 10000.0  SPEED     152 % real time, 98 M instructions/s, audio fill 1400, 0 underruns
```

Die zweite Zeitspalte ist die Zeit der emulierten Maschine.

- [ ] Logger als eigener Teil `log.cpp` / `log.h`:
  - `logf(Category, fmt, ...)`, sicher aus allen Fäden.
  - Ein Ringpuffer, den ein eigener Faden auf die Platte schreibt, damit der Maschinen-Faden nicht bremst. Aus dem Ton-Rückruf nichts Blockierendes.
  - Am Ende `==== end ====`. Fehlt die Zeile, ist das Programm abgestürzt.
- [ ] Stufen in der ini: `log=normal` (Standard), `verbose`, `trace`. Dazu Kategorien einzeln, z. B. `logtrace=usb,i2c`.
  - Obergrenze für die Dateigröße (z. B. 50 MB). Danach nur noch Zusammenfassungen je Sekunde.
- [ ] Headless: `--log datei` und `--log-level trace` sowie `--log-cat usb,midi`. Die Testgruppen schreiben ihr `test.log` damit.
- [ ] Kategorien:

| Kategorie | normal | verbose / trace |
| --- | --- | --- |
| SYSTEM, START | Windows, CPU, Bildschirm, Pfade, Programmversion | |
| FIRMWARE | Datei, Größe, Prüfsumme, Versionstext aus der Firmware, Startadresse | Abschnitte der HEX-Datei |
| CPU | Faults mit allen Registern, Stapel-Auszug und Fault-Status (CFSR, HFSR, MMFAR, BFAR), Lockup | Ausnahmen und Interrupts mit Zähler je Sekunde |
| SOC | Software-Reset, Watchdog, Register ohne Modell (je Adresse einmal, mit PC) | jeder Zugriff auf gewählte Bausteine |
| CLOCK | MCG-Umschaltungen, Kerntakt, Busteiler | PIT- und SysTick-Einstellungen |
| CARD | Image, Größe, Fehler, Lese- und Schreibsummen je 10 s | jeder SD-Befehl mit Block und Dauer |
| EEPROM | geladen und gespeichert, geänderte Bytes | |
| DISPLAY | nicht unterstützte Befehle (je Befehl einmal), Coprozessor-Befehle | Displaylisten je Bild, Zeichenzeit |
| AUDIO | Gerät, Rate, Puffer, Aussetzer mit Zeit | Füllstand je Sekunde |
| AUDIOIN | Gerät, Format, Füllstand, Drift, Sprünge | Resampler-Werte |
| CODEC | Routing, Lautstärke, Mute, Gain bei jeder Änderung (lesbar, nicht nur hex) | jeder Registerschreibzugriff |
| KEYS | gedrückte Tasten und Pads mit Namen, Drehrad | Zustände des TCA8418 |
| MIDI | Ports offen/zu, Fehler, Zähler je 10 s | jede Nachricht lesbar (`Note On ch1 C4 100`) |
| USB | Anstecken, Reset, Anmeldung, Deskriptoren, Endpunkte, Abstecken, serielle Konsole der Firmware | jede Übertragung (SETUP/IN/OUT, Endpunkt, Länge, NAK/STALL) |
| SPEED | alle 10 s Tempo, Befehle pro Sekunde, Ereignisse | |
| GUI | Fenstergröße, Menüwahl, Firmware gewechselt, Karte eingelegt | |
| WATCH | ein Wächter-Faden meldet, wenn Maschine, Fenster oder Ton länger als 1 s stehen | |
| CRASH | Absturz des Emulators selbst: Ausnahme, Adresse, letzte 50 Logzeilen | |

- [ ] Menü *Help > Open log*, öffnet `ptemu.log` im Editor.
- [ ] Die bisherigen `fprintf(stderr, …)` (19 Stellen) auf den Logger umstellen.

## 5. Neue Funktionen (danach, nach Wichtigkeit)

1. **Debugger für eigene Firmware:**
   - Fenster mit Registern, Speicher, Disassembler, Haltepunkten und Einzelschritt.
   - Symbole aus der `.elf` der eigenen Firmware, damit Funktionsnamen im Log und bei Faults stehen.
2. **GDB-Anschluss:** `arm-none-eabi-gdb` und VS Code können sich verbinden.
3. **Zustände sichern und laden**, wie bei VICE und WinUAE: Pause, Einzelbild, Turbo (so schnell wie möglich).
4. **SysEx** über Buchse und USB weitergeben, falls die Firmware es braucht, z. B. für Updates oder den Austausch mit Programmen.
5. **Radio-Chip** (die Quelle *Radio* ist heute stumm).
6. **Coprozessor-Befehle des Displays** ausführen statt nur melden.
7. **USB-Audio und USB-Massenspeicher**, falls die Firmware sie anbietet.
8. **Ton als WAV mitschneiden** aus dem Fenster (Menü), Screenshots in Fenstergröße.
9. **Karte aus einem Ordner** einhängen und Samples per Ziehen und Ablegen auf die Karte kopieren.
10. Danach PGO-Profil neu aufnehmen und README nachtragen.

## Was der Nutzer noch prüfen kann

- USB-MIDI mit einer echten DAW: In der Config der Firmware „Notes in: USB“ und „MIDI out: USB“ einschalten, im Menü *MIDI > USB input/output* die Ports wählen.
- Audio-Eingang mit echtem Mikrofon.
