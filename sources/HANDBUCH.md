# PT Emulator

Emuliert die Hardware des originalen Polyend Tracker (Kinetis MK66) auf dem PC
und startet unveränderte `.ptf`-Firmware. Tracker+ und Mini werden nicht
unterstützt. Kein offizielles Polyend-Produkt.

## Starten

`ptemu.exe` doppelklicken. Firmware und SD-Karte merkt sich das
Programm in `ptemu.ini`.

## Firmware

- Neue Firmware: `.ptf` ins Fenster ziehen oder *Firmware > Open firmware*. Beim
  ersten Laden legt das Programm unter `firmware` einen Ordner für diese Art von
  Firmware an (z. B. `Polyend Tracker CE`, `OpenTracker`) und kopiert die Datei
  hinein. Erkannt wird OpenTracker am Inhalt, die anderen am Dateinamen.
- Im Ordner jeder Firmware liegt ihre eigene `eeprom.bin` mit den
  Geräte-Einstellungen (löschen = Werkszustand). Die SD-Karte teilen sich alle,
  wie am Gerät.
- Im Menü *Firmware* stehen alle Firmwares zum Umschalten. Ordner lassen sich im
  Explorer umbenennen, das Menü zeigt den Ordnernamen.
- Nach jedem Neubau: **Ctrl+R** holt die Firmware neu von dort, wo sie
  ursprünglich herkam (steht in `sources.ini` im Ordner), und startet neu.
- **Bootloader wie am Gerät:** Der Tracker hat einen eigenen kleinen Chip, der
  die Firmware von der SD-Karte flasht. Der Emulator bildet ihn nach. Liegt eine
  `.ptf` in `/Firmware` auf der Karte, flasht sie *Config > Firmware > Firmware
  update* in der Firmware selbst. Danach startet der Tracker mit der neuen
  Firmware. Sie landet dabei auch in der Bibliothek, mit ihrer eigenen
  `eeprom.bin`. Schlägt etwas fehl, startet die alte Firmware wieder und ein
  Hinweis erscheint.
- *Firmware > Press the bootloader button* ist der versenkte Notfall-Knopf
  (Reset-Loch). Er flasht die zuletzt gewählte Datei aus `/Firmware/_fwinfo`,
  sonst die erste `PolyendTrac*.ptf` in `/Firmware`. Wie der echte Chip das genau
  auswählt, ist nicht belegt. Danach wie am Gerät den Power-Knopf drücken.
- **Auf einen echten Tracker schreiben:** *Firmware > Write the running firmware
  to a real Tracker* legt die laufende Firmware als Datei nach `/Firmware` auf
  die SD-Karte des Geräts. Geflasht wird dabei nichts; das macht später der
  Bootloader des Trackers, wenn man am Gerät das Update startet. Der Weg zur
  Karte: mit der Community Edition *Config > USB > Storage* am Tracker (das
  Laufwerk meldet sich als „Polyend Tracker SD“), sonst die Karte in einen
  Kartenleser. Vorher prüft das Programm:
  - die ganze HEX-Datei (Prüfsummen, nur Adressen im 1-MB-Flash, Startvektoren,
    kein Sperren des Chips),
  - einen Probelauf von 4 s im Emulator (kein Absturz, Display geht an),
  - den Namen (`PolyendTrac…`, 15 bis 31 Zeichen, `.ptf`; sonst schlägt es einen vor).

  Die Datei wird unter einem Zwischennamen geschrieben, direkt vom Medium
  zurückgelesen und verglichen und erst dann umbenannt. Liegt keine andere
  Firmware auf der Karte, kommt eine CE aus der Bibliothek als Rückfall dazu.
  Danach wird das Laufwerk ausgeworfen, und das Fenster sagt, was am Gerät zu
  drücken ist.
