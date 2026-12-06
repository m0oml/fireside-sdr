#include "fireside/tx_control.h"
#include "fireside/siggen.h"
#include "fireside/dsp.h"
#include <atomic>
#include <thread>
#include "fireside/decode.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cctype>
#include <ctime>
#include <sstream>
#include <stdexcept>
#include "fireside/tuning.h"
#include "fireside/tx_out.h"
#include "fireside/tx_render.h"
#include "fireside/wspr.h"
#include "fireside/bandplan.h"

namespace fireside::txc {
constexpr double kOverGraceS = 0.15;           // FT8/FT4, voice and other programs: how long a reading may sit above a limit (two or three readings) before unkeying
// The forward-power limits of an over scale with the set power, but never above fixed ceilings tied to the PA's rating (kMaxWatts): at 100 W the
// sustained limit is 110 W (not 150 W) and the instant one 130 W (not 300 W).
double fwd_limit_w(double power_w) { return std::min(std::max(2.0, 1.5 * power_w), kFwdCeilingW); }
double hard_fwd_limit_w(double power_w) { return std::min(std::max(6.0, 3.0 * power_w), kHardFwdCeilingW); }
bool TxControl::is_safety_stop(const std::string& r) {
    for (const char* k : {" above ", "time limit", "FAILED", " failed", "under 5 mW", "refused the key"}) if (r.find(k) != std::string::npos) return true;
    return false;                                     // "ramp finished", "over finished", "tune finished", "PTT released", "aborted", ...: normal ends
}
namespace { void say(const LogFn& l, const std::string& s) { if (l) l(s); } }

TxControl::TxControl(Flex& fx, PcmFactory pcm, atu::Clock clock) : fx_(fx), pcm_(std::move(pcm)), clk_(clock), atu_(fx, clock) {
    utc_ = [] { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); };
}
TxControl::~TxControl() { disarm(); }

void TxControl::arm(const std::vector<uint8_t>& now, const std::vector<uint8_t>& backup, const LogFn& log) { forget_prep();
    std::lock_guard<std::mutex> l(op_);
    armed_ = false;
    if (retired_) throw std::runtime_error("the radio session has ended: start the radio again");
    if (backup.empty()) throw std::runtime_error("no EEPROM backup to compare with");
    if (now != backup) {
        size_t n = 0, first = 0; const size_t m = std::min(now.size(), backup.size()); for (size_t i = 0; i < m; ++i) if (now[i] != backup[i]) { if (!n) first = i; ++n; }
        if (now.size() != backup.size()) { if (!n) first = m; n += std::max(now.size(), backup.size()) - m; }   // the bytes one image has and the other lacks
        char b[400]; std::snprintf(b, sizeof b, "the radio's EEPROM differs from the saved backup (%zu byte%s differ%s, first at 0x%zX; sizes %zu / %zu): transmit refused, because the PA bias comes from it. "
            "Dump it (firesidectl eeprom-dump) and compare; if the change is expected, remove the old backup and the app will offer to save a new one", n, n == 1 ? "" : "s", n == 1 ? "s" : "", first, now.size(), backup.size());
        throw std::runtime_error(b);
    }
    auto c = txs::from_image(now); if (!c.valid) throw std::runtime_error("transmit calibration: " + c.problem);
    txs::write_bias(fx_, c, log);
    cal_ = std::move(c); cal_.meter.scale = scale_; armed_ = true;
    say(log, "transmit armed: EEPROM identical to the backup, PA bias set from it");
}
void TxControl::arm_from_radio(const std::vector<uint8_t>& backup, const LogFn& log) {
    if (retired_) throw std::runtime_error("the radio session has ended: start the radio again");
    say(log, "reading the EEPROM (read-only) to compare with the backup ...");
    std::vector<uint8_t> now; { std::lock_guard<std::mutex> l(op_); now = read_image(fx_, "TRX", backup.empty() ? kTrxLen : backup.size()); }
    arm(now, backup, log);
}
TxControl::BackupSaved TxControl::backup_eeprom(const std::string& dir, const LogFn& log) {
    if (retired_) throw std::runtime_error("the radio session has ended: start the radio again");
    say(log, "reading the EEPROM twice (read-only) to save a reference backup ...");
    BackupSaved r;
    { std::lock_guard<std::mutex> l(op_); r.image = read_verified(fx_, "TRX", kTrxLen, 2); }                 // throws unless both reads are identical
    const auto c = txs::from_image(r.image);
    if (!c.valid) throw std::runtime_error("this EEPROM is not a usable transmit calibration (" + c.problem + "): nothing was saved");
    r.paths = save_backup(dir, {{"TRX", r.image}});
    say(log, "EEPROM backup saved: " + (r.paths.empty() ? std::string("(no file)") : r.paths.front()));
    return r;
}
// armed_ goes false BEFORE waiting: an operation queued behind the running one clears abort_ when it starts (Busy), but then finds itself disarmed and refuses.
void TxControl::disarm() { armed_ = false; abort_ = true; std::lock_guard<std::mutex> l(op_); armed_ = false; forget_prep(); }   // waits for a running operation (it sees abort_ and unkeys)
void TxControl::retire() { retired_ = true; disarm(); }

double TxControl::k_at(int band, double watts) const {
    if (band < 0 || band >= txm::kBands) return 0; cal::Band b; b.drive = drive_[size_t(band)]; return cal::k_at(b, watts);
}
double TxControl::k_for(int band) const { return k_at(band, kRefW); }
std::map<int, double> TxControl::all_k() const { std::map<int, double> m; for (int b = 0; b < txm::kBands; ++b) if (k_for(b) > 1000) m[b] = k_for(b); return m; }
void TxControl::set_drive(int band, const std::vector<cal::DrivePoint>& points) {
    if (band < 0 || band >= txm::kBands) return; cal::Band b; b.drive = points; if (cal::transmit_ready(b)) drive_[size_t(band)] = points; else drive_[size_t(band)].clear();
}
void TxControl::set_calibration(const cal::Calibration& c) {
    txm::ScaleTable sc{};
    for (int b = 0; b < txm::kBands; ++b) { set_drive(b, c.bands[size_t(b)].drive); sc[size_t(b)] = c.bands[size_t(b)].meter; }
    set_meter_scale(sc);
}
double TxControl::k_estimate(int band, int* from) const {
    if (from) *from = -1;
    if (k_for(band) > 1000) { if (from) *from = band; return k_for(band); }
    double best = 0; int b = -1;
    for (int n : {band - 1, band + 1}) if (n >= 0 && n < txm::kBands && k_for(n) > 1000 && k_for(n) > best) { best = k_for(n); b = n; }
    if (from) *from = b; return best;
}
std::map<int, double> parse_drive_text(const std::string& text) {
    std::map<int, double> m; std::istringstream in(text); std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line); std::string kv; int band = -1; double k = 0;
        while (ls >> kv) { const auto eq = kv.find('='); if (eq == std::string::npos) continue;
            const std::string key = kv.substr(0, eq), v = kv.substr(eq + 1);
            try { if (key == "band") band = txm::band_from_name(v); else if (key == "k") k = std::stod(v); } catch (...) {} }
        if (band >= 0 && k > 1000 && k < 1e7) m[band] = k;
    }
    return m;
}
std::string drive_text(const std::map<int, double>& k) {
    std::ostringstream o; for (auto& [b, v] : k) o << "band=" << txm::band_name(b) << " k=" << long(std::lround(v)) << "\n"; return o.str();
}
void TxControl::set_k(int band, double k) { if (band >= 0 && band < txm::kBands && k > 1000) drive_[size_t(band)] = {{kRefW, k}}; }

std::string TxControl::lines_ready(double mhz) {
    std::shared_ptr<TxLines> l; { std::lock_guard<std::mutex> g(lines_m_); l = lines_; }
    return l ? l->for_over(mhz * 1e6) : std::string();
}
void TxControl::prepare(double mhz, uint32_t mode, int ant, int filter_lo, int filter_hi, int tx_offset) {
    if (ant < 1 || ant > 3) throw std::invalid_argument("transmit antenna must be ANT1..ANT3");
    fx_.set("RDAL_OP_SET_TX_ANT", uint32_t(ant), 0);
    fx_.set("RDAL_OP_SET_TX_DSP_MODE", mode, 0);
    fx_.set("RDAL_OP_SET_TX_FREQ_TW", double(freq_to_tw(mhz)), mhz);
    fx_.set("RDAL_OP_SET_TX_DSP_FILTER", filter_lo, filter_hi);   // as PowerSDR does: 200..3100 (SSB, CW, data); FM +-4 / +-8 kHz
    fx_.set("RDAL_OP_SET_TX_OFFSET", tx_offset, 0);                // 0; FM 11025 (PowerSDR's TXOsc)
    txs::write_carrier_null(fx_, cal_, mhz); fx_.sync();
    prep_ = {false, mhz, mode, ant, 0};                                        // only prepare_cw marks it reusable
}
bool TxControl::prepare_cw(double mhz, int ant) {
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (prep_.valid && prep_.mhz == mhz && prep_.mode == 4 && prep_.ant == ant && now - prep_.t < kPrepReuseS) { prep_.t = now; return false; }
    prepare(mhz, 4, ant); prep_.valid = true; prep_.t = now; return true;
}

