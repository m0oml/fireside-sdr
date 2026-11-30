# PA SWR reading vs the ATU's own meter (2026-11-19)

Question: our PA meter showed SWR ~2-3 on every over (15 W FT8 overs on 40 m tripped the gate's SWR 3.0 straight after a passing tune) while the
ATU reported 1.0-1.3 after its tunes.

## Code check
- `core/src/tx_meter.cpp` matches FlexRadio's original PowerSDR FWCSWR: forward and reflected from READ_PA_ADC 7 / 6 through the PA bridge
  table (EEPROM 0x2E0), the per-band "PA SWR" factor (EEPROM 0x630) on the reflected reading only. This radio: 40 m 1.3549, 20 m 0.9834.
  (The KE9NS variant scales both readings, which cancels the factor out of the SWR.) PowerSDR would show the same SWR on this radio.

## Measurement (user, 40 m, 7.075 MHz, after a passing tune: ind 84 cap 0 Hi-Z)
The Test tone logs our raw ADC / watts / SWR beside the tuner's own FWD / REV / SWR reports every 0.5 s while holding (transmit.log 22:47):

| set  | our ADC fwd / rev | ours fwd / ref, SWR       | tuner fwd / ref, SWR   |
|------|-------------------|---------------------------|------------------------|
| 3 W  | 447 / 70          | 3.05 W / 0.14 W, 1.55     | 3.45 W / 0.00 W, 1.00  |
| 8 W  | 770 / 152         | 7.72 W / 0.67 W, 1.83     | 7.04 W / 0.00 W, 1.00  |
| 15 W | 1118 / 251        | 14.73 W / 1.67 W, 2.01    | 12.96 W / 0.00 W, 1.00 |

- Forward agrees within ~15 % (ours reads higher as power rises).
- The tuner reads 0.00 W reflected in every sample: the transmitter sees a match.
- Our reflected detector voltage is 0.155 / 0.196 / 0.224 of the forward voltage: a leakage (poor bridge directivity, ~ -13 dB) that the diode
  compresses at low level, not a real mismatch (which would be a constant ratio and would show on the tuner).
- Caveat: the tuner only measures at its own input; a fault between the PA bridge and the tuner (relay, internal cable) would not show there.

## Status: left as is (user, 2026-11-19)
The gate still trips on OUR SWR at 3.0, so higher power through this antenna can trip on the leakage alone. The user will put up a better
antenna first. Option discussed, NOT done (it relaxes a safety limit; needs the user's OK): on ANT1 through the ATU, trip on the tuner's
own SWR (polled every 0.5 s during overs) at 3.0, keep our meter as a backstop on reflected watts (e.g. > 25 % of the set power), show both
SWRs (ours labelled "PA bridge"); ANT2 / ANT3 unchanged. Re-measure with the new antenna first (Tune, then Test tone 3 / 8 / 15 W).

## Into a load (2026-11-28)
**Calibrate with a load**, ANT3, into a Bird Tenuline 8343-200 (20 dB, 150 W, output open), at about 15 W after a tune. The tuner sees a match on
every band, and our PA bridge still reads high, by a different amount on each band:

| Band  | Our SWR | Tuner SWR |
|-------|---------|-----------|
| 160 m | 1.42    | 1.19      |
| 80 m  | 1.42    | 1.29      |
| 60 m  | 1.44    | 1.28      |
| 40 m  | 1.93    | 1.16      |
| 30 m  | 1.71    | 1.26      |
| 20 m  | 1.54    | 1.00      |
| 17 m  | 2.12    | 1.20      |
| 15 m  | 2.39    | 1.22      |
| 12 m  | 1.58    | 1.20      |
| 10 m  | 2.95    | 1.00      |
| 6 m   | 1.38    | 1.32      |

So the high reading is the bridge, not the antenna. The results are stored (`~/.config/fireside/load-calibration.txt`). One use so far: the Tune check
that accepts the saved ATU setting compares our SWR with that band's on-load reading + 0.4. They do not change the displayed SWR or the trip.
The factory fix is the **Null Bridge** adjustment (trimmer C45 on the PA board, 28.1 MHz at about 50 W into a load, reflected detector under 10 mV);
`firesidekey bridge-null` runs it as 3 s bursts and prints the millivolts, so it can be done without watching the screen. Not done yet.

## Bridge null and meter correction (2026-11-29)
**Null.** Load (Bird 8343-200 + 50 ohm lead) straight on the PA board's output BNC, `firesidekey bridge-null`, 28.1 MHz, 50 W, 3 s bursts:
reflected detector 168.8 mV at the factory setting; C45 turned anticlockwise to a clear minimum of about 90 mV (forward then reads ~35 W).
It does not go below ~90 mV: at 12.5 W it read 22.8 mV (scales with power: a real reflected signal, not an ADC offset), and at 7.1 MHz only
18 mV (SWR 1.06), so the remaining error rises steeply with frequency (bridge balance or harmonics; not the load). C45 left at the minimum.

**Result through the whole radio (ANT3 into the Bird, 20 W):** our SWR 160 m 1.11, 80 1.07, 60 1.05, 40 1.06, 30 1.09, 20 1.12, 17 1.18,
15 1.26, 12 1.40, 10 1.55, 6 1.41 (before the null: 1.42 ... 2.95, table above). These are now the on-load baselines (loadcal.conf).

**The forward meter moved with the null.** The factory forward table (EEPROM) was made at the old C45 setting; after the null the same real
power read 25-45 % low. Fixed in Fireside only (`~/.config/fireside/meter-scale.txt`, `txm::PaCal::scale`, never the EEPROM): forward and
reflected watts x one factor per band (SWR unchanged), and the factor depends on the reading: `scale x (reading / at)^-slope`.
- Reference: a true-RMS voltmeter (Marconi 2610, 5 Hz - 25 MHz, thermal) across a 51.9 ohm termination (ten 510 ohm in parallel) on the Bird's
  output; P = 100 x V^2 / 51.9. Steady 15 s carriers by the PRE-change drive levels (`firesidekey meter-hold`):

  | band | setting | real (voltmeter) | uncorrected | factor | tuner |
  |------|---------|------------------|-------------|--------|-------|
  | 160 m | 5 W | 3.97 W | 2.77 W | 1.43 | 3.32 W |
  | 160 m | 30 W | 29.9 W | 23.58 W | 1.27 | 21.6 W |
  | 80 m | 5 W | >= 3.35 W | 2.13 W | 1.57 | 3.48 W |
  | 80 m | 30 W | 29.8 W | 22.11 W | 1.35 | 24.8 W |
  | 40 m | 5 W | 3.20 W | 1.79 W | 1.79 | 3.01 W |
  | 40 m | 30 W | 29.9 W | 18.75 W | 1.59 | 22.5 W |

  20 m read ~24 % high on the voltmeter at both powers (the lead to the resistor bundle is no longer a clean 50 ohm at 14 MHz): not used.
- The pre-change drive levels gave exactly the power they claimed at 30 W (29.8-29.9 W): they were restored, and they anchored the other
  bands: `firesidekey meter-ref` (20 W by drive level, one factor per band) with the mean slope of 160/80/40 m (0.0573). Checked on the three
  voltmeter bands that method reads 2-7 % high, so real power there is slightly under the setting (the safe side).
- The tuner (LDG AT-200PC) is not a power reference: close at 3 W, 17-28 % low at 30 W. Its SWR agrees with ours on 160 m; on 80 m it reads
  1.30 where ours reads 1.05-1.09 (it read 1.29 there before the null too).