- Abstürze der Firmware stehen in `ptemu.log`, die Anzahl in der Titelzeile.
- **Alt+Enter**: Vollbild (Esc verlässt es). **Ctrl+D**: nur das Display, ohne
  Bedienfeld. Beides auch im Menü *Machine*, und beides merkt sich der Emulator.
- Das Fenster lässt sich frei vergrößern. Panel und Display werden in der
  Fenstergröße neu gezeichnet, nicht hochskaliert.

## Samples ins Fenster ziehen

WAV-Dateien ins Fenster ziehen (auch mehrere auf einmal): Jede landet im
nächsten freien Instrument-Slot des emulierten Trackers, wie mit seinem
eigenen Sample Loader. Der Emulator legt die Datei dafür auf die emulierte
Karte nach `/Samples/Dropped` (gleicher Name, gleicher Inhalt: wird
wiederverwendet), danach lädt die Firmware sie. Die Titelzeile zeigt den Slot,
z. B. „kick.wav is in instrument slot 3“. Andere Formate (AIFF, MP3, FLAC …)
lädt der Tracker nicht; Umlaute im Namen werden zu `_`.

Das braucht im Emulator die CE mit `_EP` (`sources\build_ce.ps1`) und das
eingesteckte USB-Kabel (*Machine > USB cable connected*). Während Aufnahme oder
offenem Dialog lehnt die CE ab, die Meldung sagt warum.

## Erweitertes Panel (mehr Zeilen im Pattern-Editor)

Menü *Machine > Extended panel*: Das emulierte Display wird höher (800 × 592
statt 800 × 480), der Emulator startet dafür neu. Die CE mit `_EP` zeigt im
Pattern-Editor dann 19 statt 15 Zeilen; die anderen Bildschirme bleiben
800 × 480 und stehen in der Mitte. Die Einstellung steht in `ptemu.ini`
(`extended=`). Ohne Fenster: `ptemu-headless … --extended 1200`.

Mehr Zeilen gehen vorerst nicht: Der Display-Chip des Trackers fasst nur eine
begrenzte Liste von Zeichenbefehlen, und 19 volle Zeilen nutzen sie schon zu
gut 85 %. Die waagrechte Anordnung (*Pattern arrangement: Horizontal*) bleibt
bei 15 Zeilen. Auf einem echten Tracker hat die Einstellung keine Wirkung: Die
CE erkennt den Emulator an einer Prozessorkennung, die kein echter Chip hat.
Andere Firmware (offizielle, CE ohne `_EP`, OpenTracker) zeichnet wie gewohnt
oben in 800 × 480; darunter bleibt es schwarz.

## Menü View

Öffnet die Bildschirme des Trackers: Pattern, Song, Instrument Parameters, Sample
Loader, Playback, Editor, Recorder, Perform, Master, File und Config. Der Emulator
drückt dafür kurz die passende Taste, es passiert also dasselbe wie am Gerät. Ganz
unten steht der Debugger.

## Debugger

*View > Debugger* oder **Ctrl+B** öffnet ein eigenes Fenster neben dem Tracker.
Es zeigt, während die Firmware läuft und wenn sie angehalten ist:

- **Code**: der Speicher als Prozessorbefehle, mit dem Wert geladener Konstanten.
- **CPU registers**: R0-R15, xPSR, Stapelzeiger, Interrupt-Masken, Fehlerregister
  und die 32 Gleitkomma-Register. Nach einem Schritt sind geänderte Werte orange.
- **Memory**: Hexdump mit Text daneben, für Flash, EEPROM, RAM, SDRAM und
  Hardware-Register. `--` heißt: dort ist nichts, oder schon das Lesen würde etwas
  verändern (z. B. ein Datenregister leeren).