double TxControl::test_cap(int band) const {     // tunes, drive ramps and test tones (15 W at most): the hard clamp stays at 30 W, as during bring-up
    const double k = k_for(band) > 1000 ? k_at(band, 30.0) : k_estimate(band);
    return std::min(drive_cap(band), k > 1000 ? std::sqrt(30.0 / k) : txs::drive_for_watts(cal_, band, 30.0));
}
double TxControl::drive_cap(int band) const {
    // The drive ceiling for any over on this band: kMaxWatts + 10 % (room for the closed loop) by the band's MEASURED drive level when there is one,
    // else the EEPROM table's 100 W drive (it reads ~5-10 dB low on this radio: that gives far less than 100 W). Never above kAbsoluteMaxDrive,
    // which ToneSource enforces again whatever is asked.
    const double k = k_at(band, txs::kMaxWatts);                                       // the level nearest 100 W (never extrapolated: a compressing PA then gives less)
    const double d = k > 1000 ? std::sqrt(1.1 * txs::kMaxWatts / k) : txs::drive_for_watts(cal_, band, 100.0);
    return std::min(d, txs::kAbsoluteMaxDrive);
}
RampResult TxControl::ramp(double mhz, double target_w, const Options& o, const ProgressFn& p, const LogFn& log, double hold_s) { forget_prep();
    std::lock_guard<std::mutex> l(op_); RampResult r; Busy b(*this);
    if (!armed_) { r.stop = "transmit is not armed"; return r; }
    const int band = txm::band_of(mhz * 1e6);
    if (band < 0) { r.stop = "outside the amateur bands"; return r; }
    const double max_w = o.calibration ? kBridgeMaxW : 15.0;                     // 15 W (user 2026-11-19: test tones); 50 W only for firesidecal into a dummy load
    if (!(target_w > 0) || target_w > max_w) { r.stop = o.calibration ? "ramp target must be 0..50 W" : "ramp target must be 0..15 W"; return r; }
    if (!(hold_s > 0) || hold_s > 10) { r.stop = "hold must be 0..10 s"; return r; }
    // the drive ceiling: 30 W for test tones; for calibration the band's over ceiling (the gate still unkeys above 1.3 x the target, the loop above 1.5 x)
    const double d1w = txs::drive_for_watts(cal_, band, 1.0), dcap = o.calibration && target_w > 15 ? drive_cap(band) : test_cap(band);
    if (o.tx_ant < 1 || o.tx_ant > 3) { r.stop = "transmit antenna must be ANT1..ANT3"; return r; }
    if (auto why = lines_ready(mhz); !why.empty()) { r.stop = why; return r; }
    prepare(mhz, 1, o.tx_ant);
    txo::ToneSource src(o.rate, 8); src.set_tap(iq_tap()); src.set_cap(dcap); src.set_target(0); src.set_tone_hz(o.tone_hz); src.set_mirror(o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]);
    txo::Stream st(pcm_(o.rate), src); clk_.sleep(0.3);
    if (st.failed()) { r.stop = "the I/Q stream failed to start"; return r; }
    GateConfig gc; gc.max_key_s = (target_w > 5 ? 10.0 : 8.0) + hold_s; gc.max_fwd_w = target_w > 15 ? 1.3 * target_w : std::min(22.5, std::max(1.0, 2 * target_w)); gc.max_swr = 3.0; gc.swr_min_fwd_w = 0.5;   // 8 s at 5 W or less: after the bridge re-null (2026-11-29) the 2 W ramps ran out of time just short
    KeyHook kh(key_hook_);
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (!gate.key("drive ramp", gc.max_key_s, &why)) { r.stop = why; r.unkey_failed = gate.unkey_failed(); note_stop(why); return r; }
    keyed_ = true; src.set_keyed(true);
    const double kq = k_for(band) > 1000 ? k_at(band, target_w) : k_estimate(band);                                                // a measured drive level: start near a quarter of the target (was ~3 s of nothing)
    const double start = kq > 1000 ? std::min(std::max(d1w / 10, std::sqrt(0.25 * target_w / kq)), dcap) : d1w / 10;
    const double step = std::pow(10.0, 0.1), t0 = clk_.now(); double d1w_since = -1, drive = start, hold = -1, next = 0.2, last_step = 0, last_trim = 0, kmax = 0, cmp_t = -1;
    MeterCompare cmp_; bool cmp_pending = false; double hk = 0, hw = 0, hs = 0; int hn = 0, hsn = 0;   // the hold's averages (firesidecal's drive points)
    struct Trace { double t, drive, fwd; }; std::vector<Trace> trace; double trace_t = -1;   // what the ramp did, logged when it does not reach the target
    auto now = [&] { return clk_.now() - t0; };
    src.set_target(drive);
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        txm::Reading rd; int af = 0, ar = 0;
        try { af = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)); ar = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev)); rd = txm::read(cal_.meter, band, af, ar); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        r.max_fwd_w = std::max(r.max_fwd_w, rd.fwd_w); if (p) p({now(), src.level(), rd});
        if (now() - trace_t >= 0.2) { trace.push_back({now(), src.level(), rd.fwd_w}); trace_t = now(); }
        if (hold >= 0) {                                                               // meter comparison (no RF of its own: report requests only)
            if (now() - cmp_t >= 0.5) {
                if (cmp_pending) { MeterCompare c = cmp_; const auto& a = atu_.status(); c.atu_fwd_w = a.fwd_w; c.atu_rev_w = a.rev_w; c.atu_swr = a.swr; r.compare.push_back(c); }
                cmp_ = MeterCompare{now(), af, ar, rd.fwd_w, rd.rev_w, rd.swr.value_or(0)}; cmp_t = now(); cmp_pending = true;
                try { atu_.drain(); atu_.clear_meter(); atu_.send(atu::FWD_PWR); atu_.send(atu::REV_PWR); atu_.send(atu::SWR); } catch (const std::exception&) { cmp_pending = false; }
            } else { try { atu_.poll(5); } catch (const std::exception&) {} }
        }
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        if (rd.fwd_w > 1.5 * target_w) { gate.unkey("forward power above 1.5 x the target"); break; }
        if (drive >= d1w * 0.999 && d1w_since < 0) d1w_since = now();                  // judged only after 0.6 s there: a ramp may now START at that drive (the meter lags)
        if (d1w_since >= 0 && now() - d1w_since >= 0.6 && r.max_fwd_w < 0.005) { gate.unkey("under 5 mW at the table's 1 W drive point: wrong channel, sign or path"); break; }
        if (rd.fwd_w >= 0.05 && src.level() > 0 && now() - last_step >= 0.15) kmax = std::max(kmax, rd.fwd_w / (src.level() * src.level()));
        // Near the target the meter lags (~one 0.2 s step on the radio): there wait long enough for it, then go to the target in proportion;
        // hold only within +-10 %, and trim towards the target while holding (the 15 W test tone held at 18-20 W before, 2026-11-19).
        const double settle = rd.fwd_w > 0.25 * target_w ? 0.45 : 0.2, since = now() - last_step;
        if (hold < 0 && since >= settle && rd.fwd_w >= 0.9 * target_w && rd.fwd_w <= 1.1 * target_w) { hold = now() + hold_s; last_trim = now(); }
        if (hold >= 0 && now() - last_trim >= 0.25 && src.level() > 0 && rd.fwd_w >= 0.85 * target_w && rd.fwd_w <= 1.15 * target_w) {   // settled since the last trim (the meter lags)
            hk += rd.fwd_w / (src.level() * src.level()); hw += rd.fwd_w; ++hn; if (rd.swr) { hs += *rd.swr; ++hsn; }
        }
        if (hold >= 0 && now() >= hold) { r.reached = true; gate.unkey("ramp finished at the target"); break; }
        if (hold < 0 && now() >= next && since >= settle) {
            const double ratio = rd.fwd_w > 0.3 ? target_w / rd.fwd_w : 1e9;      // power still to go (meaningless below 0.3 W)
            drive = std::min(ratio < step * step ? drive * std::sqrt(ratio) : drive * step, dcap);   // the last step lands on the target
            src.set_target(drive); last_step = now(); next = now() + settle;
        }
        if (hold >= 0 && now() - last_trim >= 0.4 && rd.fwd_w > 0.3 && std::fabs(rd.fwd_w / target_w - 1) > 0.05) {
            drive = std::min(drive * std::clamp(std::sqrt(target_w / rd.fwd_w), 0.9, 1.1), dcap); src.set_target(drive); last_trim = now();
        }
        clk_.sleep(0.05);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false;   // a failed unkey: keep trying for 2 s before reporting it
    if (hn > 0) { r.hold_k = hk / hn; r.hold_fwd_w = hw / hn; } if (hsn > 0) r.hold_swr = hs / hsn;
    r.stop = gate.last_unkey_reason(); r.seconds = now(); r.k = kmax; r.unkey_failed = gate.unkey_failed(); note_stop(r.stop);
    // r.k is reported; the caller decides whether it becomes calibration (only firesidecal writes it: user 2026-11-29)
    char m[160]; std::snprintf(m, sizeof m, "ramp: %s, max %.2f W, %.0f W per drive^2", r.stop.c_str(), r.max_fwd_w, kmax); say(log, m);
    if (!r.reached && !trace.empty()) {                                              // why it did not settle within +-10 % of the target in time
        std::string t = "ramp trace (target " + std::to_string(target_w).substr(0, 4) + " W; t s / drive / fwd W):";
        for (const auto& x : trace) { char b[48]; std::snprintf(b, sizeof b, " %.1f/%.4f/%.2f", x.t, x.drive, x.fwd); t += b; }
        say(log, t);
    }
    for (const auto& c : r.compare) {
        char x[240]; auto f = [](const std::optional<double>& v, const char* fmt) { char b[24]; if (!v) return std::string("-"); std::snprintf(b, sizeof b, fmt, *v); return std::string(b); };
        std::snprintf(x, sizeof x, "meter %.1f s: ours adc fwd %d rev %d = %.2f W / %.2f W, SWR %.2f | tuner %s W / %s W, SWR %s", c.t, c.adc_fwd, c.adc_rev, c.fwd_w, c.rev_w, c.swr,
                      f(c.atu_fwd_w, "%.2f").c_str(), f(c.atu_rev_w, "%.2f").c_str(), f(c.atu_swr, "%.2f").c_str());
        say(log, x);
    }
    return r;
}

