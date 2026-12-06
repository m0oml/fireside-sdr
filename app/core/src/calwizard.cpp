#include "fireside/calwizard.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <sstream>
#include <vector>

namespace fireside::cal {
namespace {
constexpr double kMhz[txm::kBands] = {1.830, 3.530, 5.357, 7.030, 10.120, 14.050, 18.080, 21.050, 24.900, 28.050, 50.050};
constexpr double kDrivePowers[] = {5.0, 20.0, 50.0};
constexpr double kMaxCalW = 50.0;

std::string trim(std::string s) { while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
                                  size_t i = 0; while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i; return s.substr(i); }
std::string lower(std::string s) { for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
std::string f(double v, int p) { char b[48]; std::snprintf(b, sizeof b, "%.*f", p, v); return b; }
bool number(const std::string& s, double& out) { try { size_t n = 0; out = std::stod(s, &n); return n == s.size() && std::isfinite(out); } catch (...) { return false; } }

struct Quit {};                                                                // "q" or the end of input at any question

class Ask {
public:
    Ask(Io& io, std::function<bool()> stop) : io_(io), stop_(std::move(stop)) {}
    std::string line(const std::string& prompt) {
        const std::string a = trim(io_.ask(prompt)); if (stop_ && stop_()) throw Quit{};   // Ctrl-C at a question stops, as it does while transmitting
        if (a.empty() && eof_guard_++ > 20) throw Quit{};                     // a script that ran out: never loop for ever
        if (lower(a) == "q" || lower(a) == "quit") throw Quit{};
        return a;
    }
    bool yes(const std::string& prompt) {                                       // YES in capitals only: a lower-case yes asks again (deliberate, user 2026-11-29)
        for (int i = 0; i < 3; ++i) {
            const std::string a = trim(io_.ask(prompt + " Type YES to go on: ")); if ((stop_ && stop_()) || lower(a) == "q") throw Quit{};
            if (a == "YES") return true;
            if (lower(a) != "yes") return false;
            io_.say("  YES in capitals, please (or anything else for no).");
        }
        return false;
    }
    double num(const std::string& prompt, double lo, double hi, double dflt) {
        for (int i = 0; i < 5; ++i) {
            const std::string a = line(prompt);
            if (a.empty() && dflt > 0) return dflt;
            double v = 0; if (number(a, v) && v >= lo && v <= hi) return v;
            io_.say("  Please give a number from " + f(lo, lo < 1 && lo > 0 ? 3 : 0) + " to " + f(hi, 0) + ".");
        }
        throw Quit{};
    }
private:
    Io& io_; std::function<bool()> stop_; int eof_guard_ = 0;
};

enum Step { kFull = 1, kDrive, kSmeter, kMeterRef, kVoltmeter };
const char* step_name(int s) {
    switch (s) { case kFull: return "full calibration (S-meter check, drive at 5 / 20 / 50 W, load SWR)"; case kDrive: return "drive levels (5 / 20 / 50 W) and load SWR";
                 case kSmeter: return "S-meter check (receive only)"; case kMeterRef: return "meter re-reference (after a bridge adjustment)";
                 case kVoltmeter: return "meter check against an external voltmeter"; }
    return "";
}
bool transmits(int s) { return s != kSmeter; }

// Fit the power-dependent meter correction to two (uncorrected reading, real watts) points.
bool fit_meter(double raw_lo, double real_lo, double raw_hi, double real_hi, txm::ScaleFix& out) {
    if (!(raw_lo > 0 && raw_hi > raw_lo * 1.5 && real_lo > 0 && real_hi > 0)) return false;
    const double s_hi = real_hi / raw_hi, s_lo = real_lo / raw_lo;
    if (!(s_hi >= txm::kScaleMin && s_hi <= txm::kScaleMax && s_lo >= txm::kScaleMin && s_lo <= txm::kScaleMax)) return false;
    double slope = std::log(s_lo / s_hi) / std::log(raw_hi / raw_lo);
    if (!(slope >= 0 && slope < 0.5)) slope = 0;                               // a correction that grows with power: not this bridge's kind; keep it flat
    out = txm::ScaleFix{s_hi, raw_hi, slope}; return true;
}
}  // namespace

double test_mhz(int band) { return band >= 0 && band < txm::kBands ? kMhz[band] : 0.0; }

Outcome run(Io& io, Radio& radio, const Calibration& current, const std::string& now_utc) {
    Outcome out; out.cal = current; Ask ask(io, [&radio] { return radio.stop_requested(); });
    Calibration& work = out.cal;
    try {
        io.say("Fireside calibration. Everything that transmits goes into a DUMMY LOAD; nothing is written until you say so at the end. q quits at any question.");
        const std::string serial = radio.serial();
        if (!current.serial.empty() && !serial.empty() && current.serial != serial) {
            io.say("This calibration belongs to radio " + current.serial + ", but the radio connected is " + serial + ". Stopped: nothing changed.");
            out.aborted = true; return out;
        }
        work.serial = serial.empty() ? current.serial : serial;
        io.say("Radio " + work.serial + ". Calibration now:");
        for (int b = 0; b < txm::kBands; ++b) io.say("  " + std::string(txm::band_name(b)) + std::string(5 - std::string(txm::band_name(b)).size(), ' ') + describe(work.bands[size_t(b)]));

        // ---- what
        io.say("What would you like to do?");
        for (int s = kFull; s <= kVoltmeter; ++s) io.say("  " + std::to_string(s) + "  " + step_name(s) + (s == kFull ? "  (recommended)" : ""));
        int step = 0;
        for (int i = 0; i < 5 && !step; ++i) { double v = 0; if (number(ask.line("Choice [1]: "), v)) step = int(v); else step = kFull; if (step < kFull || step > kVoltmeter) { step = 0; io.say("  1 to 5, please."); } }
        if (!step) throw Quit{};

        // ---- which bands
        std::vector<int> bands;
        for (int i = 0; i < 5 && bands.empty(); ++i) {
            const std::string a = lower(ask.line("Which bands? (all, or a list such as: 40m 20m 10m) [all]: "));
            if (a.empty() || a == "all") { for (int b = 0; b < txm::kBands; ++b) bands.push_back(b); break; }
            std::istringstream ss(a); std::string t; bool bad = false;
            while (ss >> t) { if (t.back() != 'm') t += "m"; const int b = txm::band_from_name(t); if (b < 0) { io.say("  Not a band: " + t); bad = true; break; } if (std::find(bands.begin(), bands.end(), b) == bands.end()) bands.push_back(b); }
            if (bad) bands.clear();
        }
        if (bands.empty()) throw Quit{};
        std::sort(bands.begin(), bands.end());
        if (step == kVoltmeter) { std::vector<int> v; for (int b : bands) if (kMhz[b] <= kVoltmeterMaxMhz) v.push_back(b); else io.say("  " + std::string(txm::band_name(b)) + ": above the voltmeter's 25 MHz, left out.");
                                  bands = v; if (bands.empty()) throw Quit{}; }
        if (step == kMeterRef || step == kVoltmeter)
            for (int b : bands) if (!transmit_ready(work.bands[size_t(b)])) { io.say("  " + std::string(txm::band_name(b)) + " has no drive calibration yet: run the drive calibration (1 or 2) first."); throw Quit{}; }

        // ---- which jack, and is it a load
        int ant = 0;
        for (int i = 0; i < 5 && !ant; ++i) { double v = 0; if (number(ask.line("Which antenna jack is the dummy load on? (1, 2 or 3): "), v) && (v == 1 || v == 2 || v == 3)) ant = int(v); else io.say("  1, 2 or 3."); }
        if (!ant) throw Quit{};
        if (!ask.yes("Is a 50 ohm DUMMY LOAD (or a power attenuator of 20 dB or more into a load) on ANT" + std::to_string(ant) + ", and NOT an antenna?")) {
            io.say("Not confirmed: stopped. Nothing transmitted, nothing changed."); out.aborted = true; return out; }
        double max_w = 0, rating = 0, att_db = 20, term_ohm = 50;
        if (transmits(step)) {
            rating = ask.num("What power can the load (or attenuator) take continuously, in watts? ", 1, 2000, 0);
            const double dflt = std::min(kMaxCalW, rating);
            max_w = ask.num("Highest calibration power in watts [" + f(dflt, 0) + "]: ", 1, dflt, dflt);
        }
        std::vector<double> powers;
        if (step == kFull || step == kDrive) { for (double p : kDrivePowers) if (p <= max_w + 1e-9) powers.push_back(p);
                                               if (powers.empty()) { io.say("The lowest drive point is 5 W: the load must take at least 5 W."); throw Quit{}; } }
        if (step == kMeterRef && max_w < 20) { io.say("The meter re-reference uses 20 W: the load must take at least 20 W."); throw Quit{}; }
        if (step == kVoltmeter) {
            io.say("Voltmeter check: a true-RMS voltmeter across a 50 ohm termination on the attenuator's output (or across the load itself).");
            att_db = ask.num("Attenuation between the radio and the termination, in dB (0 for none) [20]: ", 0, 40, 20);
            if (att_db < 1e-9) att_db = 0;
            term_ohm = ask.num("The termination's MEASURED resistance in ohms: ", 10, 200, 0);
            for (double p : {5.0, 30.0}) if (p <= max_w + 1e-9) powers.push_back(p);
            if (powers.size() < 2) { io.say("The voltmeter check needs 5 W and 30 W: the load must take at least 30 W."); throw Quit{}; }
        }

        // ---- the plan
        io.say("Plan:");
        io.say("  " + std::string(step_name(step)) + " on ANT" + std::to_string(ant) + ".");
        std::string bl; for (int b : bands) bl += std::string(bl.empty() ? "" : " ") + txm::band_name(b); io.say("  Bands: " + bl + ".");
        io.say("  First, receive only on every band: the load's noise floor (a jack that hears an antenna is refused)" + std::string(step == kFull || step == kSmeter ? " and the S-meter check." : "."));
        if (transmits(step)) {
            std::string pl; for (double p : powers) pl += std::string(pl.empty() ? "" : ", ") + f(p, 0) + " W";
            io.say("  Then transmit into the load, ATU straight through: " + (step == kMeterRef ? std::string("one 20 W carrier per band") : step == kVoltmeter ? "15 s carriers at " + pl + "; you type the voltmeter reading after each" : "a drive ramp held at " + pl) + ".");
        }
        const double per_band = 20 + (step == kFull ? 20 : 0) + (step == kFull || step == kDrive ? 15.0 * double(powers.size()) : step == kMeterRef ? 10 : step == kVoltmeter ? 50 : 0);
        io.say("  About " + f(per_band * double(bands.size()) / 60.0 + 0.5, 0) + " min. Ctrl-C stops at once (the carrier goes off).");
        if (!ask.yes("Start?")) { io.say("Not started. Nothing transmitted, nothing changed."); out.aborted = true; return out; }

        // ---- receive phase
        std::vector<int> tx_ok; std::string why;
        if (!radio.begin_receive(ant, &why)) { io.say("Receive could not start: " + why + ". Stopped, nothing changed."); out.aborted = true; return out; }
        for (int b : bands) {
            if (radio.stop_requested()) throw Quit{};
            Band& B = work.bands[size_t(b)]; const std::string bn = txm::band_name(b);
            const auto nz = radio.noise(b, kMhz[b]);
            if (!nz.ok) { io.say(bn + ": noise floor not read (" + nz.why + "): band skipped."); continue; }
            B.noise_dbm = nz.dbm; B.noise_pre_dbm = nz.dbm_pre;
            io.say(bn + ": noise floor " + f(nz.dbm, 1) + " dBm (preamp on " + f(nz.dbm_pre, 1) + ").");
            if (std::isfinite(nz.dbm_pre) && nz.dbm_pre > kAntennaNoiseDbm) { io.say(bn + ": ANT" + std::to_string(ant) + " hears " + f(nz.dbm_pre, 1) + " dBm: that is an antenna (or a strong signal), not a load. Nothing will be sent on " + bn + "."); continue; }
            if (step == kFull || step == kSmeter) {
                const auto g = radio.smeter(b, kMhz[b]);
                if (g.ok) { B.smeter_db = g.meter_db; B.preamp_db = g.preamp_db; B.smeter_utc = now_utc; io.say(bn + ": S-meter " + (g.meter_db >= 0 ? "+" : "") + f(g.meter_db, 1) + " dB, preamp " + f(std::isfinite(g.preamp_db) ? -g.preamp_db : 0, 1) + " dB."); }
                else io.say(bn + ": S-meter check not done: " + g.why + ".");
            }
            tx_ok.push_back(b);
        }
        radio.end_receive();

        // ---- transmit phase
        if (transmits(step) && !tx_ok.empty()) {
            if (!radio.begin_transmit(ant, &why)) { io.say("Transmit could not start: " + why + ". Stopped, nothing changed."); out.aborted = true; return out; }
            for (int b : tx_ok) {
                Band& B = work.bands[size_t(b)]; const std::string bn = txm::band_name(b); const double mhz = kMhz[b];
                if (step == kFull || step == kDrive) {
                    std::vector<DrivePoint> pts; double swr = 0; bool fail = false;
                    Band run = B;                                                          // the ramps start from what is known (old points, then the new ones)
                    for (double p : powers) {
                        if (radio.stop_requested()) throw Quit{};
                        radio.use_band(b, run);
                        const auto d = radio.drive(b, mhz, p);
                        if (d.unkey_failed) { out.unkey_failed = true; io.say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); throw Quit{}; }
                        if (!d.ok) { io.say(bn + " " + f(p, 0) + " W: stopped (" + d.why + "): " + bn + "'s drive is not changed."); fail = true; break; }
                        pts.push_back({d.w > 0 ? d.w : p, d.k}); if (p <= 20.0 + 1e-9) swr = d.swr;
                        io.say(bn + " " + f(p, 0) + " W: held at " + f(d.w, 1) + " W, drive level " + f(d.k, 0) + ", SWR " + f(d.swr, 2) + ".");
                        run.drive = pts; std::sort(run.drive.begin(), run.drive.end(), [](const DrivePoint& a, const DrivePoint& c) { return a.w < c.w; });
                    }
                    if (!fail && !pts.empty()) { B.drive = run.drive; B.drive_utc = now_utc; if (swr >= 1.0) { B.load_swr = swr; B.swr_utc = now_utc; } }
                } else if (step == kMeterRef) {
                    if (radio.stop_requested()) throw Quit{};
                    radio.use_band(b, B);
                    const auto c = radio.carrier(b, mhz, 20.0, 3.0, true);
                    if (c.unkey_failed) { out.unkey_failed = true; io.say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); throw Quit{}; }
                    if (!c.ok || !(c.raw_fwd_w > 1)) { io.say(bn + ": carrier stopped (" + c.why + "): meter not changed."); continue; }
                    const double sc = 20.0 / c.raw_fwd_w;
                    if (!(sc >= txm::kScaleMin && sc <= txm::kScaleMax)) { io.say(bn + ": the meter reads " + f(c.raw_fwd_w, 1) + " W for 20 W: x" + f(sc, 2) + " is out of range, not saved."); continue; }
                    B.meter = txm::ScaleFix{sc, c.raw_fwd_w, B.meter.slope > 0 ? B.meter.slope : txm::kDefaultSlope}; B.meter_how = "drive-ref"; B.meter_utc = now_utc;
                    io.say(bn + ": meter reads " + f(c.raw_fwd_w, 1) + " W for 20 W by drive level: x" + f(sc, 3) + ".");
                } else if (step == kVoltmeter) {
                    double raw[2] = {0, 0}, real[2] = {0, 0}; bool fail = false;
                    for (size_t i = 0; i < 2 && !fail; ++i) {
                        // One reading per carrier. r runs the carrier again (the meter missed it), s leaves this band out (2026-12-04: a 0 V
                        // reading on 80 m had no way out but Ctrl-C, which the question ignored).
                        double v = 0;
                        for (int run = 0; v <= 0 && !fail; ++run) {
                            if (run >= 4) { io.say(bn + ": no reading after 4 carriers: meter not changed."); fail = true; break; }
                            if (radio.stop_requested()) throw Quit{};
                            radio.use_band(b, B);
                            io.say(bn + ": " + f(powers[i], 0) + " W carrier for 15 s. Read the voltmeter near the end.");
                            const auto c = radio.carrier(b, mhz, powers[i], 15.0, true);
                            if (c.unkey_failed) { out.unkey_failed = true; io.say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); throw Quit{}; }
                            if (!c.ok) { io.say(bn + ": carrier stopped (" + c.why + "): meter not changed."); fail = true; break; }
                            raw[i] = c.raw_fwd_w;
                            for (int tries = 0; ; ++tries) {
                                if (tries >= 6) throw Quit{};
                                const std::string a = lower(ask.line("Voltmeter reading in volts (r = run this carrier again, s = skip this band): "));
                                if (a == "r") break;
                                if (a == "s") { io.say(bn + ": left out: meter not changed."); fail = true; break; }
                                double x = 0;
                                if (number(a, x) && x > 0 && x <= 1000) { v = x; break; }
                                if (number(a, x) && x == 0) io.say("  0 V: the voltmeter saw nothing. Check its range and leads, then r to run the carrier again, or s to skip this band.");
                                else io.say("  A reading in volts above 0 (up to 1000), r or s, please.");
                            }
                        }
                        if (fail) break;
                        real[i] = v * v / term_ohm * std::pow(10.0, att_db / 10.0);
                        io.say(bn + ": real " + f(real[i], 2) + " W, our meter (uncorrected) " + f(raw[i], 2) + " W.");
                    }
                    if (fail) continue;
                    txm::ScaleFix fx;
                    if (!fit_meter(raw[0], real[0], raw[1], real[1], fx)) { io.say(bn + ": those readings do not give a sensible correction: meter not changed."); continue; }
                    B.meter = fx; B.meter_how = "voltmeter"; B.meter_utc = now_utc;
                    io.say(bn + ": meter correction x" + f(fx.scale, 3) + " at " + f(fx.at_w, 1) + " W, slope " + f(fx.slope, 4) + ".");
                }
            }
            radio.end_transmit();
        }

