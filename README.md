# ReBlaster16

ReBlaster16 is a driver for the Sound Blaster 16 family of sound cards. It provides WDM audio driver support for
Windows Vista and later, as well as XP x64 and Server 2003 x64.

It supports the following models:

- Sound Blaster 16
- Sound Blaster 16 PnP
- Vibra 16
- AWE32
- AWE64 / Gold

## Features

- Wave playback and recording
- Mixer controls
- FM synthesis (OPL3)
- MPU-401 MIDI

## Compatibility

- QEMU `-device sb16`
- VirtualBox
- 86Box
- Real hardware (not tested)

## Installation

- ISA PnP cards: Use Device Manager to update the driver.
- Non-PnP cards: Use `hdwwiz` to install the driver.
- ISA PnP cards on 32-bit Windows Vista and later: Install the ISA PnP bus driver first (`tools/isapnp`).
- ISA PnP cards on 64-bit Windows: Windows can't detect them (the 64-bit ISA PnP bus driver has no
  card detection). Set *Plug & Play O/S* to *No* in the BIOS so the BIOS sets up the card, then
  install it with `hdwwiz` as a non-PnP card, using the resources the BIOS gave it.

## Building

You need the Windows Driver Kit 7.1.0 to build this driver. Run `build.cmd` to build the driver.

## License

This project is licensed under the MIT License—see the [LICENSE](LICENSE) file for details.
