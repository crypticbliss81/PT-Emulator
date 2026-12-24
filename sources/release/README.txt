PT Emulator @VERSION@
=================

Runs original Polyend Tracker firmware on a Windows PC.
Not affiliated with or endorsed by Polyend.

More information: https://github.com/crypticbliss81/PT-Emulator


Getting started
---------------

You need 64-bit Windows 10 or 11. Unpack the whole zip into a folder of
your own, not into "Program Files": the emulator saves its files there.

Firmware is not included. The Tracker Community Edition (.ptf file for the
original Tracker) and its SD card files are here:
https://github.com/polyend/tracker-ce/releases

1. Unpack the SD card files into a folder. Open a terminal in the folder
   with ptemu-headless.exe and make a card image (here with 1024 MB):

   .\ptemu-headless.exe --make-card C:\path\to\folder card.vhd 1024

2. Start ptemu.exe and choose Machine > Insert SD card.
   If Windows SmartScreen shows a warning: More info > Run anyway.
3. Drop the .ptf file on the window.


Controls
--------

Left click               press a button or pad
Right click              hold it until the next right click
Mouse wheel, PgUp/PgDn   jog wheel
F1 to F8                 buttons below the screen
Arrows, Insert, Delete   same as on the Tracker
Shift                    Shift
Space / Enter            Play / Rec
Right Ctrl               Copy
Home / End               Pattern / Song
F9 / F10 / F11 / F12     File / Params / Sample Load / Master
Letter and digit rows    pads

Alt+Enter                full screen
Ctrl+D                   display only
Ctrl+S                   save a screenshot
Ctrl+R                   reload the firmware and restart
Ctrl+B / Ctrl+L          debugger / CPU and chip load


Please note
-----------

Writing firmware to a real Tracker has not been tried with a real device
yet. Use it at your own risk and back up your SD card first.

License: MIT, see LICENSE.txt. Third-party parts: see the licenses folder.
"Polyend" and "Polyend Tracker" are trademarks of Polyend.