- **Chips and modules**: Zustand, Takt, Takte, Auslastung und Vorgänge jedes Bausteins.
- **CPU/IC Load** (eigenes Fenster, *View > CPU/IC Load* oder **Ctrl+L**, auch ohne Debugger): Auslastung als Balken, Höchstwert und Verlauf der
  letzten 60 Sekunden für Prozessor (Hauptprogramm und Interrupts getrennt, darunter jeder
  Interrupt einzeln), Displayliste, Chips und Busse. Die Maus über dem Verlauf zeigt den
  Wert von damals. `~` heißt: aus der Datenmenge geschätzt (DMA, USB). Wartet eine Firmware
  in einer Schleife statt zu schlafen, gilt der Prozessor als voll ausgelastet. Rot wird die
  Displayliste, sobald die längste bisher 95 % der 2048 Wörter überschritten hat.

| Taste | Wirkung |
| --- | --- |
| F5 | anhalten / weiterlaufen |
| F11, F10, Shift+F11 | ein Befehl / über einen Aufruf hinweg / bis zum Ende der Funktion |
| Ctrl+F10 | bis zur gewählten Zeile laufen |
| F9, Doppelklick, Klick links neben die Zeile | Haltepunkt setzen / entfernen |
| Ctrl+F9 | anhalten, wenn das gewählte Wort im Speicher beschrieben wird (auch per DMA) |
| Ctrl+Shift+F9 | alle Haltepunkte entfernen |
| Ctrl+P | zum aktuellen Befehl springen |
| Ctrl+Shift+F5 | neu einschalten und vor dem ersten Befehl anhalten |

In die Adressfelder kommt eine Hex-Adresse oder ein Register (`pc`, `sp`, `r3`),
dann Enter. Mausrad und Bild auf/ab blättern im Code, mit Shift im Speicher; die
rechte Maustaste bietet mehr. Schließen lässt die Firmware weiterlaufen; ein
Haltepunkt öffnet das Fenster wieder. Der Debugger zeigt nur an, er ändert keine
Werte, und Zusehen oder Anhalten verändert den Ablauf der Firmware nicht.

**Was die Takte bedeuten:** Der Emulator arbeitet nicht jeden Takt jedes Bausteins
einzeln ab, sondern Ereignis für Ereignis. Gezählt werden die Takte der wirklich
emulierten Arbeit: Bits auf einem Bus, Pixel der Bilder, Takte der Tonausgabe. Ein
Strich heißt, dass es für den Baustein keine Zählung gibt.
## Bedienung

| PC | Tracker |
| --- | --- |
| Linksklick / Rechtsklick | Taste drücken / Taste einrasten (z. B. Shift) |
| Mausrad, Bild auf/ab | Drehrad |
| F1-F8 | Tasten unter dem Bildschirm |
| Pfeile, Einfg, Entf, Shift | wie beschriftet |
| Leertaste / Enter / Strg rechts | Play / Rec / Copy |
| Pos1 / Ende | Pattern / Song |
| F9 / F10 / F11 / F12 | File / Params / Sample Load / Master |
| Ziffern- und Buchstabenreihen | Pads |

## MIDI

Im Menü *MIDI* Ein- und Ausgang wählen. *Input/Output (MIDI jack)* ersetzen die
MIDI-Buchsen des Trackers, *USB input/output* seine USB-MIDI-Schnittstelle. In
der Config der Firmware (MIDI > Notes in, MIDI out, Clock …) also "MIDI jack"
oder "USB" einschalten. SysEx wird nicht weitergegeben.

Der Emulator spielt dazu einen PC am USB-Kabel: Er meldet den Tracker an wie
Windows (Gerät 16D0:0E9F, MIDI, Seriell, RawHID) und fragt ihn jede Millisekunde
ab. *Machine > USB cable connected* zieht das Kabel ab und steckt es wieder an.
Die serielle Konsole der Firmware landet in `ptemu.log`.

## Audio-Eingang

Im Menü *Audio* ein Aufnahmegerät des PCs wählen. Es liegt gleichzeitig an der
Line- und an der Mikrofonbuchse an; welche aufgenommen wird, entscheidet die
Quelle im Sample Recorder. Der Mikrofoneingang braucht wie am Gerät Verstärkung
(*Gain*): Voll ausgesteuert entspricht das PC-Signal dort nur 100 mV. Line
übernimmt den Pegel bei Gain 0 unverändert.