TuneResult TxControl::tune(double mhz, double power_w, double threshold, const Options& o, const ProgressFn& p, const LogFn& log) { forget_prep();
    std::lock_guard<std::mutex> l(op_); TuneResult r; Busy b(*this);
    if (!armed_) { r.why_not = "transmit is not armed"; return r; }
    const int band = txm::band_of(mhz * 1e6);
    if (band < 0) { r.why_not = "outside the amateur bands"; return r; }
    if (!(power_w >= 1) || power_w > 15) { r.why_not = "tune power must be 1..15 W"; return r; }
    if (o.tx_ant < 1 || o.tx_ant > 3) { r.why_not = "transmit antenna must be ANT1..ANT3"; return r; }   // the ATU sits in front of the antenna relays (service manual, user 2026-11-28)
    if (!atu::threshold_request(threshold)) { r.why_not = "the tuner only knows thresholds 1.1, 1.3, 1.5, 1.7, 2.0, 2.5, 3.0"; return r; }
    // The drive: this band's measured level if there is one; otherwise the EEPROM power table, which on 20 m gave ~5 dB LESS than the power it names
    // (so a first tune on a new band errs low; the tuner says "no RF" if it is too little). A measurement needs a match, so the first tune comes first.
    int from = -1; const double k = k_for(band) > 1000 ? (from = band, k_at(band, power_w)) : k_estimate(band, &from), dcap = test_cap(band);
    const double drive = k > 1000 ? std::sqrt(power_w / k) : txs::drive_for_watts(cal_, band, power_w);
    r.estimated_drive = from != band;
    if (!(drive > 0)) { r.why_not = "no drive for this band"; return r; }
    if (r.estimated_drive && from >= 0) say(log, std::string("no drive calibration on ") + txm::band_name(band) + ": tuning with " + txm::band_name(from) + "'s level; run firesidecal for this band after a good tune");
    else if (r.estimated_drive) say(log, std::string("no measured drive on ") + txm::band_name(band) + ": tuning with the EEPROM power table (errs low); run firesidecal for this band");
    if (drive > dcap) { r.why_not = "the drive for this power is above the tune ceiling (30 W)"; return r; }
    if (auto why = lines_ready(mhz); !why.empty()) { r.why_not = why; return r; }
    prepare(mhz, 1, o.tx_ant);                                    // the band's transmit antenna: set before keying, never while keyed
    atu_.drain(); atu_.init(); clk_.sleep(1.5); atu_.drain();                  // relays settle (two runs keyed straight after a reset saw an open-like load)
    auto rep = atu_report_locked();
    if (!rep || !rep->ind || !rep->cap || !rep->hiz) { r.why_not = "the tuner did not report its relays: not keying"; return r; }
    txo::ToneSource src(o.rate, 8); src.set_tap(iq_tap()); src.set_cap(std::min(dcap, drive * 1.25)); src.set_target(drive); src.set_tone_hz(o.tone_hz); src.set_mirror(o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]);
    txo::Stream st(pcm_(o.rate), src); clk_.sleep(0.3);
    if (st.failed()) { r.why_not = "the I/Q stream failed to start"; return r; }
    GateConfig gc; gc.max_key_s = 15.0; gc.max_fwd_w = 30.0; gc.max_rev_w = 20.0; gc.max_swr = 1e9;   // fixed limits while the tuner searches (see firesidekey / analysis)
    KeyHook kh(key_hook_);
    TuneMeter meter;
    const double t0 = clk_.now();
    if (abort_) { r.why_not = "stopped before keying"; return r; }
    auto ready = [&] { return !st.failed() && !abort_; };
    const std::function<void(bool)> carrier = [&](bool on) { src.set_keyed(on); keyed_ = on; };
    // 1. The saved setting first (user 2026-11-28: on 40 m five full searches failed in a row, the sixth found ind 21 cap 64, next to the saved 21 / 66 at SWR 1.00).
    //    Relays back (no RF), the same tune carrier for ~1.6 s, our meter and the tuner's own read; good on both: that is the tune, no search.
    const auto sv = mem_.recall(band, o.tx_ant);                  // this antenna's own: the tuner's memory is per frequency, ours per antenna too
    if (sv && sv->freq_hz > 0 && std::fabs(sv->freq_hz - mhz * 1e6) <= std::max(30e3, 0.01 * mhz * 1e6)) {
        r.checked_saved = true;
        if (atu_.set_relays(sv->ind, sv->cap, sv->hiz)) {
            GateConfig cg = gc; cg.max_key_s = 4.0;
            TxGate g(fx_, cg, clk_); g.arm(); std::string why; double swr_sum = 0; int n_swr = 0;
            // The carrier in the set-up prepare() wrote (USB, as Measure drive and the test tone use): no radio writes beyond the key itself.
            struct Restore { TxGate& g; const std::function<void(bool)>& c; ~Restore() { try { c(false); } catch (...) {} try { g.unkey("check finished"); } catch (...) {} } };
            {   Restore rs{g, carrier};
                if (g.key("ATU check", cg.max_key_s, &why)) {
                    carrier(true); const double c0 = clk_.now(); bool asked = false;
                    while (g.keyed()) {
                        if (abort_) { g.unkey("aborted"); break; }
                        if (st.failed()) { g.unkey("the I/Q stream failed"); break; }
                        txm::Reading rd;
                        try { const int af = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), ar = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev)); rd = txm::read(cal_.meter, band, af, ar); }
                        catch (const std::exception& e) { g.unkey(std::string("PA meter read failed: ") + e.what()); break; }
                        meter.max_fwd_w = std::max(meter.max_fwd_w, rd.fwd_w); g.report(rd); g.tick(); if (!g.keyed()) break;
                        if (p) p({clk_.now() - t0, src.level(), rd});
                        const double e = clk_.now() - c0;
                        if (e >= 0.8 && rd.fwd_w > 0.5 && rd.swr) { swr_sum += *rd.swr; ++n_swr; r.last_fwd_w = rd.fwd_w; }
                        if (e >= 0.8 && !asked) { try { atu_.drain(); atu_.clear_meter(); atu_.send(atu::FWD_PWR); atu_.send(atu::REV_PWR); atu_.send(atu::SWR); } catch (const std::exception&) {} asked = true; }
                        else if (asked) { try { atu_.poll(5); } catch (const std::exception&) {} }
                        if (e >= 1.6) { g.unkey("check finished"); break; }
                        clk_.sleep(0.05);
                    }
                }
            }
            g.ensure_unkeyed(2.0); keyed_ = false;
            const std::string cstop = g.last_unkey_reason();
            if (g.unkey_failed()) { r.unkey_failed = true; r.stop = cstop; note_stop(cstop); return r; }
            if (cstop != "check finished") {                                                      // a safety stop, Stop, or a failed key: no search after it
                r.stop = why.empty() ? cstop : why; r.max_fwd_w = meter.max_fwd_w; note_stop(r.stop);
                atu::Atu::TuneOutcome oc; oc.result = atu::Atu::TuneResult::Timeout; oc.seconds = clk_.now() - t0; r.outcome = oc; return r;
            }
            for (int i = 0; i < 8; ++i) { try { if (!atu_.poll(20)) break; } catch (const std::exception&) { break; } }   // reports that came in late
            const auto& a = atu_.status();
            if (n_swr > 0) r.last_swr = swr_sum / n_swr;
            // The tuner's meter decides when it read power; ours (which reads high at a few watts: 1.3..2.7 where the tuner read 1.0..1.5) must still be under
            // the transmit limit. Without a usable tuner reading (none, or 0 W as seen on 60 m), our own meter must be under the threshold.
            const bool tuner_read = a.fwd_w && *a.fwd_w >= 0.5 && a.swr;
            const double base = load_swr_[size_t(band)], ours_max = base > 0 ? base + kLoadSwrMargin : (tuner_read ? 3.0 : threshold);   // with a load reading: our meter judges too
            const bool good = r.last_swr && (tuner_read ? *a.swr <= threshold && *r.last_swr <= ours_max : *r.last_swr <= ours_max);
            if (!good) { char w[200];
                if (!r.last_swr) std::snprintf(w, sizeof w, "our meter read no power");
                else if (tuner_read && *a.swr > threshold) std::snprintf(w, sizeof w, "the tuner read SWR %.2f, above the threshold %.1f", *a.swr, threshold);
                else std::snprintf(w, sizeof w, "our meter read SWR %.2f, above %.2f%s", *r.last_swr, ours_max, base > 0 ? " (this band's reading on a good load + 0.4)" : "");
                r.check_why = w; }
            r.check_tuner_swr = tuner_read ? a.swr : std::nullopt;
            {
                if (good) {
                    atu::Atu::TuneOutcome oc; oc.result = atu::Atu::TuneResult::Pass; oc.seconds = clk_.now() - t0; oc.status = a;
                    oc.status.ind = sv->ind; oc.status.cap = sv->cap; oc.status.hiz = sv->hiz ? 1 : 0;
                    r.outcome = oc; r.stop = "the saved setting is good"; r.from_saved = true; r.max_fwd_w = meter.max_fwd_w;
                    char m[200]; std::snprintf(m, sizeof m, "tune: saved setting ind %d cap %d %s is good: tuner SWR %s, ours %.2f: no search", sv->ind, sv->cap, sv->hiz ? "Hi-Z" : "Lo-Z",
                                               a.swr ? std::to_string(*a.swr).substr(0, 4).c_str() : "-", r.last_swr.value_or(0)); say(log, m);
                    return r;
                }
            }
            char m[200]; std::snprintf(m, sizeof m, "tune: saved setting not good enough here (tuner SWR %s, ours %s): searching", a.swr ? std::to_string(*a.swr).substr(0, 4).c_str() : "-",
                                       r.last_swr ? std::to_string(*r.last_swr).substr(0, 4).c_str() : "-"); say(log, m);
        } else say(log, "tune: the tuner did not confirm the saved relays: searching");
        r.last_fwd_w = 0; r.last_swr.reset();
        atu_.drain(); atu_.init(); clk_.sleep(1.5); atu_.drain();                                  // the search starts as it always has
        auto rep2 = atu_report_locked();
        if (!rep2 || !rep2->ind || !rep2->cap || !rep2->hiz) { r.why_not = "the tuner did not report its relays: not keying"; r.outcome.reset(); return r; }
        if (abort_) { r.why_not = "stopped before keying"; return r; }
    }
    // 2. The full search, up to kTuneSearches times: a fail to reach the threshold is often followed by a pass (seen on 20, 40, 60 and 80 m). Only the
    //    tuner's own "could not bring the SWR below the threshold" is retried; no RF, a safety stop, Stop or our limits end it.
    for (int attempt = 1; ; ++attempt) {
        TxGate gate(fx_, gc, clk_); gate.arm(); TuneMeter am;
        auto poll = [&](const txm::Reading& rd) { if (p) p({clk_.now() - t0, src.level(), rd}); if (abort_) gate.unkey("aborted"); else if (st.failed()) gate.unkey("the I/Q stream failed"); };
        r.why_not.clear();
        r.outcome = run_atu_tune(gate, atu_, cal_.meter, band, threshold, true, 1, ready, &am, &r.why_not, carrier, poll);
        if (!r.outcome && abort_) r.why_not = "stopped before keying";
        r.last_fwd_w = 0; r.last_swr.reset();
        for (auto& x : am.readings) { if (x.fwd_w > 0.5) { r.last_fwd_w = x.fwd_w; r.last_swr = x.swr; } }
        gate.ensure_unkeyed(2.0);
        meter.max_fwd_w = std::max(meter.max_fwd_w, am.max_fwd_w);
        r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); keyed_ = false; note_stop(r.stop); r.searches = attempt;
        const bool retry = r.outcome && r.outcome->result == atu::Atu::TuneResult::Fail && r.outcome->fail_reason == uint8_t(atu::Fail::SwrTooHigh)
                           && r.stop == "tune finished" && !r.unkey_failed && !abort_ && !st.failed() && attempt < kTuneSearches;
        if (!retry) break;
        say(log, "tune: search " + std::to_string(attempt) + " of " + std::to_string(kTuneSearches) + " could not bring the SWR below the threshold: searching again");
        atu_.drain(); atu_.init(); clk_.sleep(1.5); atu_.drain();                                  // as a fresh press of Tune (those passed on the second or third go)
        auto rep3 = atu_report_locked();
        if (!rep3 || !rep3->ind || !rep3->cap || !rep3->hiz || abort_) break;
    }
    if (r.outcome) r.outcome->seconds = clk_.now() - t0;
    r.max_fwd_w = meter.max_fwd_w;
    // A pass only counts when the tuner finished by itself ("tune finished") and reports a usable SWR. A "pass" read after our own limit cut the
    // carrier (the key-down time limit, a power limit, Stop) is not a match: seen 2026-11-21 on 12 m (15 s limit, SWR 1022 stored).
    if (r.outcome && r.outcome->result == atu::Atu::TuneResult::Pass) {
        const auto& s = r.outcome->status;
        if (r.stop != "tune finished") r.pass_rejected = "the tuner reported a pass only after the carrier was cut (" + r.stop + "): not a match, nothing saved";
        else if ((!s.fwd_w || *s.fwd_w < 0.5) && !(r.last_fwd_w > 0.5 && r.last_swr && *r.last_swr <= threshold + 0.5)) {   // the tuner's SWR read without power: our own PA meter decides
            char b[200]; std::snprintf(b, sizeof b, "the tuner reported a pass with %.2f W forward and our meter read %s: not a match, nothing saved", s.fwd_w ? *s.fwd_w : 0.0,
                                       r.last_swr ? ("SWR " + std::to_string(*r.last_swr).substr(0, 4)).c_str() : "no power"); r.pass_rejected = b; }   // seen 2026-11-25 on 60 m: "SWR 1.00" at 0.00 W overwrote a good setting; 2026-11-26 on 15 m a quick real pass also read 0.00 W
        else if (s.swr && *s.swr > 3.0) { char b[120]; std::snprintf(b, sizeof b, "the tuner reported a pass at SWR %.1f: not a match, nothing saved", *s.swr); r.pass_rejected = b; }
        if (!r.pass_rejected.empty()) { r.outcome->result = atu::Atu::TuneResult::Timeout; say(log, "tune: " + r.pass_rejected); }
    }
    if (r.outcome && r.outcome->result == atu::Atu::TuneResult::Pass && r.outcome->status.ind && r.outcome->status.cap && r.outcome->status.hiz) {
        const auto& s = r.outcome->status; atu::Setting set; set.ind = *s.ind; set.cap = *s.cap; set.hiz = *s.hiz != 0;
        set.swr = s.swr ? *s.swr : 0; set.fwd_w = s.fwd_w ? *s.fwd_w : 0; set.freq_hz = mhz * 1e6;
        char ts[32]; std::time_t t = std::time(nullptr); std::strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t)); set.utc = ts;
        mem_.store(band, set, o.tx_ant); r.saved = set;
    }
    char m[200]; std::snprintf(m, sizeof m, "tune: %s (%s), max %.1f W", !r.outcome ? "refused" : r.outcome->result == atu::Atu::TuneResult::Pass ? "PASS" :
                               r.outcome->result == atu::Atu::TuneResult::Fail ? "FAIL" : "stopped", r.stop.c_str(), r.max_fwd_w); say(log, m);
    return r;
}

