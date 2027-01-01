# Controlling Fireside SDR over CAT

Fireside SDR acts like a Hamlib `rigctld` server. Any program or script that speaks Hamlib NET rigctl can control it.

## Connecting
- **In Fireside:** CAT for other programs is on by default (Device tab). The radio must be running.
- **Address:** `127.0.0.1:4532`. Only this computer can connect.
- **In another program:** choose the rig **Hamlib NET rigctl** (Hamlib model 2), address `127.0.0.1:4532`, PTT **CAT**, Split **None**.
- **From a terminal:** `rigctl -m 2 -r 127.0.0.1:4532` gives an interactive prompt. `rigctl -m 2 -r 127.0.0.1:4532 f` runs a single command. `nc 127.0.0.1 4532` also works: type one command per line, and `q` to quit.

## Commands

| Command | What it does | Example |
|---|---|---|
| `f` | Read the frequency (Hz) | `f` → `14074000` |
| `F <Hz>` | Set the frequency | `F 7074000` |
| `m` | Read the mode and filter width | `m` → `PKTUSB` / `3000` |
| `M <mode> <width>` | Set the mode (width in Hz; 0 keeps the current width) | `M USB 2700` |
| `t` | Read PTT (0 or 1) | `t` |
| `T 1` / `T 0` | Key / unkey (see "Transmit" below) | `T 0` |
| `l STRENGTH` | Read the S-meter (dB relative to S9) | `l STRENGTH` → `-12` |
| `_` | Radio name | `FLEX-5000A (fireside)` |

- **Modes:** `USB`, `LSB`, `CW`, `AM`, `FM`, plus `PKTUSB`, `PKTLSB` and `PKTFM` for data.
- **Range:** 100 kHz to 65 MHz.
- **Not supported:** split, RIT/XIT, levels other than the S-meter, and antenna selection. These answer `RPRT -11`.
- **Always refused:** `send_morse`, and powering the radio off.

## Changing band
CAT has no band command: set a frequency in the band you want, and Fireside follows it. For example:

```
F 3573000      # 80 m FT8
M PKTUSB 0
F 14074000     # 20 m FT8
F 7130000      # 40 m phone
M LSB 2700
```

- **Saved per band:** the band's antenna and ATU setting are restored before the next over on the new band.
- **While transmitting:** frequency and mode changes are refused (`RPRT -9`). Change band between overs.

## Transmit (PTT over CAT)
CAT keying is refused unless you allow it:
1. On the **Audio** tab (Other programs card), tick **Let other programs key** and set the power. This box is off in every new window.
2. The band must be calibrated (firesidecal).

**Limits:**
- 5 minutes per over.
- Fireside unkeys if the program goes quiet for 15 s.
- The usual forward power and SWR limits apply.
- **Stop** in Fireside always unkeys.

## Auto options (Fireside's own commands)
These are Fireside's own commands, not Hamlib ones, so the `rigctl` program won't pass them on. Send them over a plain connection instead, ending with `q` so the replies come back before it closes: `printf '\\set_auto needed 1\nq\n' | nc 127.0.0.1 4532`. Don't use `nc -N`: it closes before the reply arrives.

| Command | What it does |
|---|---|
| `\set_auto <name> 1` / `\set_auto <name> 0` | Turn an option on or off |
| `\get_auto <name>` | Read an option: `1` on, `0` off |
| `\set_auto stop 1` | Press **Stop**: unkeys and cancels anything queued |

| Name | The option on the transmit card |
|---|---|
| `seq` | **Auto sequence + log** (auto reply) |
| `needed` | **Call needed when idle** |
| `cq` | **Auto CQ**: starts calling CQ now |
| `attended` | **Attended CQ** |
| `clear` | **Clear freq** |
| `atu` | Restore the ATU **on band change** |
| `wspr` | **WSPR beacon** |
| `wspr_upload` | **Upload spots to wsprnet.org** |
| `hunt` | **Hunt needed DXCC** (Log tab) |
| `hunt_band` | **Hunt DXCC new band** (Log tab) |
| `schedule` | **Run the schedule** (Schedule tab) |

- **Same as clicking:** each command does exactly what the click on the card does, with the same checks and the same messages.
- **Refused:** `RPRT -9` when the card wouldn't allow the click right now, for example transmit not ready, Auto sequence off for `needed`, or the WSPR decoder not on for `wspr`. The reason is on the status line and in the log.
- **Unknown:** an unknown name or a value other than 0/1 answers `RPRT -1`.
- **Off and Stop are never refused.**
- **Not on the list, on purpose:** **Let other programs key**, so a CAT program can never give itself permission to key. Also the PTT sources and VOX.
- **Logged:** every change is written to the log ("CAT: auto option …").

Example: move to 20 m and hunt needed stations:
```
printf 'F 14074000\n\\set_auto seq 1\n\\set_auto needed 1\nq\n' | nc 127.0.0.1 4532
```

## Transmit power

Two more of Fireside's own commands, sent the same way as the auto options. They set the power boxes on the transmit card.

| Command | What it does |
|---|---|
| `\set_power <name> <watts>` | Set the power, for example `\set_power ft 60` |
| `\get_power <name>` | Read the power in watts |

| Name | The power box on the transmit card |
|---|---|
| `ft` | FT8 / FT4 |
| `voice` | Voice (SSB, AM, FM) |
| `cw` | CW |
| `wspr` | WSPR beacon |
| `cat` | Other programs' keying (**Let other programs key**) |

- **Same as typing it in the box:** the box's own range applies, and the value is remembered like any other.
- **The limits don't change:** the forward-power, reflected-power and SWR limits of each over still apply.
- **Refused:** `RPRT -9` while transmitting; change the power between overs. The new power is used from the next over.
- **Unknown:** an unknown name, a power outside the box's range or a value that isn't a number answers `RPRT -1`.
- **Logged:** every change is written to the log ("CAT: ft power 60 W").

Example: 60 W for FT8, then Auto CQ off:
```
printf '\\set_power ft 60\n\\set_auto cq 0\nq\n' | nc 127.0.0.1 4532
```

## Band schedule

| Command | What it does |
|---|---|
| `\get_schedule` | The Schedule tab's status in one line, for example `Rule from line 2 · 15m FT8 · 9 stations / 4 min · judged in 3 min` |
| `\set_auto schedule 1` / `0` | Switch **Run the schedule** on or off |

The rules themselves are in `~/.config/fireside/schedule.txt` (see the user guide, Band schedule). A program changes the schedule by writing that file; it is read again within a few seconds.
