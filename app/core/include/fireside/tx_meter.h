// Transmit power and SWR from the PA's forward / reflected detector (READ_PA_ADC channel 7 = forward, 6 = reflected), calibrated with the radio's own
// EEPROM tables. Port of PowerSDR console.cs FWCPAPower / FWCSWR (FlexRadio's original form: the per-band "PA SWR" factor scales the REFLECTED
// reading only, as the meter code does; the KE9NS variant that scaled both cancels it out of the SWR).
//   PA bridge (EEPROM 0x2E0, 11 bands x 6): detector volts at 1, 2, 5, 10, 20 and 90 W; between points watts are interpolated in volts squared.
//   PA SWR    (EEPROM 0x630, 11 bands):     reflected-power correction factor per band (about 0.46 .. 1.74 on this radio): NOT an SWR value.
// Checked on the radio (2026-11-18): the passing 20 m ATU tune reads 11.4 W here; the tuner itself reported 10.6 W.
#pragma once
#include <array>
#include <optional>
#include <string>
#include "fireside/eeprom.h"

namespace fireside::txm {
inline constexpr int kBands = 11;                                 // 160, 80, 60, 40, 30, 20, 17, 15, 12, 10, 6 m (the EEPROM's row order)
const char* band_name(int band);                                  // "20m"; "" if out of range
// The transmit band for a frequency (amateur allocations, as PowerSDR's tx_band); -1 outside them.
int band_of(double freq_hz);
int band_from_name(const std::string& name);                      // "20m" -> 5; -1 if unknown

inline constexpr int kAdcFwd = 7, kAdcRev = 6;                    // READ_PA_ADC channels
// The PA board's other two readings (PowerSDR ZZRV / ZZTS and its FireWire test window; 12-bit ADC, 2.5 V reference): the 13.8 V supply through an
// 11:1 divider, and the PA temperature sensor (301 - mV / 2.2 degrees C). Read-only.
inline constexpr int kAdcSupply = 2, kAdcTemp = 4;                // FLEX-5000 (the FLEX-3000's temperature is channel 3)
inline double supply_volts(int adc) { return adc / 4096.0 * 2.5 * 11.0; }
inline double pa_temp_c(int adc) { return 301.0 - adc / 4096.0 * 2.5 * 1000.0 / 2.2; }

// One band's meter correction: x `scale` at an uncorrected forward reading of `at_w` watts, varying as (reading / at_w)^-slope. at_w 0: a fixed
// factor. scale 0 (or out of kScaleMin..kScaleMax): none. Kept in ~/.config/fireside/meter-scale.txt ("band=40m scale=1.5947 at=18.75 slope=0.0486").
struct ScaleFix { double scale = 0, at_w = 0, slope = 0; };
inline constexpr double kScaleMin = 0.5, kScaleMax = 2.0;         // a correction outside this is refused: something else is wrong
inline constexpr double kDefaultSlope = 0.0573;                   // mean of 160 / 80 / 40 m (2026-11-29), for bands measured at one power only
double scale_for(const ScaleFix& f, double raw_fwd_w);            // the factor at this uncorrected reading: 1 when there is no (valid) correction
using ScaleTable = std::array<ScaleFix, kBands>;
struct PaCal {
    std::array<std::array<double, 6>, kBands> bridge{};           // volts at the six reference powers
    std::array<double, kBands> rev_corr{};                        // reflected-power factor
    // A correction made in Fireside (never written to the EEPROM): forward AND reflected watts x the band's factor, so the SWR is unchanged.
    // Needed after the PA bridge was re-nulled (C45, 2026-11-29): the null moved the detector away from the factory table, by an amount that also
    // depends on the power (about 13 % more correction at 3 W than at 30 W, measured with a true-RMS voltmeter on 160, 80 and 40 m). See ScaleFix.
    ScaleTable scale{};
    bool valid = false; std::string problem;                      // invalid: no meter (never guess calibration)
    static PaCal from_eeprom(const Decoded& d);                   // needs "PA bridge" and "PA SWR" with good pointers and checksums
};

double watts(const PaCal& c, int band, int adc);                  // forward or (uncorrected) reflected watts; 0 below 2 counts
struct Reading { double fwd_w = 0, rev_w = 0; std::optional<double> swr; };   // swr nullopt: too little power to judge (both <= 1 W)
// Forward / reflected watts and SWR (capped at 25) for one pair of ADC readings.
Reading read(const PaCal& c, int band, int adc_fwd, int adc_rev);
// The PA bridge's own leak: on this radio a phase error in the HPA100 bridge (T5 / C51 suspected, 2026-12-05; left alone) reads as reflected power on
// a perfect load, rising with frequency. For DISPLAY only, the band's SWR measured on the dummy load (calibration load_swr) is taken off as a
// reflection coefficient: shown = max(0, raw - leak). The leak's phase against the antenna's reflection is unknown, so the true value lies anywhere
// in raw +- leak: the transmit gate always judges the RAW reading, never this one. load_swr <= 1 (none measured): unchanged.
double swr_less_leak(double swr, double load_swr);
Reading less_leak(const Reading& r, double load_swr);       // reflected watts and SWR with the leak taken off; forward unchanged
ScaleTable parse_scale_text(const std::string& text);   // "band=10m scale=1.32 [at=13.6] [slope=0.057]" lines; anything out of range or unknown is left as none
std::string scale_text(const ScaleTable& s);
}  // namespace fireside::txm