std::optional<atu::Status> TxControl::atu_report_locked() { if (retired_ || !armed_) return std::nullopt; try { atu_.request_update(); return atu_.status(); } catch (...) { return std::nullopt; } }
std::optional<atu::Status> TxControl::atu_report() {              // never alongside an over or a tune (they use the same tuner link): busy reads as no report
    std::unique_lock<std::mutex> l(op_, std::try_to_lock);
    if (!l.owns_lock()) return std::nullopt;
    return atu_report_locked();
}

BridgeBurst TxControl::bridge_burst(double mhz, double power_w, double seconds, double max_swr, const Options& o, const ProgressFn& p, bool poll_atu, bool null_hold) { forget_prep();
    std::lock_guard<std::mutex> l(op_); BridgeBurst r; Busy b(*this);
    if (!armed_) { r.why_not = "transmit is not armed"; return r; }
    const int band = txm::band_of(mhz * 1e6);
    if (band < 0) { r.why_not = "outside the amateur bands"; return r; }
    if (!(power_w >= 1) || power_w > kBridgeMaxW) { r.why_not = "bridge-null power must be 1..50 W"; return r; }
    if (null_hold) { if (!(seconds >= 1) || seconds > kNullHoldMaxS) { r.why_not = "a bridge-null hold lasts 1..20 s"; return r; } }
    else if (!(seconds >= 1) || seconds > (power_w <= kHoldMaxW ? kHoldMaxS : kBridgeMaxS)) { r.why_not = power_w <= kHoldMaxW ? "a carrier of 30 W or less lasts 1..15 s" : "a burst over 30 W lasts 1..4 s"; return r; }
    if (!(max_swr >= 1.5) || max_swr > 4.0) { r.why_not = "the SWR limit must be 1.5..4.0"; return r; }
    if (o.tx_ant < 1 || o.tx_ant > 3) { r.why_not = "transmit antenna must be ANT1..ANT3"; return r; }
    const double k = k_at(band, power_w);
    if (!(k > 1000)) { r.why_not = std::string("no drive calibration on ") + txm::band_name(band) + ": run firesidecal first"; return r; }
    const double drive = std::sqrt(power_w / k), cap = std::min(std::sqrt(1.1 * kBridgeMaxW / k), txs::kAbsoluteMaxDrive);
    if (drive > cap) { r.why_not = "the drive for this power is above the ceiling"; return r; }
    if (auto why = lines_ready(mhz); !why.empty()) { r.why_not = why; return r; }
    prepare(mhz, 1, o.tx_ant);
    txo::ToneSource src(o.rate, 8); src.set_tap(iq_tap()); src.set_cap(cap); src.set_target(drive); src.set_tone_hz(o.tone_hz); src.set_mirror(o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]);
    txo::Stream st(pcm_(o.rate), src); clk_.sleep(0.3);
    if (st.failed()) { r.why_not = "the I/Q stream failed to start"; return r; }
    GateConfig gc; gc.max_key_s = seconds + 1.0; gc.max_fwd_w = 1.2 * power_w; gc.hard_fwd_w = 1.4 * power_w; gc.max_rev_w = 0.4 * power_w; gc.max_swr = max_swr; gc.swr_min_fwd_w = 2.0; gc.grace_s = 0.2;
    KeyHook kh(key_hook_);
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (abort_) { r.why_not = "stopped before keying"; return r; }
    if (!gate.key("bridge null burst", gc.max_key_s, &why)) { r.why_not = why; r.unkey_failed = gate.unkey_failed(); note_stop(why); return r; }
    keyed_ = true; src.set_keyed(true);
    const double t0 = clk_.now(); double sf = 0, sr = 0, sa = 0, ss = 0, sraw = 0, af_sum = 0, ar_sum = 0, as_sum = 0, atu_t = -1; int n = 0, ns = 0, na = 0; bool atu_pending = false;
    txm::PaCal bare = cal_.meter; bare.scale = {};                                   // the same reading without the meter correction
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        txm::Reading rd; int af = 0, ar = 0;
        try { af = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)); ar = int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev)); rd = txm::read(cal_.meter, band, af, ar); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        if (p) p({clk_.now() - t0, src.level(), rd, double(ar)});
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        const double t = clk_.now() - t0;
        if (t >= std::min(1.0, seconds / 2)) { sf += rd.fwd_w; sr += rd.rev_w; sa += ar; sraw += txm::read(bare, band, af, ar).fwd_w; ++n; if (rd.swr) { ss += *rd.swr; ++ns; } }   // after the soft start: settled
        if (poll_atu && t >= 1.0) {                                                   // the tuner's meter: report requests only (as the ramp's comparison)
            if (t - atu_t >= 0.5) {
                if (atu_pending) { const auto& a = atu_.status(); if (a.fwd_w && a.swr) { af_sum += *a.fwd_w; ar_sum += a.rev_w.value_or(0); as_sum += *a.swr; ++na; } }
                atu_t = t; atu_pending = true;
                try { atu_.drain(); atu_.clear_meter(); atu_.send(atu::FWD_PWR); atu_.send(atu::REV_PWR); atu_.send(atu::SWR); } catch (const std::exception&) { atu_pending = false; }
            } else { try { atu_.poll(5); } catch (const std::exception&) {} }
        }
        if (t >= seconds) { gate.unkey("burst finished"); break; }
        clk_.sleep(0.05);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false;
    r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); r.seconds = clk_.now() - t0; note_stop(r.stop);
    if (n > 0) { r.fwd_w = sf / n; r.rev_w = sr / n; r.adc_rev = sa / n; r.rev_mv = rev_millivolts(r.adc_rev); r.samples = n; r.raw_fwd_w = sraw / n; }
    if (na > 0) { r.atu_fwd_w = af_sum / na; r.atu_rev_w = ar_sum / na; r.atu_swr = as_sum / na; r.atu_samples = na; }
    if (ns > 0) r.swr = ss / ns;
    r.ok = r.stop == "burst finished" && n > 0;
    return r;
}
bool TxControl::set_atu_relays(int ind, int cap, bool hiz, const LogFn& log) { forget_prep();
    std::lock_guard<std::mutex> l(op_);
    if (!armed_) { say(log, "transmit is not armed"); return false; }
    if (ind < 0 || ind > 127 || cap < 0 || cap > 127) { say(log, "relay values must be 0..127"); return false; }
    const bool ok = atu_.set_relays(ind, cap, hiz);
    char m[120]; std::snprintf(m, sizeof m, "ATU relays ind %d cap %d %s %s", ind, cap, hiz ? "Hi-Z" : "Lo-Z", ok ? "set (no RF)" : "NOT confirmed by the tuner"); say(log, m);
    return ok;
}
bool TxControl::restore_relays(int band, int ant, const LogFn& log) { forget_prep();
    std::lock_guard<std::mutex> l(op_);
    if (!armed_) { say(log, "transmit is not armed"); return false; }
    auto s = mem_.recall(band, ant); if (!s) { say(log, std::string("nothing stored for ") + txm::band_name(band) + " ANT" + std::to_string(ant)); return false; }
    const bool ok = atu_.set_relays(s->ind, s->cap, s->hiz);
    char m[200]; std::snprintf(m, sizeof m, "ATU %s ANT%d: ind %d cap %d %s %s", txm::band_name(band), ant, s->ind, s->cap, s->hiz ? "Hi-Z" : "Lo-Z", ok ? "restored (no RF)" : "NOT confirmed by the tuner");
    std::string msg = m;
    if (!ok) { const auto& st = atu_.status(); char b[120]; std::snprintf(b, sizeof b, " (it reports ind %s cap %s %s)", st.ind ? std::to_string(*st.ind).c_str() : "?", st.cap ? std::to_string(*st.cap).c_str() : "?", st.hiz ? (*st.hiz ? "Hi-Z" : "Lo-Z") : "?"); msg += b; }
    say(log, msg);
    return ok;
}
}  // namespace fireside::txc