        // ---- old against new, then YES
        io.say("Results (old -> new):"); bool changed = false;
        for (int b : bands) {
            const Band& o = current.bands[size_t(b)]; const Band& n = work.bands[size_t(b)];
            if (to_text(Calibration{"", "", [&] { std::array<Band, txm::kBands> a{}; a[size_t(b)] = o; return a; }()}) ==
                to_text(Calibration{"", "", [&] { std::array<Band, txm::kBands> a{}; a[size_t(b)] = n; return a; }()})) { io.say("  " + std::string(txm::band_name(b)) + ": unchanged"); continue; }
            changed = true;
            std::string flag;
            for (const auto& p : n.drive) { const double ko = k_at(o, p.w); if (ko > 1000 && std::fabs(p.k / ko - 1) > 0.10) flag = "  <- drive changed more than 10 %"; }
            io.say("  " + std::string(txm::band_name(b)) + ": " + describe(o) + "\n      -> " + describe(n) + flag);
        }
        if (!changed) { io.say("Nothing changed: nothing to write."); return out; }
        work.written_utc = now_utc;
        out.write = ask.yes("Write this calibration?");
        if (!out.write) io.say("Not written: the calibration is as it was.");
        return out;
    } catch (const Quit&) {
        try { radio.end_transmit(); } catch (...) {}
        try { radio.end_receive(); } catch (...) {}
        io.say("Stopped: nothing written."); out.aborted = true; out.write = false; out.cal = current; return out;
    }
}

}  // namespace fireside::cal
