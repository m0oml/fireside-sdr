// This radio's transmit and receive calibration: one text file per radio (~/.config/fireside/calibration/<serial>.txt), written ONLY by the guided
// command-line tool `firesidecal` (user 2026-11-29: calibration is a deliberate bench job into a dummy load, never something the GUI changes as a side
// effect). The GUI and firesidekey read it. Pure: no radio, no Qt, no files (the callers read and write the text).
//
// Per band: the drive level at several powers (W per drive^2: a PA has less gain at low drive than at 20 W, so one figure is wrong at 5 W or 100 W),
// the forward-meter correction (txm::ScaleFix), the SWR our meter reads on a good load, the S-meter generator check and the load's noise floor,
// each with when (and how) it was measured.
#pragma once
#include <array>
#include <cmath>
#include <string>
#include <vector>
#include "fireside/tx_meter.h"

namespace fireside::cal {

struct DrivePoint { double w = 0, k = 0; };                    // at about w watts out, k W per drive^2

struct Band {
    std::vector<DrivePoint> drive;                              // sorted by w; empty = this band is not calibrated for transmit
    txm::ScaleFix meter;                                        // scale 0 = the factory table as it is
    double load_swr = 0;                                        // our SWR on a good load (0 = not measured)
    double smeter_db = std::nan(""), preamp_db = std::nan("");  // S-meter generator check (the ReceiverPanel's checked calibration)
    double noise_dbm = std::nan(""), noise_pre_dbm = std::nan("");   // the load's noise floor, preamp off / on
    std::string drive_utc, meter_utc, swr_utc, smeter_utc;      // ISO UTC of each measurement ("" = never)
    std::string meter_how;                                      // "voltmeter", "drive-ref", "imported"...
};

struct Calibration {
    std::string serial;                                         // "1234-5678" (the EEPROM's serial)
    std::string written_utc;                                    // when firesidecal last wrote it
    std::array<Band, txm::kBands> bands{};
};

// The file. Lines: "serial=...", "written=...", then one line per band with any of
//   band=40m drive=5:15104,20:23000,50:22100 drive_utc=... scale=1.5947 at=18.75 slope=0.0486 meter_how=voltmeter meter_utc=...
//   load_swr=1.06 swr_utc=... smeter_db=2.9 preamp_db=-14.4 smeter_utc=... noise=-109.0 noise_pre=-122.5
// Unknown keys and junk are ignored; out-of-range values are dropped (never guessed).
Calibration parse(const std::string& text);
std::string to_text(const Calibration& c);

bool transmit_ready(const Band& b);                             // has at least one usable drive point
// The drive level for this many watts: interpolated in log(watts) between the measured points; outside them the nearest point's level (never
// extrapolated: past the highest point the PA compresses, so the nearest level gives a little LESS power, the safe side). 0 if not calibrated.
double k_at(const Band& b, double watts);

// The file name for a radio: "F5K_1234-5678.txt" (as the EEPROM backups).
std::string file_name(const std::string& serial);

// First run: today's separate files (tx-drive.txt, meter-scale.txt, the GUI's loadcal.conf and smeter.conf as QSettings INI text) into one calibration.
// The single drive level becomes one point at legacy_w watts (the operating power it was learned at).
Calibration import_legacy(const std::string& serial, const std::string& drive_text, const std::string& scale_text,
                          const std::string& loadcal_ini, const std::string& smeter_ini, double legacy_w = 30.0);

// A short human summary of one band ("drive 5 W 15104, 20 W 23000; meter x1.59@18.8 W (voltmeter); load SWR 1.06; S-meter +2.9 dB"), for the tool.
std::string describe(const Band& b);

}  // namespace fireside::cal