namespace fireside::txc {
namespace {
// A rendered slot (48 kHz, sample 0 = slot start) at the stream rate, envelope normalised to 1. The resampler's filter delay is measured and removed so
// sample n is still slot start + n / rate (the FT8 timing). A proper filter, not interpolation: images would be transmitted ~46 kHz from the carrier.
}  // namespace

TxControl::FtPrepared TxControl::prepare_ft(const std::string& text, double audio_hz, bool ft4, double rate) {
    if (!(audio_hz >= 200 && audio_hz <= 3000)) throw std::invalid_argument("audio frequency must be 200..3000 Hz");
    if (text.find_first_not_of(' ') == std::string::npos) throw std::invalid_argument("no message to send");
    if (!(rate == 48000 || rate == 96000 || rate == 192000)) throw std::invalid_argument("stream rate must be 48, 96 or 192 kHz");
    const tx::DigiMode mode = ft4 ? tx::DigiMode::FT4 : tx::DigiMode::FT8;
    FtPrepared f; f.rate = rate; f.ft4 = ft4; f.text = text; f.audio_hz = audio_hz;
    f.buf = decode::synth_ft_iq(text, audio_hz, rate, ft4, tx::default_start_offset_s(mode));   // the analytic GFSK directly at the stream rate (ms, not ~3 s)
    if (f.buf.empty()) throw std::runtime_error("cannot encode this message: \"" + text + "\"");
    return f;
}
SendResult TxControl::send_ft(double mhz, const std::string& text, double audio_hz, bool ft4, tx::Parity parity, double power_w, const Options& o,
                               const ProgressFn& p, const LogFn& log) {
    FtPrepared f;
    try { f = prepare_ft(text, audio_hz, ft4, o.rate); } catch (const std::exception& e) { SendResult r; r.why_not = e.what(); if (log) log(std::string("send refused: ") + e.what()); return r; }
    return send_prepared(mhz, f, parity, power_w, o, p, log, 1.5);
}
TxControl::FtPrepared TxControl::prepare_wspr(const std::string& call, const std::string& grid4, double power_w, double audio_hz, double rate) {
    if (!(audio_hz >= wspr::kAudioLoHz && audio_hz <= wspr::kAudioHiHz)) throw std::invalid_argument("WSPR audio frequency must be 1400..1600 Hz");
    if (!(power_w >= 1 && power_w <= kWsprMaxWatts)) throw std::invalid_argument("WSPR power must be 1..20 W");
    if (!(rate == 48000 || rate == 96000 || rate == 192000)) throw std::invalid_argument("stream rate must be 48, 96 or 192 kHz");
    const int dbm = wspr::dbm_for_watts(power_w);
    const auto sym = wspr::encode(call, grid4, dbm);                                              // throws for a compound call or a bad grid
    FtPrepared f; f.rate = rate; f.mode = tx::DigiMode::WSPR; f.audio_hz = audio_hz;
    f.text = call + " " + grid4 + " " + std::to_string(dbm);
    f.buf = wspr::synth_iq(sym, audio_hz, rate, tx::default_start_offset_s(tx::DigiMode::WSPR), tx::default_start_offset_s(tx::DigiMode::WSPR) + wspr::kSignalS);   // sample 0 = slot start
    return f;
}
SendResult TxControl::send_wspr(double mhz, const std::string& call, const std::string& grid4, double audio_hz, tx::Parity parity, double power_w, const Options& o,
                                const ProgressFn& p, const LogFn& log, double min_lead_s, double only_slot_utc) {
    FtPrepared f;
    try { f = prepare_wspr(call, grid4, power_w, audio_hz, o.rate); f.only_slot_utc = only_slot_utc; } catch (const std::exception& e) { SendResult r; r.why_not = e.what(); if (log) log(std::string("send refused: ") + e.what()); return r; }
    return send_impl(mhz, std::move(f), parity, power_w, o, p, log, min_lead_s);
}
SendResult TxControl::send_prepared(double mhz, const FtPrepared& f, tx::Parity parity, double power_w, const Options& o,
                                     const ProgressFn& p, const LogFn& log, double min_lead_s) {
    FtPrepared copy = f; return send_impl(mhz, std::move(copy), parity, power_w, o, p, log, min_lead_s);
}
SendResult TxControl::send_impl(double mhz, FtPrepared&& f, tx::Parity parity, double power_w, const Options& o,
                                const ProgressFn& p, const LogFn& log, double min_lead_s) { forget_prep();
    std::lock_guard<std::mutex> l(op_); SendResult r; Busy b(*this);
    auto no = [&](const std::string& w) { r.why_not = w; say(log, "send refused: " + w); return r; };
    const std::string text = f.text; const double audio_hz = f.audio_hz; const bool ft4 = f.ft4; const double only_slot = f.only_slot_utc;
    const tx::DigiMode mode = f.mode == tx::DigiMode::WSPR ? tx::DigiMode::WSPR : ft4 ? tx::DigiMode::FT4 : tx::DigiMode::FT8;
    const bool is_wspr = mode == tx::DigiMode::WSPR; const char* label = is_wspr ? "WSPR" : ft4 ? "FT4" : "FT8";
    if (!armed_) return no("transmit is not armed");
    if (f.buf.empty() || f.rate != o.rate) return no("the prepared signal does not match the stream rate");
    const int band = txm::band_of((mhz * 1e6) + audio_hz + 50);
    if (band < 0 || txm::band_of(mhz * 1e6) != band) return no("outside the amateur bands");
    if (is_wspr ? !(power_w >= 1 && power_w <= kWsprMaxWatts) : (!(power_w >= 1) || power_w > txs::kMaxWatts)) return no(is_wspr ? "WSPR power must be 1..20 W" : "power must be 1..100 W");
    const double off = tx::default_start_offset_s(mode), sig = tx::signal_seconds(mode), slot_len = tx::slot_seconds(mode);
    auto buf = std::move(f.buf);

    // drive: measured level, else the EEPROM table (errs low); the closed loop below trims it either way
    const double k = k_at(band, power_w), dcap = drive_cap(band);
    if (!(k > 1000)) return no(std::string(txm::band_name(band)) + " is not calibrated for transmit: run firesidecal (into a dummy load)");   // no estimates (user 2026-11-29)
    double drive = std::sqrt(power_w / k);
    if (!(drive > 0)) return no("no usable drive for this power on this band");
    if (drive > dcap) {                                              // more than the band's drive ceiling allows: send at the ceiling, never above it
        const double was = power_w; drive = dcap; if (k > 1000) power_w = std::max(1.0, dcap * dcap * k);
        r.limited_to_w = power_w; char m[160]; std::snprintf(m, sizeof m, "%.0f W is above this band's limit: sending at %.1f W (the drive ceiling)", was, power_w); say(log, m);
    }
    const double drive_max = std::min(dcap, drive * 2.0);          // the loop may raise the drive by at most 6 dB
    tx::TxPlan plan;
    try { plan = tx::plan_tx(utc_(), mode, parity, off, is_wspr ? 0.0 : 2.0, min_lead_s); } catch (const std::exception& e) { return no(e.what()); }
    if (only_slot > 0 && std::fabs(plan.slot.start_utc - only_slot) > 0.5) return no("missed its slot (not ready in time)");
    r.slot_utc = plan.slot.start_utc; r.late_s = plan.skip_s;
    if (o.tx_ant < 1 || o.tx_ant > 3) return no("transmit antenna must be ANT1..ANT3");
    if (auto why = lines_ready(mhz); !why.empty()) return no(why);
    prepare(mhz, 1, o.tx_ant);                                    // USB, TX DDS on the dial
    drive /= std::sqrt(2.0);                                       // soft start: 3 dB low, the loop below brings it up to the set power within about 0.7 s
    txo::ToneSource src(o.rate, 8); src.set_tap(iq_tap()); src.set_cap(std::min(dcap, drive_max * 1.1)); src.set_target(drive); src.set_mirror(o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]); src.set_buffer(std::move(buf));
    txo::Stream st(pcm_(o.rate), src);
    const double latency_s = st.latency_s();                      // what the playback device holds before a sample is sent
    auto wait_until = [&](double utc) { while (!abort_ && utc_() < utc) clk_.sleep(std::min(0.05, std::max(0.001, utc - utc_()))); };
    wait_until(plan.skip_s > 0 ? plan.audio_start_utc - 0.15 : plan.slot.start_utc - 0.15);   // ~0.15 s before the slot (joining late: as planned)
    if (abort_) { r.stop = "aborted before keying"; return r; }
    if (st.failed()) return no("the I/Q stream failed to start");
    GateConfig gc; gc.max_key_s = slot_len; gc.max_fwd_w = fwd_limit_w(power_w); gc.max_rev_w = std::max(2.0, 0.5 * power_w); gc.max_swr = 3.0;
    gc.grace_s = kOverGraceS; gc.hard_fwd_w = hard_fwd_limit_w(power_w);              // a key-down overshoot is ridden out for 0.15 s; the hard limit never
    KeyHook kh(key_hook_);
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (!gate.key(std::string(label) + " " + text, gc.max_key_s, &why)) { r.unkey_failed = gate.unkey_failed(); note_stop(why); return no(why); }
    keyed_ = true;
    src.seek((long long)std::llround((utc_() + latency_s - plan.slot.start_utc) * o.rate)); src.set_keyed(true);
    const double sig_start = plan.slot.start_utc + off, sig_end = sig_start + sig, t0 = clk_.now();
    double next_trim = sig_start + 0.4, sum_fwd = 0; int n_fwd = 0;
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        const double now = utc_();
        if (src.done() || now > sig_end + 0.15) { gate.unkey("over finished"); r.sent = true; break; }
        txm::Reading rd;
        try { rd = txm::read(cal_.meter, band, int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev))); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        r.max_fwd_w = std::max(r.max_fwd_w, rd.fwd_w); if (p) p({clk_.now() - t0, src.level(), rd});
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        if (now > sig_start + 0.3 && now < sig_end - 0.2 && rd.fwd_w > 0.05) {   // a low floor: an EEPROM-estimated drive reads low at a few W; drive_max bounds the rise
            if (now >= next_trim && now < sig_start + 3.0) {        // closed loop: trim towards the set power in the first 3 s (constant envelope)
                drive = std::clamp(drive * std::clamp(std::sqrt(power_w / rd.fwd_w), 0.8, 1.25), 0.0, drive_max); src.set_target(drive); next_trim = now + 0.25;
            } else if (now >= sig_start + 3.3) { sum_fwd += rd.fwd_w; ++n_fwd; r.swr = rd.swr; }
        }
        clk_.sleep(0.05);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false; r.unkeyed_utc = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); r.drive = drive; note_stop(r.stop);
    if (n_fwd > 3) {
        r.mean_fwd_w = sum_fwd / n_fwd; r.k = r.mean_fwd_w / (drive * drive);
        // No learning (user 2026-11-29: calibration is only changed by firesidecal). An over that needed a big trim is said: antenna or calibration.
        if (r.sent && k > 1000) { r.cal_error = r.k / k - 1.0;
            if (std::fabs(r.cal_error) > kTrimWarn) { char w[200]; std::snprintf(w, sizeof w, "this over needed %+.0f %% power trim on %s: check the antenna, or recalibrate this band (firesidecal)",
                                                                              100.0 * -r.cal_error, txm::band_name(band)); say(log, w); } }
    }
    char m[200]; std::snprintf(m, sizeof m, "%s %s: %s, %.1f W (set %.1f W)%s", label, text.c_str(), r.stop.c_str(), r.mean_fwd_w, power_w, r.late_s > 0 ? " (joined late)" : ""); say(log, m);
    return r;
}
}  // namespace fireside::txc

