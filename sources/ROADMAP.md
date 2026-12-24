# ROADMAP PT Emulator

## Erledigt

### 2026-12-17
- Cortex-M4F-Kern mit Thumb-2 und FPU, Ausnahmen, NVIC, SysTick, Schlafmodus, Lockup.
  Kerntests: 1072 Befehlsformen mit Zufallswerten, 87 Ausnahme- und Systemfälle.
- MK66: Takt (MCG), PIT, DMA, I2S, I2C, SPI2, UART4, GPIO, CRC, Flash-Controller, Watchdog.
- Display FT812: Displaylisten, Renderer in Fenstergröße, Ersatzschriften aus Roboto Mono.
- Audio aus (Codec SGTL5000) und ein (Line, Mikrofon mit Gain, Radio-Stummschaltung).
- Tasten (TCA8418), Pads, Drehrad, LEDs der Pads.
- MIDI-Buchsen über die MIDI-Ports des PCs.
- SD-Karte als FAT32-Image (`.vhd`), Karte aus einem Ordner anlegen.
- USB: Tracker als Gerät, nachgebildeter PC als Host, USB-MIDI, serielle Konsole ins Log.
- Fenster mit Panel, Menü, Ziehen und Ablegen einer `.ptf`, Ctrl+R zum Neuladen.
- Headless-Programm für Tests: Tasten, Pads, Drehrad, MIDI, USB-MIDI, Screenshot, WAV.

### 2026-12-18
- Sicherung `sources\build\sicherung_2026-12-18`.
- Referenzwerte: `tests\reference.ps1`, 13 Szenarien, 53 Prüfsummen.
- Ordner wie BlissDaw und Notemaster: alles außer exe, ini und Nutzerdaten in `sources`.
  `build.ps1` heißt jetzt `build_windows.ps1`. `handoff.md` neben der exe.
- SPI2 mit DMA (TX und RX) und End-of-Queue-Flag. Gebraucht von OpenTracker.
- Coprozessor des FT812 (`ft812_cmd.cpp`): Displaylisten-Wörter, DLSTART, SWAP, TEXT, BUTTON,
  NUMBER, GRADIENT, Farben, MEMWRITE/SET/ZERO/CPY/CRC, APPEND, REGREAD, INFLATE (eigener
  zlib-Entpacker), GETPTR, Matrix-Befehle, SETFONT/SETFONT2/ROMFONT, SETBITMAP, SETROTATE.
  OpenTracker 2.2.8 startet damit und zeigt alle Bildschirme. 3 OT-Szenarien in den Referenzen.
- Firmware-Bibliothek: je Art ein Ordner unter `firmware` mit eigener `eeprom.bin`, Menü
  *Firmware* zum Umschalten, Ctrl+R holt einen Neubau vom ursprünglichen Ort.
- Bootloader-Chip: PTA1 low → `/Firmware/_fwinfo` lesen, `/Firmware/<Name>` flashen, neu starten.
  Notfall-Knopf im Menü und `--bootloader ms`. FAT32-Leser `cardfs.cpp`. Geflashte Firmware kommt
  in die Bibliothek. 2 Szenarien mehr in den Referenzen (75 Prüfsummen).

- Firmware-Writer *Firmware > Write the running firmware to a real Tracker*
  (`firmware_writer.cpp`, `firmware_probe.cpp`, Regeln in `firmware_rules.h`): Bild prüfen,
  Probelauf, Laufwerk finden (CE-Storage „Polyend Tracker SD“ oder Kartenleser), schreiben,
  vom Medium zurücklesen, Rückfall-Firmware, auswerfen, Anleitung. Test `tests\writer_test.cpp`.
  Nie am Bootloader vorbei direkt in den Flash.

- Tracker Panel, Schritt 1: eigene Firmware für das echte Gerät (`sources\panel`, 4,6 KB, C,
  gebaut mit clang/ld.lld der Werkzeugkette): Tastenchips (TCA8418 an I2C0 und I2C2), Drehrad
  (FTM2), Power-Knopf (PTC3) als USB-MIDI (`src\panel_protocol.h`). Im Emulator automatisch
  erkannt (`panel_input.h`, `checkPanel()` in `gui.cpp`). Test `tests\panel_test.cpp`.

- Tracker Panel in der CE: *Config > USB > Emulator panel*, Power oder Kabel ziehen beendet ihn.
  Gleiches Protokoll und gleiche USB-Kennung wie die Panel-Firmware. CE-Bau unter Windows
  (`sources\build_ce.ps1`), Prüfung in `run.ps1`.

- Vollbild (Alt+Enter) und „nur Display“ (Ctrl+D) im Fenster.
- Samples per Drag & Drop in den nächsten freien Slot (CE mit `_EP`), echten Tracker per Menü *Hardware*
  in Storage- oder Panel-Modus schalten und wieder zurück (SysEx, `remote.h`). Am echten Gerät noch zu prüfen.
