# PT Emulator

**Runs original Polyend Tracker firmware on a Windows PC.**

![The pattern editor of the Tracker Community Edition running in the emulator](images/pattern.png)

*Tracker Community Edition 1.2.0b, captured in the emulator.*

PT Emulator recreates the hardware of the original Polyend Tracker: the processor (NXP Kinetis MK66, Cortex-M4F), the display chip, audio, buttons and pads, SD card, MIDI and USB. It loads the same `.ptf` files as the device, unmodified. This lets you try out firmware, or debug your own, before it goes onto real hardware.

PT Emulator is an independent project and not affiliated with or endorsed by Polyend.

## Features

- **Several firmwares side by side:** drop a `.ptf` file on the window to add it, then switch in the **Firmware** menu. Each kind of firmware keeps its own device settings.
- **Complete front panel:** screen, buttons, pads and jog wheel, by mouse or PC keyboard. Sharp at any window size, with full screen and display-only modes.
- **MIDI and audio:** connect PC MIDI ports to the Tracker's MIDI jacks or its USB MIDI, and record from a PC audio input.
- **Firmware updates like on the device:** the bootloader is emulated too and flashes from the SD card.
- **Debugger:** disassembly, registers, memory, breakpoints, watchpoints and single steps, plus the load of the CPU and each chip.
- **Automated tests:** a version without a window presses buttons, sends MIDI and saves screenshots and audio.
- **Write to a real Tracker:** checks the running firmware and copies it to the device's SD card.

## Which firmware works?

| Firmware | Status |
| --- | --- |
| [Tracker Community Edition](https://github.com/polyend/tracker-ce) (CE) | Works, main test firmware |
| OpenTracker 2.2.8 | Works |
| Firmware for Tracker+ or Tracker Mini | Not supported, different hardware |

## Getting started

You need 64-bit Windows 10 or 11, a firmware file for the original Tracker, and the files for its SD card. For the Community Edition, both are on its [release page](https://github.com/polyend/tracker-ce/releases).

1. Download `PT-Emulator_….zip` from the [latest release](https://github.com/crypticbliss81/PT-Emulator/releases/latest) and unpack it into a folder of your own.
2. Unpack the SD card files into another folder and turn it into a card image, here with 1024 MB:

   ```powershell
   .\ptemu-headless.exe --make-card C:\path\to\folder card.vhd 1024
   ```

3. Start `ptemu.exe` and choose the image under **Machine > Insert SD card**. If Windows SmartScreen shows a warning, choose **More info > Run anyway**.
4. Drop the `.ptf` file on the window.

The emulator remembers the firmware and the card. The firmware writes to the card image, so keep a copy if its contents matter to you.

## Controls

| PC | Tracker |
| --- | --- |
| Left click | Press a button or pad |
| Right click | Hold it until the next right click, for example Shift |
| Mouse wheel, `PgUp` / `PgDn` | Jog wheel |
| `F1` to `F8` | Buttons below the screen |
| Arrows, `Insert`, `Delete`, `Shift` | Same as on the Tracker |
| `Space` / `Enter` / right `Ctrl` | Play / Rec / Copy |
| `Home` / `End` | Pattern / Song |
| `F9` / `F10` / `F11` / `F12` | File / Params / Sample Load / Master |
| Letter and digit rows | Pads |

| Shortcut | Emulator |
| --- | --- |
| `Ctrl+O` | Open firmware |
| `Ctrl+R` | Reload the firmware from its original location and restart, handy after a new build |
| `Ctrl+S` | Save a screenshot |
| `Alt+Enter` / `Ctrl+D` | Full screen / display only |
| `Ctrl+B` / `Ctrl+L` | Debugger / CPU and chip load |

## Writing firmware to a real Tracker

**Firmware > Write the running firmware to a real Tracker** checks the file, runs it briefly in the emulator, copies it to the SD card and compares the copy. The Tracker is only flashed when you start the update on the device itself.

> [!WARNING]
> This function has not been tried with a real Tracker yet. Firmware that runs in the emulator can still fail on the device. Use it at your own risk, back up your SD card, and read the [recovery steps of the Tracker CE](https://github.com/polyend/tracker-ce#4-flashing-on-hardware--emergency-recovery) first.

## Extras with the adapted CE

`sources\build_ce.ps1` builds a CE with `_EP` in its name. In the emulator, it adds two things:

- **Drop WAV files on the window:** each one is loaded into the next free instrument slot. The USB cable must be connected in the **Machine** menu.
- **Extended panel** (**Machine** menu): the pattern editor shows 19 rows instead of 15.

## Running without a window

```powershell
.\ptemu-headless.exe firmware.ptf --card copy.vhd --ms 18000 --press 15000:b28 --press 15700:p26 --screenshot screen.bmp --wav sound.wav
```

This runs 18 seconds of Tracker time, presses a button and a pad, and saves the screen and the sound. Exit code 3 means that the firmware crashed. Start the program without arguments to list all options.

## Known limits

- Timing is approximate, not cycle-accurate.
- The memory protection unit and unprivileged mode are not emulated.
- USB audio, USB mass storage and radio reception are missing.
- The display chip does not support images, video or some of its built-in controls. Its built-in fonts are replaced by Roboto Mono.

## Building from source

The compiler is [llvm-mingw](https://github.com/mstorsjo/llvm-mingw/releases). Unpack it to `sources\toolchain\llvm-mingw-20261202-ucrt-x86_64`, close the emulator and run this in the project folder:

```powershell
powershell -ExecutionPolicy Bypass -File sources\build_windows.ps1
```

This creates `ptemu.exe` and `ptemu-headless.exe`. `sources\tests\run.ps1` runs the tests, and `sources\build_release.ps1 -Version 0.1` packs the zip for a release.

The [manual](sources/HANDBUCH.md) (in German) covers everything in detail, including the debugger, MIDI, the bootloader and all tests.

## License and credits

PT Emulator is released under the [MIT license](LICENSE). Other licenses apply to these parts:

- The [Polyend Tracker Community Edition](https://github.com/polyend/tracker-ce) is covered by its [own license](sources/tracker-ce-main/LICENSE): MIT with a commercial clone restriction. Its third-party components are listed in the [NOTICE](sources/tracker-ce-main/NOTICE.md).
- The replacement font is based on Roboto Mono, under the Apache License 2.0.
- "Polyend" and "Polyend Tracker" are trademarks of Polyend.