namespace fireside::txc {
VoiceResult TxControl::voice(double mhz, IAudioIn& in, const std::function<bool()>& ptt, const VoiceOptions& v, const ProgressFn& p, const LogFn& log) {
    if (v.fm || v.am) return voice_fm(mhz, in, ptt, v, p, log);                           // FM and AM: the same constant set-up (PowerSDR: TX offset 11025)
    forget_prep();
    std::lock_guard<std::mutex> l(op_); VoiceResult r; Busy b(*this);
    auto no = [&](const std::string& w) { r.why_not = w; say(log, "voice refused: " + w); return r; };
    if (!armed_) return no("transmit is not armed");
    const int band = txm::band_of(mhz * 1e6);
    if (band < 0 || txm::band_of(mhz * 1e6 + (v.lsb ? -3000.0 : 3000.0)) != band) return no("outside the amateur bands");
    if (!(v.peak_w >= 1 && v.peak_w <= txs::kMaxWatts)) return no("peak power must be 1..100 W");
    if (!(v.max_key_s > 0 && v.max_key_s <= 600)) return no("time-out must be 1..600 s");
    const double k = k_at(band, v.peak_w); if (!(k > 1000)) return no("this band is not calibrated for transmit: run firesidecal");
    const double ceiling = v.chain.iq_limiter.ceiling, dcap = drive_cap(band);
    double peak_w = v.peak_w;
    double drive = std::sqrt(peak_w / k) / ceiling;                            // full-scale processed audio (= the ceiling) -> peak_w
    if (!(drive > 0)) return no("no usable drive for this power on this band");
    if (drive * ceiling > dcap) {                                              // above the band's drive ceiling: the ceiling, never above it
        drive = dcap / ceiling; peak_w = std::max(1.0, dcap * dcap * k); r.limited_to_w = peak_w;
        char m[160]; std::snprintf(m, sizeof m, "%.0f W PEP is above this band's limit: %.1f W PEP (the drive ceiling)", v.peak_w, peak_w); say(log, m);
    }
    tx::TxChainConfig cc = v.chain; cc.mic.sample_rate = 48000; cc.ssb.sideband = v.lsb ? tx::Sideband::LSB : tx::Sideband::USB;
    tx::TxChain chain(cc);
    if (v.o.tx_ant < 1 || v.o.tx_ant > 3) return no("transmit antenna must be ANT1..ANT3");
    if (auto why = lines_ready(mhz); !why.empty()) return no(why);
    prepare(mhz, v.lsb ? 0 : 1, v.o.tx_ant);
    txo::ToneSource src(v.o.rate, 8); src.set_tap(iq_tap()); src.set_cap(std::min(dcap, drive * ceiling * 1.05)); src.set_target(drive); src.set_mirror(v.o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]); src.set_live(size_t(v.o.rate * 0.06));
    // the producer: audio -> chain -> I/Q 48 kHz -> stream rate -> the live ring (keeps ~40 ms queued)
    std::atomic<bool> stop{false}; std::atomic<bool> failed{false}; std::string prod_err; std::atomic<float> iq_peak{0.0f}; std::atomic<bool> keyed_now{false};
    r.drive_start = drive;
    std::thread prod([&] {
        try {
            std::unique_ptr<dsp::RationalResampler> rs; if (v.o.rate != 48000) rs = std::make_unique<dsp::RationalResampler>(48000.0, v.o.rate);
            std::vector<float> a(480), mon; std::vector<tx::cf> iq; std::vector<dsp::cf> up; std::vector<std::complex<float>> out;
            while (!stop) {
                const size_t n = in.read(a.data(), a.size(), 0.05); if (n == 0) continue;
                iq.clear(); chain.process(a.data(), n, iq);
                if (keyed_now) { float pk = iq_peak.load(); for (auto& z : iq) pk = std::max(pk, std::abs(z)); iq_peak = pk; }   // what the transmitter is given while keyed
                if (v.monitor) { mon.resize(iq.size()); for (size_t i = 0; i < iq.size(); ++i) mon[i] = iq[i].real(); try { v.monitor(mon.data(), mon.size()); } catch (...) {} }   // what a receiver hears
                const std::complex<float>* src_p; size_t m;
                if (rs) { up.clear(); rs->process(iq.data(), iq.size(), up); src_p = up.data(); m = up.size(); } else { out.assign(iq.begin(), iq.end()); src_p = out.data(); m = out.size(); }
                size_t done = 0; while (done < m && !stop) { const size_t w = src.push_live(src_p + done, m - done); done += w; if (done < m) std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            }
        } catch (const std::exception& e) { prod_err = e.what(); failed = true; }
    });
    struct Join { std::atomic<bool>& s; std::thread& t; ~Join() { s = true; if (t.joinable()) t.join(); } } join{stop, prod};
    txo::Stream st(pcm_(v.o.rate), src);
    for (int i = 0; i < 40 && src.live_queued() < size_t(v.o.rate * 0.03) && !failed; ++i) clk_.sleep(0.005);   // ~30 ms of audio queued first
    if (failed) return no("audio input: " + prod_err);
    if (st.failed()) return no("the I/Q stream failed to start");
    if (!ptt()) { r.stop = "PTT released before keying"; return r; }
    GateConfig gc; gc.max_key_s = v.max_key_s; gc.max_fwd_w = fwd_limit_w(peak_w); gc.max_rev_w = std::max(2.0, 0.5 * peak_w); gc.max_swr = 3.0;
    gc.grace_s = kOverGraceS; gc.hard_fwd_w = hard_fwd_limit_w(peak_w);               // as FT8: a key-down overshoot (a data program's tone starts hard) is ridden out, the hard limit never
    KeyHook kh(key_hook_);
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (!gate.key(v.lsb ? "voice LSB" : "voice USB", gc.max_key_s, &why)) { r.unkey_failed = gate.unkey_failed(); note_stop(why); return no(why); }
    keyed_ = true; r.keyed = true; src.set_keyed(true); keyed_now = true; const double t0 = clk_.now(); double last_trim = t0;
    double sum_w = 0, sum_talk_w = 0; int n_w = 0, n_talk = 0;
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (!ptt()) { gate.unkey("PTT released"); break; }
        if (failed) { gate.unkey("audio input failed: " + prod_err); break; }
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        txm::Reading rd;
        try { rd = txm::read(cal_.meter, band, int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev))); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        r.max_fwd_w = std::max(r.max_fwd_w, rd.fwd_w); sum_w += rd.fwd_w; ++n_w; if (rd.fwd_w > 0.05 * peak_w) { sum_talk_w += rd.fwd_w; ++n_talk; }
        if (p) p({clk_.now() - t0, src.level(), rd});
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        if (rd.fwd_w > 1.1 * peak_w && clk_.now() - last_trim >= 0.2) { drive *= 0.9; src.set_target(drive); last_trim = clk_.now(); ++r.trims; }   // ALC: only ever down
        clk_.sleep(0.02);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false;
    keyed_now = false; { const float pk = iq_peak.load(); r.iq_peak_db = pk > 0 && ceiling > 0 ? 20.0 * std::log10(double(pk) / ceiling) : -200.0; }
    r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); r.seconds = clk_.now() - t0; r.drive = drive; r.underruns = src.live_underruns(); note_stop(r.stop);
    r.mean_fwd_w = n_w ? sum_w / n_w : 0; r.talk_fwd_w = n_talk ? sum_talk_w / n_talk : 0;
    char m[200]; std::snprintf(m, sizeof m, "voice %s: %s, %.1f s, max %.1f W (peak set %.0f W)", v.lsb ? "LSB" : "USB", r.stop.c_str(), r.seconds, r.max_fwd_w, peak_w); say(log, m);
    return r;
}
VoiceResult TxControl::voice_fm(double mhz, IAudioIn& in, const std::function<bool()>& ptt, const VoiceOptions& v, const ProgressFn& p, const LogFn& log) {
    forget_prep();
    std::lock_guard<std::mutex> l(op_); VoiceResult r; Busy b(*this);
    const bool am = v.am && !v.fm; const char* M = am ? "AM" : "FM";
    auto no = [&](const std::string& w) { r.why_not = w; say(log, std::string(M) + " refused: " + w); return r; };
    if (!armed_) return no("transmit is not armed");
    if (!am && v.fm_deviation_hz != 2500 && v.fm_deviation_hz != 5000) return no("FM deviation must be 2.5 or 5 kHz");
    if (am && !(v.peak_w >= 1 && v.peak_w <= kAmMaxCarrierW)) return no("AM carrier power must be 1..25 W");
    const double tx_mhz = !am && v.fm_tx_mhz > 0 ? v.fm_tx_mhz : mhz; r.tx_mhz = tx_mhz;      // the repeater input (shift / split), else the dial
    const int band = txm::band_of(tx_mhz * 1e6);
    if (band < 0) return no("the transmit frequency is outside the radio's bands (no drive calibration there)");
    if (!(v.peak_w >= 1 && v.peak_w <= txs::kMaxWatts)) return no("FM power must be 1..100 W");
    if (!(v.max_key_s > 0 && v.max_key_s <= 600)) return no("time-out must be 1..600 s");
    if (!(v.o.rate >= 48000 && v.o.rate <= 384000)) return no("FM needs a stream rate of 48 kHz or more");
    if (!(k_for(band) > 1000)) return no("this band is not calibrated for transmit: run firesidecal");
    // FM: a constant envelope at amplitude 1, drive -> power_w. AM: the envelope peak (1 + depth) is amplitude 1, so the drive gives the PEAK power;
    // the carrier (amplitude 1 / (1 + depth)) then has v.peak_w. power_w below is the power the gate and the meter work with (FM carrier, AM peak).
    const double pep_per_carrier = am ? (1 + kAmDepth) * (1 + kAmDepth) : 1.0;
    const double k = k_at(band, v.peak_w * pep_per_carrier);
    const double dcap = drive_cap(band); double power_w = v.peak_w * pep_per_carrier, drive = std::sqrt(power_w / k);
    if (!(drive > 0)) return no("no usable drive for this power on this band");
    if (drive > dcap) {
        drive = dcap; power_w = std::max(1.0, dcap * dcap * k); r.limited_to_w = power_w / pep_per_carrier;
        char m[160]; std::snprintf(m, sizeof m, "%.0f W is above this band's limit: %s at %.1f W%s (the drive ceiling)", v.peak_w, M, power_w / pep_per_carrier, am ? " carrier" : ""); say(log, m);
    }
    const double drive_max = std::min(dcap, drive * 1.4);           // the closed loop may raise the drive by at most 3 dB
    std::unique_ptr<tx::MicChain> mic; std::unique_ptr<tx::FmModulator> fm; std::unique_ptr<tx::AmModulator> amod;
    try {
        tx::MicChainConfig mc = v.chain.mic; mc.sample_rate = 48000; mic = std::make_unique<tx::MicChain>(mc);
        if (am) { tx::AmTxConfig ac; ac.sample_rate = 48000; ac.offset_hz = tx::kFmTxOffsetHz; ac.depth = kAmDepth;   // the offset: the DDS is 11.025 kHz low, as for FM (bug 2026-12-02: 0 put the AM carrier 11 kHz below the dial, mostly outside the TX filter, about 1 W)
            ac.audio_lo_hz = v.am_wide ? 100 : 300; ac.audio_hi_hz = v.am_wide ? 4500 : 3000; amod = std::make_unique<tx::AmModulator>(ac); }
        else { tx::FmTxConfig fc; fc.sample_rate = 48000; fc.deviation_hz = v.fm_deviation_hz; fc.ctcss_hz = v.ctcss_hz; fm = std::make_unique<tx::FmModulator>(fc); }
    } catch (const std::exception& e) { return no(e.what()); }
    if (v.o.tx_ant < 1 || v.o.tx_ant > 3) return no("transmit antenna must be ANT1..ANT3");
    if (auto why = lines_ready(tx_mhz); !why.empty()) return no(why);
    const int filt = am ? (v.am_wide ? 4500 : 3000) : fm_tx_filter_hz(v.fm_deviation_hz);
    prepare(tx_mhz - tx::kFmTxOffsetHz / 1e6, am ? kAmDspMode : kFmDspMode, v.o.tx_ant, -filt, filt, int(tx::kFmTxOffsetHz));   // as PowerSDR: the DDS 11.025 kHz low, the signal that far above it
    txo::ToneSource src(v.o.rate, 8); src.set_tap(iq_tap()); src.set_cap(std::min(dcap, drive_max * 1.05)); src.set_target(drive / std::sqrt(2.0)); src.set_mirror(v.o.mirror_q);   // soft start 3 dB low
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]); src.set_live(size_t(v.o.rate * 0.06));
    std::atomic<bool> stop{false}, failed{false}, keyed_now{false}; std::string prod_err; std::atomic<double> peak_dev{0};
    std::thread prod([&] {
        try {
            std::unique_ptr<dsp::RationalResampler> rs; if (v.o.rate != 48000) rs = std::make_unique<dsp::RationalResampler>(48000.0, v.o.rate);
            std::vector<float> a(480), proc; std::vector<tx::cf> iq; std::vector<dsp::cf> up; std::vector<std::complex<float>> out; size_t burst_n = 0;
            while (!stop) {
                const size_t n = in.read(a.data(), a.size(), 0.05); if (n == 0) continue;
                proc.clear(); mic->process(a.data(), n, proc);
                bool burst = false;
                if (keyed_now && v.burst) { bool want = false; try { want = v.burst(); } catch (...) {} if (want) { burst = burst_n < 48000; burst_n += proc.size(); } else burst_n = 0; }   // at most 1 s per press
                if (v.monitor) { try { v.monitor(proc.data(), proc.size()); } catch (...) {} }
                iq.clear();
                if (amod) { amod->process(proc.data(), proc.size(), iq); peak_dev = amod->peak_modulation(); }
                else { fm->process(proc.data(), proc.size(), iq, burst); peak_dev = fm->peak_deviation_hz(); }
                const std::complex<float>* src_p; size_t m;
                if (rs) { up.clear(); rs->process(iq.data(), iq.size(), up); src_p = up.data(); m = up.size(); } else { out.assign(iq.begin(), iq.end()); src_p = out.data(); m = out.size(); }
                size_t done = 0; while (done < m && !stop) { const size_t w = src.push_live(src_p + done, m - done); done += w; if (done < m) std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
            }
        } catch (const std::exception& e) { prod_err = e.what(); failed = true; }
    });
    struct Join { std::atomic<bool>& s; std::thread& t; ~Join() { s = true; if (t.joinable()) t.join(); } } join{stop, prod};
    txo::Stream st(pcm_(v.o.rate), src);
    for (int i = 0; i < 40 && src.live_queued() < size_t(v.o.rate * 0.03) && !failed; ++i) clk_.sleep(0.005);
    if (failed) return no("audio input: " + prod_err);
    if (st.failed()) return no("the I/Q stream failed to start");
    if (!ptt()) { r.stop = "PTT released before keying"; return r; }
    GateConfig gc; gc.max_key_s = v.max_key_s; gc.max_fwd_w = fwd_limit_w(power_w); gc.max_rev_w = std::max(2.0, 0.5 * power_w); gc.max_swr = 3.0;
    gc.grace_s = kOverGraceS; gc.hard_fwd_w = hard_fwd_limit_w(power_w);
    KeyHook kh(key_hook_, (mhz - tx_mhz) * 1e6 + tx::kFmTxOffsetHz);                    // the shared DDS 11.025 kHz below the transmit frequency for the over (dial - shift)
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (!gate.key(am ? "voice AM" : "voice FM", gc.max_key_s, &why)) { r.unkey_failed = gate.unkey_failed(); note_stop(why); return no(why); }
    keyed_ = true; r.keyed = true; src.set_keyed(true); keyed_now = true; const double t0 = clk_.now(); double next_trim = t0 + 0.4, last_trim = t0; drive /= std::sqrt(2.0);
    r.drive_start = drive; double sum_w = 0; int n_w = 0; bool am_full = false;
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (!ptt()) { gate.unkey("PTT released"); break; }
        if (failed) { gate.unkey("audio input failed: " + prod_err); break; }
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        txm::Reading rd;
        try { rd = txm::read(cal_.meter, band, int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev))); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        r.max_fwd_w = std::max(r.max_fwd_w, rd.fwd_w); if (clk_.now() - t0 > (am ? 0.5 : 3.3)) { sum_w += rd.fwd_w; ++n_w; }   // after the soft start (AM) / the closed loop (FM)
        if (p) p({clk_.now() - t0, src.level(), rd});
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        const double now = clk_.now();
        if (am) {                                                                       // AM: the meter reads the speech too, so no trim up: the soft start, then the drive
            if (!am_full && now >= t0 + 0.3) { drive *= std::sqrt(2.0); src.set_target(drive); am_full = true; }   // the drive measured on a 50 ohm load (Calibrate with a load)
            else if (rd.fwd_w > 1.1 * power_w && now - last_trim >= 0.2) { drive *= 0.9; src.set_target(drive); last_trim = now; ++r.trims; }   // only ever down
        } else if (now < t0 + 3.0) {                                                    // closed loop in the first 3 s (a constant carrier): trim towards the set power
            if (now >= next_trim && rd.fwd_w > 0.05) { drive = std::clamp(drive * std::clamp(std::sqrt(power_w / rd.fwd_w), 0.8, 1.25), 0.0, drive_max); src.set_target(drive); next_trim = now + 0.25; ++r.trims; }
        } else if (rd.fwd_w > 1.1 * power_w && now - last_trim >= 0.2) { drive *= 0.9; src.set_target(drive); last_trim = now; ++r.trims; }   // afterwards: only ever down
        clk_.sleep(0.02);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false; keyed_now = false;
    r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); r.seconds = clk_.now() - t0; r.drive = drive; r.underruns = src.live_underruns(); note_stop(r.stop);
    r.mean_fwd_w = n_w ? sum_w / n_w : 0; r.talk_fwd_w = r.mean_fwd_w; r.fm_peak_dev_hz = am ? 0 : peak_dev.load(); r.am_peak_mod = am ? peak_dev.load() : 0;
    if (am) {
        char m[240]; std::snprintf(m, sizeof m, "voice AM: %s, %.1f s, max %.1f W, mean %.1f W (carrier %.0f W, peaks to %.0f W), peak modulation %.0f %%, %s audio", r.stop.c_str(), r.seconds, r.max_fwd_w,
                                   r.mean_fwd_w, power_w / pep_per_carrier, power_w, 100 * r.am_peak_mod, v.am_wide ? "wide" : "regular"); say(log, m);
        return r;
    }
    char sh[64] = ""; if (std::fabs(tx_mhz - mhz) > 1e-7) std::snprintf(sh, sizeof sh, ", TX %.4f MHz (%+.0f kHz from the dial)", tx_mhz, (tx_mhz - mhz) * 1000.0);
    char m[300]; std::snprintf(m, sizeof m, "voice FM: %s, %.1f s, max %.1f W, mean %.1f W (set %.0f W), peak deviation %.0f Hz%s%s", r.stop.c_str(), r.seconds, r.max_fwd_w, r.mean_fwd_w, power_w,
                               r.fm_peak_dev_hz, v.ctcss_hz > 0 ? (", CTCSS " + std::to_string(v.ctcss_hz).substr(0, 5) + " Hz").c_str() : "", sh); say(log, m);
    return r;
}
}  // namespace fireside::txc

