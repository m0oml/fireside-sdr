// The guided calibration run behind `firesidecal` (user 2026-11-29): text questions first (what, which bands, which jack the DUMMY LOAD is on, the
// load's rating), a plan and a YES, then the receive checks on every band, then the transmit steps into the load, then old against new and a YES
// before anything is written. Pure: the radio and the terminal are interfaces, so the whole flow is tested with scripted answers and a fake radio.
#pragma once
#include <cmath>
#include <string>
#include "fireside/calibration.h"

namespace fireside::cal {

struct NoiseReading { bool ok = false; double dbm = std::nan(""), dbm_pre = std::nan(""); std::string why; };      // the jack's noise floor, preamp off / on
struct GenReading { bool ok = false; double meter_db = std::nan(""), preamp_db = std::nan(""); std::string why; };  // the S-meter generator check
struct DriveReading { bool ok = false, unkey_failed = false; double w = 0, k = 0, swr = 0; std::string why; };         // a closed-loop ramp held at the target
struct CarrierReading { bool ok = false, unkey_failed = false; double fwd_w = 0, raw_fwd_w = 0, swr = 0; std::string why; };   // a steady carrier by drive level

class Radio {
public:
    virtual ~Radio() = default;
    virtual std::string serial() = 0;
    // Receive phase (nothing transmitted): the receive antenna on the load's jack.
    virtual bool begin_receive(int ant, std::string* why) = 0;
    virtual NoiseReading noise(int band, double mhz) = 0;
    virtual GenReading smeter(int band, double mhz) = 0;
    virtual void end_receive() = 0;
    // Transmit phase, into the load on `ant`: transmit armed, the ATU straight through.
    virtual bool begin_transmit(int ant, std::string* why) = 0;
    virtual void use_band(int band, const Band& b) = 0;                         // the drive points and meter correction to use from now on (this run)
    virtual DriveReading drive(int band, double mhz, double target_w) = 0;       // ramp to target_w and hold: the drive level AT that power
    virtual CarrierReading carrier(int band, double mhz, double watts, double seconds, bool bare_meter) = 0;   // bare_meter: no meter correction
    virtual void end_transmit() = 0;
    virtual bool stop_requested() = 0;                                         // Ctrl-C
};

class Io {
public:
    virtual ~Io() = default;
    virtual void say(const std::string& line) = 0;
    virtual std::string ask(const std::string& prompt) = 0;                    // one line; "" at the end of input (treated as no / quit)
};

struct Outcome { bool write = false, aborted = false, unkey_failed = false; Calibration cal; };

double test_mhz(int band);                                                     // where each band is calibrated (60 m: 5.357, a channel the radio transmits on)
inline constexpr double kAntennaNoiseDbm = -105.0;                             // preamp-on floor above this: the jack hears an antenna, not a load
inline constexpr double kVoltmeterMaxMhz = 25.0;                               // a Marconi 2610's top frequency

Outcome run(Io& io, Radio& radio, const Calibration& current, const std::string& now_utc);

}  // namespace fireside::cal