## SD-Karte

Die Karte ist eine Image-Datei (`.vhd`, FAT32). Neue Karte aus einem Ordner:

    ptemu-headless.exe --make-card <Ordner> <karte.vhd> <MB>

## Automatische Tests ohne Fenster

    ptemu-headless.exe fw.ptf --card karte.vhd --ms 18000 --press 15000:b28 --press 15700:p26 --screenshot bild.bmp --wav ton.wav

`b` = Taste (0-7 unter dem Bildschirm, 8-32 der 5x5-Block von links oben),
`p` = Pad 0-47, `w` = Power. `--midi 17000:903C64` schickt Bytes an den MIDI-Eingang.
`--usb` steckt das USB-Kabel ein, `--usb-midi 17000:903C64` schickt dann eine Nachricht über USB-MIDI.
`--scale 2` zeichnet den Screenshot in doppelter Auflösung.
`--audio-in ton.wav` spielt eine 16-Bit-WAV (44,1 kHz) in Schleife in den Audio-Eingang. Rückgabewert 3 heißt: Die Firmware ist abgestürzt.
`--bootloader 10000` drückt nach 10 s den Bootloader-Knopf; der Bericht nennt, was geflasht wurde.
Die Firmware schreibt auf die Karte, für Tests also eine Kopie nehmen.

## Bauen

    powershell -ExecutionPolicy Bypass -File sources\build_windows.ps1

Quellen, Werkzeuge und Zwischenstände liegen in `sources`. Die Programme landen
direkt in diesem Ordner. Der Emulator muss dabei geschlossen sein.

## Referenzwerte prüfen

    powershell -ExecutionPolicy Bypass -File sources\tests\reference.ps1

Startet 18 Szenarien gleichzeitig (8 Bildschirme, einer in 3-fach, Audio-Eingang,
Wiedergabe, MIDI über Buchse und USB, 3 mit OpenTracker, 2 mit dem Bootloader: CE flasht
OpenTracker von der Karte) und vergleicht Screenshots, Ton und Bericht
per Prüfsumme mit `sources\tests\ref\reference.txt`. Wer absichtlich etwas ändert,
nimmt die Werte mit `-Record` neu auf.

## Testreihe

    powershell -ExecutionPolicy Bypass -File sources\tests\run.ps1

Prüft rund 1070 Befehlsformen mit Zufallswerten (Register, Flags, Speicher, FPU)
und die Fälle für Faults, Interrupts, Stack und Schlafmodus. Die erwarteten Werte
stammen aus eigenen Modellen nach dem ARMv7-M-Handbuch. Dazu die
Firmware-Bibliothek, den Firmware-Writer (mit einem Ordner als Karte), das
Schreiben auf die Karte, den Disassembler (gegen LLVM) und den Debugger. Nach
jeder Änderung an `cpu.cpp`, `thumb.cpp` oder `fpu.cpp` laufen lassen.
## Grenzen

- Das Zeitverhalten ist angenähert, nicht zyklusgenau.
- Speicherschutz (MPU) und der unprivilegierte Modus sind nicht nachgebildet.
- Es fehlen: USB-Audio und USB-Massenspeicher, Radioempfang (die Quelle *Radio* bleibt stumm).
- USB überträgt ganze Pakete ohne Bit-Timing und ohne Übertragungsfehler.
- Der Coprozessor des Displays kann die Befehle, die CE und OpenTracker brauchen
  (Text, Verlauf, Knopf, Zahl, Schriften, Speicherbefehle, zlib-Entpacken, Matrix).
  Bilder (`CMD_LOADIMAGE`), Video und die übrigen Bedienelemente fehlen; der
  Headless-Bericht nennt sie mit `*`.
- Die Schriften aus dem ROM des Displaychips sind durch Roboto Mono ersetzt.
