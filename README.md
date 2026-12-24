<p align="left"><img src="assets/karashi-logo.svg" alt="Karashi" width="480"></p>

An independent Libretro core for SEGA 8-bit and 16-bit systems.

## Systems

- **SG-1000** runs most content it has been compared with.
- **SC-3000** has its documented 2 KiB RAM, keyboard matrix and joystick interface.
- **Master System** has been compared with a reference core.
- **Game Gear** has been compared with a reference core.
- **Mega Drive and Genesis** have been compared with a reference core.
- **Mega CD and Sega CD** start discs with or without a BIOS.

## Features

- A portable Z80 interpreter.
- TMS9918 video and SEGA VDP mode 4 with scanline timing.
- NTSC and PAL timing with a Region option that applies without restarting content.
- 192, 224 and 240 line pictures.
- Band-limited SN76489 audio with Game Gear stereo.
- SEGA, Codemasters, Korean and MSX-style cartridge mappers.
- Cartridge save RAM.
- Save states with a versioned format and a checksum.
- Two controllers with named buttons.
- The Light Phaser, paddle and Sports Pad on either Master System port.
- SC-3000 keyboard input through the documented Intel 8255 matrix.
- Pickles controller discovery, SRAM, autosave, save-state and run-ahead compatibility.
- A complete Motorola 68000 interpreter with documented cycle counts.
- The Mega Drive VDP with window, shadow and highlight, sprite limits and DMA.
- YM2612 FM sound mixed with the PSG.
- Three and six button Mega Drive controllers.
- Two SH-2 CPUs with their on-chip modules, the 32X frame buffers and PWM sound.
- An SH-2 recompiler for AArch64, with the interpreter used everywhere else.
- The Mega CD sub 68000, graphics unit, PCM sound, CD audio and backup RAM.
- A built-in Mega CD BIOS and 32X start-up, so neither needs a firmware file.
- CUE, ISO, CHD and M3U disc images, with disc changes from the frontend's menu.

## BIOS

Karashi uses firmware from the frontend's system directory when available. Mega Drive, Master System and Game Gear boot directly from the cartridge when their BIOS is missing.

| System | Optional firmware |
|---|---|
| Mega Drive | `bios_MD.bin` |
| Mega CD and Sega CD | `bios_CD_U.bin`, `bios_CD_E.bin` or `bios_CD_J.bin` by region |
| 32X | `bios_MD.bin`, and `32X_G_BIOS.BIN`, `32X_M_BIOS.BIN` and `32X_S_BIOS.BIN` together |
| Master System | `bios_U.sms`, `bios_E.sms` or `bios_J.sms` by region, with `bios.sms` as a fallback |
| Game Gear | `bios.gg` |
| SG-1000 and SC-3000 | None |

No system needs a firmware file. Karashi uses its own Mega CD BIOS and 32X start-up when the files are missing. A Mega CD BIOS file adds SEGA's start screen, CD player and backup RAM manager.

Game Gear cartridges that run in Master System mode always boot directly from the cartridge.

## Options

| Option | Choices |
|---|---|
| Region | Auto, Export NTSC, Export PAL, Japan NTSC |
| Mega Drive controller | 3 button, 6 button |
| Sprites per line | Original limit, No limit |
| Firmware | System folder, Built in |
| Mega-CD backup RAM cartridge | Disabled, Enabled |
| 32X recompiler | Enabled, Disabled |

Firmware, the backup RAM cartridge and the 32X recompiler change after a restart.

## Mega CD saves

- The save file holds the 8 KiB of internal backup RAM followed by the 128 KiB cartridge.
- The built-in BIOS reads and writes the same backup RAM layout as SEGA's.
- Files made with either one work with the other.

## Building

```sh
make -j2
make check
```

- `make check` runs the component tests and loads the core through the Libretro interface.
- `make tools` builds the capture, benchmark, probe and exerciser tools.
- `m68kvec` runs 68000 single instruction test vectors.
- `ramdiff` compares the system RAM of two cores frame by frame.
- `tools/compare.py` compares frames with a reference core.
- `tools/audio_compare.py` compares average samples with a reference core.
- `tools/hashes.py` checks that two builds give the same video and audio.
- `KARASHI_REFERENCE_SYSTEM_DIR` can give the reference process a separate system directory.

```sh
make BUILD_DIR=build-aarch64 CC=aarch64-buildroot-linux-gnu-gcc
```

- The default optimisation level is `-O3`.
- Pass other flags through the environment, as in `CFLAGS="-O2 -g" make`.
- `make CFLAGS=...` replaces the required `-fPIC`, `-fvisibility=hidden` and `-std=c11` flags.
- A profile-guided build is optional and takes three steps:

```sh
make BUILD_DIR=build-aarch64-pgo CC=aarch64-buildroot-linux-gnu-gcc PGO=generate PGO_DIR=/tmp/kpgo
# run the instrumented core on the device over representative content, then copy /tmp/kpgo back
make BUILD_DIR=build-aarch64-pgo CC=aarch64-buildroot-linux-gnu-gcc PGO=use PGO_DIR=$PWD/build-aarch64-pgo/pgo-data
```

- The generate and use builds must share the same `BUILD_DIR` path.
- Profiles go stale when the source changes, and GCC warns about each changed function.

## Documents

- [ATTRIBUTION.md](ATTRIBUTION.md) holds the upstream acknowledgements and licence findings.
- [SOURCES.md](SOURCES.md) holds the approved public specifications.
- [ROADMAP.md](ROADMAP.md) holds implementation status, validation gates and unresolved work.

