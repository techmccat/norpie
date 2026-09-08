# norpie, aka NORway ported to RP2350B

Teensy++ 2.0 has been discontinued years ago and is now somewhat hard to find,
so I ported [NORway](https://github.com/hjudges/NORway) to the first modern and cheap
board I could find that had the required amount of contiguous GPIO pins.

It keeps compatibility with the original host-side program,
which has been ported to python3.

# Hardware

The firmware as of now is targeting the
[WeActStudio RP2350B Core Board](https://github.com/WeActStudio/WeActStudio.RP2350BCoreBoard),
but it should be easy to port to other RP2350B boards
by adjusting #defines and GPIO init code to the new pin numbers
to avoid clashing with buttons/LEDs and whatnot that might be on the board.

Read and buffered write have been tested to work on a now-booting CECH-3000 slim with Macronix NOR. 
vwrite is broken (second sector erased and not written to before verification?) but I don't think
I'll bother with fixing it, standard buffered write also does a verification pass at the end
and it's fast enough for me.

# Installation

1. Download or compile the binary, then flash it to the dev board. 
UF2 files can be flashed by holding BOOTSEL while plugging/resetting the board
and pasting the file to the emulated storage device presented to the computer.
2. (probably optional) remove the 0 Ohm resistor connecting GPIO 0 to the 10k pullup.
It should be leftmost resistor below the USB connector when reading the silkscreen upright.
3. Wire up the NOR according to the table below
(pinouts can be found [on the wiki](https://www.psdevwiki.com/ps3/Hardware_Flashers))
4. Connect to a PC
5. Use the NORway.py script to dump the flash or write to it


| NOR | GPIO |
|---|---|
|A0-22| 0-22 |
|D0-16| 32-47|
|CE   | 26   |
|OE   | 27   |
|RESET| 28   |
|WE   | 29   |
|RY/BY| 30   |
|TRIST| 31   |
|Any ground|Any ground|

I recommend using silicone coated stranded core wires, 
they bend well and don't melt when you solder them, but you probably already know.
![board wired up](img/kte-wired-up.jpg)

# Building

Once you have obtained the [pico-sdk](https://github.com/raspberrypi/pico-sdk) and a supported compiler, you can set up the build by running

```bash
cmake -S . -B build -DPICO_SDK_PATH=<your pico-sdk path>
```

You can then build the executable with
```bash
cmake --build build --target norpie
```

This will output elf/bin/uf2 files in the build directory.