namespace fireside::txc {
TxControl::GenCheck TxControl::sig_gen_check(double dial_mhz, double tone_hz, const std::function<std::pair<double, double>()>& read,
                                             const std::function<bool(bool)>& preamp, bool preamp_was_on, const LogFn& log) { forget_prep();
    std::lock_guard<std::mutex> l(op_); GenCheck r; Busy b(*this);
    auto say = [&](const std::string& m) { if (log) log(m); };
    if (!read) { r.why = "no receiver reading"; return r; }
    if (!(std::fabs(tone_hz) >= 200 && std::fabs(tone_hz) <= 3000)) { r.why = "the generator offset must be 200..3000 Hz from the dial"; return r; }
    auto wait = [&](double s) { const double t0 = clk_.now(); while (!abort_ && clk_.now() - t0 < s) clk_.sleep(0.05); };
    auto average = [&](double s, double* peak) {               // power average of the receiver's in-passband level, sampled every 0.1 s
        double sum = 0, pk = 0; int n = 0; const double t0 = clk_.now();
        while (!abort_ && clk_.now() - t0 < s) { const auto [d, p] = read(); if (d > -199) { sum += std::pow(10.0, d / 10.0); ++n; pk = p; } clk_.sleep(0.1); }
        if (peak) *peak = pk; return n ? 10.0 * std::log10(sum / n) : -200.0;
    };
    auto put_preamp_back = [&] { if (preamp) preamp(preamp_was_on); };
    if (preamp && preamp_was_on) preamp(false);                 // PowerSDR measures with the preamp off first
    wait(0.5); r.off_dbfs = average(1.5, nullptr);
    if (abort_) { put_preamp_back(); r.why = "stopped"; return r; }
    try { siggen::on(fx_, dial_mhz + tone_hz / 1e6); }
    catch (const std::exception& e) { r.why = std::string("could not switch the generator on: ") + e.what(); put_preamp_back(); return r; }
    say("signal generator on (receive only): receiver input = the radio's internal generator at " + std::to_string(dial_mhz + tone_hz / 1e6) + " MHz");
    wait(1.5); r.on_dbfs = average(2.0, &r.peak_hz);
    if (preamp && !abort_) {
        if (preamp(true)) { wait(0.5); r.preamp_dbfs = average(2.0, nullptr); r.preamp_measured = !abort_; }
        preamp(false);
    }
    r.restore_error = siggen::off(fx_);                         // always, whatever happened above
    put_preamp_back();
    say(r.restore_error.empty() ? "signal generator off: receiver input back to the antenna" : "SIGNAL GENERATOR OFF FAILED: " + r.restore_error);
    if (!r.restore_error.empty()) { r.why = "the generator could not be switched off (" + r.restore_error + "): power-cycle the radio"; return r; }
    if (abort_) { r.why = "stopped"; return r; }
    if (r.on_dbfs - r.off_dbfs < 30) { r.why = "the generator was not seen (only " + std::to_string(int(std::lround(r.on_dbfs - r.off_dbfs))) + " dB above the antenna's signal)"; return r; }
    if (std::fabs(r.peak_hz - tone_hz) > 150) { r.why = "the strongest signal was at " + std::to_string(int(std::lround(r.peak_hz))) + " Hz, not at the generator's " + std::to_string(int(tone_hz)) + " Hz"; return r; }
    if (r.on_dbfs > -3) { r.why = "the generator overloads the receiver"; return r; }
    r.ok = true; return r;
}
}  // namespace fireside::txc

