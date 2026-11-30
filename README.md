# Fireside SDR

A native Linux application for the **FlexRadio FLEX-5000A**, the FireWire (DICE) transceiver. It is written in C++17 with Qt 6 and talks to the radio
directly over FireWire, with no Windows, no PowerSDR and no Wine. The 5000A is a legacy radio and PowerSDR does not run on Linux, so this keeps it on the air.

This is an independent, unofficial project. It is not made, endorsed or supported by FlexRadio. See [NOTICE](NOTICE) for credits and licences.

![FT8 on 40 m: the full 192 kHz band with spectrum, waterfall, band plan and decodes](screenshots/ft8.png)
*FT8 on 40 m from a real recording: 192 kHz of band, the RSGB band plan along the top, decodes on the left and the FT8 send card on the right.*

## What it does
- **Receive:** the radio's own I/Q stream at 48, 96 or 192 kHz (switch live), spectrum and waterfall, USB / LSB / AM (synchronous) / CW / FM with CTCSS
  and the UK repeater channels, AGC, noise blanker, notches, NR and NR2 (spectral noise reduction from WDSP), band memory, a 60 s replay buffer
  (**Grab 30 s** after the fact) and recording.
- **Decoders:** FT8 (94 % of WSJT-X's decodes on the same recordings) and FT4 with an auto-sequencer, caller queue and Attended CQ; CW, PSK31 and RTTY;
  WSPR through WSJT-X's `wsprd`, with optional wsprnet.org upload.
- **Transmit:** FT8 / FT4, CW (paddle, straight key or typed text, semi break-in), SSB voice (EQ, leveler, compressor, VOX), FM (simplex and through
  repeaters, CTCSS, 1750 Hz burst), AM (25 W carrier), a WSPR beacon, and keying by other programs over CAT. Every over goes through one transmit gate
  with power, SWR, reflected-power and time limits.
- **Tuner and antennas:** the internal ATU on ANT1–ANT3 with a memory per band and per antenna, receive and transmit antenna per band, the rear TX outputs
  as band switches, and **firesidecal**, a guided command-line calibration into a dummy load: drive at several powers, power meter and S-meter on each band in one go.
- **Around the radio:** logging to a [Wavelog](https://www.wavelog.org/) server (worked-before and DXCC / grid highlights on decodes), QRZ.com lookups,
  PSK Reporter, and a Hamlib NET rigctl server with two virtual audio devices, so WSJT-X, JS8Call, fldigi and others can use the radio.
- **Command-line tools:** `firesidectl` (Python control and test tools), `firesidetx` (offline transmit rendering), `firesidecal` (guided calibration into a dummy load), `firesidekey` (keying, key-jack test and
  the PA bridge null), `cwbench` (CW decoder scoring on recordings).

| CW on 40 m during a contest | Antennas per band |
|---|---|
| ![CW decoder copying a contest station on 40 m](screenshots/cw.png) | ![Antennas tab: receive and transmit antenna per band, rear TX outputs](screenshots/antennas.png) |

## Status
Developed on one FLEX-5000A (M0OML), on the air since November 2026.

| Works on the air | Built and tested, not yet used on the air |
|---|---|
| Receive at 48/96/192 kHz, all receive modes and decoders | AM transmit |
| FT8 and FT4 QSOs with auto-sequence and Wavelog logging | FM through a repeater (shift) |
| CW with a paddle; SSB and simplex FM voice | The rear TX outputs as band switches |
| ATU tune on ANT1–ANT3, power and SWR meters | |
| WSPR beacon; keying by WSJT-X and other programs over CAT | |

The radio's own SWR bridge over-reads on a good load (1.4 to 3.0, depending on band); see [analysis/swr-meter.md](analysis/swr-meter.md).

## You need
- A FLEX-5000A and a FireWire (IEEE 1394) card. The kernel's `firewire-ohci` stack and `snd-dice` driver are used; `system/` has the udev rules and the
  PipeWire / WirePlumber rule that keeps the sound server off the radio's card (`system/setup-system.sh` installs them).
- Qt 6 (Widgets, Network; Multimedia optional), CMake, Ninja, a C++17 compiler, ALSA, and FFTW3 for NR2.
- Python 3 for the tools in `tools/`. WSJT-X if you want WSPR (for `wsprd`).

## Build and run
    cmake -S app -B build -G Ninja && cmake --build build
    build/gui/fireside              # the radio
    build/gui/fireside --simulate   # a simulated radio: practise with nothing connected
    build/firesidecal               # once per radio, before transmitting: guided calibration into a dummy load (app closed)

Press **48**, **96** or **192** on the Radio screen to start the radio and receive. The first start saves a read-only copy of the radio's EEPROM; after that,
run `firesidecal` once with a dummy load before transmitting. **Open file...** plays any I/Q recording without a radio.
`system/install-launcher.sh` adds a desktop launcher.

Tests (no radio is ever opened by a test; tests that need one radio's EEPROM image skip themselves without it):

    ctest --test-dir build --output-on-failure
    python3 -m unittest discover -s tools/tests

## Transmitting: read this first
This program puts RF on the air. **You are responsible for your licence conditions, your antenna, your hardware and your signal.** There is no warranty
(see the licence).
- It transmits only when you press a transmit button, or when another program keys it over CAT while you have ticked **Let other programs key** (never
  remembered). The only code that keys the radio is the transmit gate (`app/core/include/fireside/tx_gate.h`), with static checks in `tools/tests/test_tune_guard.py`.
- There are no band-plan or band-edge restrictions: keeping within your licence is up to you. The limits are technical ones (power, SWR, reflected power, time).
- **Calibrate before transmitting:** close the app, put a dummy load on one antenna jack and run `build/firesidecal`. It asks its questions, measures
  each band's drive level at 5, 20 and 50 W into the load, and writes this radio's calibration file only after you confirm. There is no built-in drive
  level, and the app refuses to transmit on a band that has not been calibrated. Check the first overs with an external meter.
- The app never writes the radio's EEPROM. It reads it at start-up and keeps a read-only backup copy the first time.

## Documentation
- [User guide](app/USER-GUIDE.md): using the app, every transmit mode, WSJT-X and other programs, logging.
- [app/README.md](app/README.md): features and architecture in detail, for developers.
- [protocol/](protocol/README.md): the FLEX-5000 control and stream protocol, for anyone writing their own software (mailbox, MIDI SysEx, DICE streams,
  audio format, opcodes, test vectors).
- [analysis/](analysis/): findings (stream layout, transmit, SWR meter, decoder comparisons with WSJT-X). [UPSTREAM.md](UPSTREAM.md): the PowerSDR source this
  learned from. [HANDOFF.md](HANDOFF.md) and [NOTES.md](NOTES.md): project state and a running development log.

The screenshots are made off-screen from real recordings with `build/gui/fireside --screenshot-readme screenshots FT8_IQ.wav CW_IQ.wav [CW_DIAL_MHZ]`.

## Licence
GNU General Public License, version 3 or later ([LICENSE](LICENSE)). Third-party code and its licences are listed in [NOTICE](NOTICE).