- Panel mit USB-Speicher: Im Panel-Modus der CE ist die Karte zugleich ein Laufwerk, der Emulator
  kopiert Gespeichertes darauf (`card_mirror`, Test `mirror_test`). Am echten Gerät noch zu prüfen.

- Extended panel, Stufe 1: Menü *Machine > Extended panel*, Display 800 × 592, Pattern-Editor der
  `_EP`-CE mit 19 statt 15 Zeilen, andere Bildschirme mittig. Erkennung über die Prozessorkennung
  „PTEMULATOR“ (nur im Emulator). Test in `run.ps1` („CE extended panel“).

### 2026-12-22
- Echter Tracker als Bedienfeld ausgebaut (Panel-Erkennung, `card_mirror`, Menü *Hardware*): Der
  Emulator ist reine Software, die Funktion lebt als VST weiter. Die Punkte oben dazu sind Geschichte.
- Debugger (Ctrl+B): Disassembler, Register, Hexdump, Zustand und Takte aller Bausteine,
  Haltepunkte, Stopp beim Schreiben, Einzelschritte. Tests `debug_test`, `disasm_test`.
- Panel-Firmware und Panel-Modus der CE entfernt.
- Menü *View*: Bildschirme des Trackers und der Debugger.
- Bau und Testreihe laufen parallel.
- SPI2: TFFF bleibt gesetzt. PolyendTracLooperv11 zeigt jetzt sein Bild; Referenz `ot-play report`
  neu, weil OpenTracker dadurch etwas schneller zeichnet (35 statt 33 Bilder), Bild und Ton gleich.

### 2026-12-24
- Load-Fenster, *View > CPU/IC Load* (Ctrl+L): Auslastung von Prozessor, Interrupts, Displayliste, Chips
  und Bussen mit Verlauf. PGO-Profil neu.
- Icon „PTE“ im Pixelstil für exe, Taskleiste und Fenster (`sources\res`).

## Extended panel, nächster Schritt
- **Extended panel, Stufe 2**: Eine größere Displayliste nur im Emulator (das echte FT812 fasst
  2048 Wörter, 19 volle Zeilen brauchen gut 1800), dann deutlich mehr Zeilen und auf breiten
  Bildschirmen mehr Spuren. Popups im Pattern-Editor (Fill, Notentastatur) sitzen noch an ihrer
  alten Stelle oben.

## Offen beim Writer
- Mit einem echten Tracker ausprobieren: Erkennen im Storage-Modus, Auswerfen über
  `CM_Request_Device_EjectW`, Update am Gerät. Bisher nur mit einem Ordner als Karte getestet.

## Als Nächstes (Umbau, siehe `AUFGABEN.md`)
1. Einzeln übersetzte Teile mit `tools.ps1` und `.key`-Prüfsummen, Schnellbau und Lieferbau.
   `gui.cpp`, `soc.cpp`, `devices.h`, `thumb.cpp` aufteilen.
2. Tests in Gruppen (`test_windows.ps1 -Nur …`), Referenzen in `tests\ref`, Menüfolgen als
   Bausteine in `tests\steps.ps1`. Ton-Referenz mit echter Note (Projekt mit Sample auf der
   Testkarte).
3. Logger `log.cpp` wie `blog.c`: Kategorien, Stufen, Ringpuffer, eigener Schreib-Faden,
   `==== end ====`, Wächter-Faden, Help > Open log.

## Neue Funktionen (nach Wichtigkeit)
1. **Coprozessor, Rest:** `CMD_LOADIMAGE` (JPEG/PNG), Bedienelemente (KEYS, PROGRESS,
   SLIDER, SCROLLBAR, TOGGLE, GAUGE, CLOCK, DIAL, SPINNER), SNAPSHOT, Video. Erst, wenn eine
   Firmware sie braucht (Headless-Bericht zeigt sie mit `*`).
2. **Debugger, Rest:** Symbole aus der `.elf`, damit Funktionsnamen im Code, im Log und in
   Fault-Berichten stehen; Register und Speicher ändern.
3. **GDB-Anschluss** für `arm-none-eabi-gdb` und VS Code.
4. **Zustände sichern und laden** wie VICE und WinUAE, Pause, Einzelbild, Turbo.
5. **SysEx** über Buchse und USB weitergeben.
6. **Radio-Chip** (Quelle *Radio* ist heute stumm).
7. **USB-Audio und USB-Massenspeicher**, falls die Firmware sie anbietet. OpenTracker hat einen
   Modus „USB Storage“.
8. **Ton als WAV mitschneiden** aus dem Fenster, Screenshots in Fenstergröße.
9. **Karte aus einem Ordner** einhängen, Samples per Ziehen und Ablegen auf die Karte.
10. Danach PGO-Profil neu aufnehmen und README nachtragen.

## Ideen
- Cache-Controller LMEM (PCCCR/PSCCR) nachbilden statt nur speichern; OpenTracker benutzt ihn.