namespace fireside::txc {
CwResult TxControl::cw(double mhz, ICwKeys& keys, const CwOptions& c, const ProgressFn& p, const LogFn& log) {
    std::lock_guard<std::mutex> l(op_); CwResult r; Busy b(*this);
    auto no = [&](const std::string& w) { r.why_not = w; forget_prep(); say(log, "CW refused: " + w); return r; };
    auto steady = [] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); };   // thread-safe (the generator uses it)
    const double t_call = steady();
    if (!armed_) return no("transmit is not armed");
    const int band = txm::band_of(mhz * 1e6);
    if (band < 0 || txm::band_of(mhz * 1e6 - 200) != band || txm::band_of(mhz * 1e6 + 200) != band) return no("outside the amateur bands");
    if (!(c.power_w >= 1 && c.power_w <= txs::kMaxWatts)) return no("power must be 1..100 W");
    if (!(c.hang_s >= 0.05 && c.hang_s <= 3)) return no("the break-in delay must be 0.05..3 s");
    if (!(c.max_over_s > 0 && c.max_over_s <= 1800) || !(c.max_keydown_s >= 1 && c.max_keydown_s <= 60)) return no("bad time limits");
    if (!(c.o.rate >= 8000 && c.o.rate <= 384000)) return no("bad stream rate");
    for (char ch : c.text) if (!(std::isalnum(static_cast<unsigned char>(ch)) || std::strchr(" .,?/=+-", ch))) return no(std::string("cannot send '") + ch + "' in Morse");
    const double k = k_at(band, c.power_w); if (!(k > 1000)) return no("this band is not calibrated for transmit: run firesidecal");
    double power_w = c.power_w, drive = std::sqrt(power_w / k); const double dcap = drive_cap(band);
    if (!(drive > 0)) return no("no usable drive for this power on this band");
    if (drive > dcap) {
        drive = dcap; power_w = std::max(1.0, dcap * dcap * k); r.limited_to_w = power_w;
        char m[160]; std::snprintf(m, sizeof m, "%.0f W is above this band's limit: CW at %.1f W (the drive ceiling)", c.power_w, power_w); say(log, m);
    }
    tx::KeyerConfig kc = c.keyer; kc.sample_rate = c.o.rate;
    std::unique_ptr<tx::IambicKeyer> keyer; std::unique_ptr<tx::CwShaper> shaper; std::vector<uint8_t> text_key;
    try {
        keyer = std::make_unique<tx::IambicKeyer>(kc);
        shaper = std::make_unique<tx::CwShaper>(tx::CwShapeConfig{c.o.rate, c.edge_ms, kCwOffsetHz, 1.0});
        if (!c.text.empty()) text_key = tx::text_keying(c.text, kc.wpm, c.o.rate, 0.0);
    } catch (const std::exception& e) { return no(e.what()); }
    if (!c.text.empty() && std::find(text_key.begin(), text_key.end(), uint8_t(1)) == text_key.end()) return no("nothing to send in that text");
    if (c.o.tx_ant < 1 || c.o.tx_ant > 3) return no("transmit antenna must be ANT1..ANT3");
    if (auto why = lines_ready(mhz); !why.empty()) return no(why);
    r.prep_written = prepare_cw(mhz - kCwOffsetHz / 1e6, c.o.tx_ant); r.prep_ms = 1000 * (steady() - t_call);   // CWU; the TX DDS 1 kHz below the dial, the tone 1 kHz above it: the carrier on the dial
    txo::ToneSource src(c.o.rate, 8); src.set_tap(iq_tap()); src.set_cap(std::min(dcap, drive * 1.05)); src.set_target(drive); src.set_mirror(c.o.mirror_q);
    src.set_correction(cal_.image_gain[size_t(band)], cal_.image_phase[size_t(band)]); src.set_live(size_t(c.o.rate * 0.05));
    // The generator: ~1 ms blocks, keeping only kLead of them queued ahead of the stream (the shorter, the sooner a paddle press is heard on the air).
    const size_t blk = std::max<size_t>(8, size_t(std::lround(c.o.rate / 1000))), lead = blk * 6;
    std::atomic<bool> stop{false}, go{false}, done{false}, stuck{false}; std::atomic<bool> text_done{c.text.empty()}, text_stopped{false};
    std::atomic<double> first_key_t{-1};
    std::thread gen([&] {
        std::vector<uint8_t> key(blk); std::vector<tx::cf> iq; std::vector<std::complex<float>> out; size_t text_pos = 0;
        const size_t hang = size_t(c.hang_s * c.o.rate), max_down = size_t(c.max_keydown_s * c.o.rate);
        size_t since_down = 0, down_run = 0; bool any = false;
        while (!stop) {
            if (src.live_queued() >= lead) { std::this_thread::sleep_for(std::chrono::microseconds(250)); continue; }
            if (!go) { std::fill(key.begin(), key.end(), 0); }                          // MOX not on yet: silence (the paddle presses wait in `keys`)
            else {
                uint8_t pad = keys.paddles() & 3;
                bool paddle_mode = text_done.load();
                if (!paddle_mode && pad) { text_done = true; text_stopped = true; paddle_mode = true; }   // touching the paddle stops the text
                for (size_t i = 0; i < blk; ++i) {
                    bool kd;
                    if (!paddle_mode) { kd = text_pos < text_key.size() && text_key[text_pos]; if (++text_pos >= text_key.size()) { text_done = true; paddle_mode = true; } }
                    else if (c.straight) kd = pad != 0;
                    else kd = keyer->step(pad & 1, pad & 2);
                    key[i] = kd;
                    if (kd) { since_down = 0; ++down_run; if (!any) { any = true; first_key_t = steady(); } } else { ++since_down; down_run = 0; }
                    if (down_run > max_down) stuck = true;
                }
                if (stuck) std::fill(key.begin(), key.end(), 0);
                if (text_done && (c.straight || keyer->idle()) && since_down >= hang && !pad) done = true;   // the break-in delay has passed with the key up
            }
            iq.clear(); shaper->process(key.data(), key.size(), iq);
            out.assign(iq.begin(), iq.end());
            size_t w = 0; while (w < out.size() && !stop) { w += src.push_live(out.data() + w, out.size() - w); if (w < out.size()) std::this_thread::sleep_for(std::chrono::microseconds(250)); }
            if (c.sidetone && go) { try { c.sidetone(key.data(), key.size(), c.o.rate); } catch (...) {} }
            if (done || stuck) break;
        }
    });
    struct Join { std::atomic<bool>& s; std::thread& t; ~Join() { s = true; if (t.joinable()) t.join(); } } join{stop, gen};
    txo::Stream st(pcm_(c.o.rate), src);
    for (int i = 0; i < 40 && src.live_queued() < lead / 2; ++i) clk_.sleep(0.002);
    if (st.failed()) return no("the I/Q stream failed to start");
    r.stream_ms = 1000 * (steady() - t_call);
    GateConfig gc; gc.max_key_s = c.max_over_s; gc.max_fwd_w = fwd_limit_w(power_w); gc.max_rev_w = std::max(2.0, 0.5 * power_w); gc.max_swr = 3.0;
    gc.grace_s = kOverGraceS; gc.hard_fwd_w = hard_fwd_limit_w(power_w);
    KeyHook kh(key_hook_, kCwOffsetHz);                                                     // the DDS 1 kHz below the dial for the over
    TxGate gate(fx_, gc, clk_); gate.arm(); std::string why;
    if (!gate.key("CW", gc.max_key_s, &why)) { r.unkey_failed = gate.unkey_failed(); note_stop(why); return no(why); }
    keyed_ = true; r.keyed = true; src.set_keyed(true); r.gate_ms = 1000 * (steady() - t_call);
    clk_.sleep(0.008);                                                                       // the T/R relays settle before the first element (no hot switching)
    go = true; const double t0 = clk_.now(); double last_trim = t0;
    while (gate.keyed()) {
        if (abort_) { gate.unkey("aborted"); break; }
        if (stuck) { char m[120]; std::snprintf(m, sizeof m, "key held down for %.0f s (stuck key?): time limit", c.max_keydown_s); gate.unkey(m); break; }
        if (done && src.live_queued() == 0) { clk_.sleep(std::min(0.2, st.latency_s() + 0.01)); gate.unkey("CW over finished"); break; }   // the last samples played out first
        if (st.failed()) { gate.unkey("the I/Q stream failed"); break; }
        txm::Reading rd;
        try { rd = txm::read(cal_.meter, band, int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), int(fx_.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev))); }
        catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); break; }
        r.max_fwd_w = std::max(r.max_fwd_w, rd.fwd_w); if (p) p({clk_.now() - t0, src.level(), rd});
        gate.report(rd); gate.tick(); if (!gate.keyed()) break;
        if (rd.fwd_w > 1.1 * power_w && clk_.now() - last_trim >= 0.2) { drive *= 0.9; src.set_target(drive); last_trim = clk_.now(); }   // ALC: only ever down
        clk_.sleep(0.02);
    }
    src.set_keyed(false); gate.ensure_unkeyed(2.0); keyed_ = false;
    r.stop = gate.last_unkey_reason(); r.unkey_failed = gate.unkey_failed(); r.seconds = clk_.now() - t0; r.drive = drive; r.underruns = src.live_underruns();
    if (r.unkey_failed || r.stop != "CW over finished") forget_prep();         // only a clean over leaves its set-up for the next one
    r.text_done = text_done && !text_stopped; r.text_stopped = text_stopped; r.key_delay_s = first_key_t >= 0 ? first_key_t - t_call : 0; r.queue_ms = 1000.0 * double(lead) / c.o.rate;
    note_stop(r.stop);
    char m[300]; std::snprintf(m, sizeof m, "CW: %s, %.1f s, max %.1f W (set %.0f W), first element %.0f ms after the key (set up %.0f, stream %.0f, MOX %.0f ms)", r.stop.c_str(), r.seconds, r.max_fwd_w, power_w,
                                1000 * r.key_delay_s, r.prep_ms, r.stream_ms, r.gate_ms); say(log, m);
    return r;
}
}  // namespace fireside::txc
