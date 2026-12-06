// firesidecal: the guided calibration of this radio (user 2026-11-29). Text questions first (what, which bands, which jack the DUMMY LOAD is on, the
// load's rating), a plan and a YES; then the receive checks on every band (the load's noise floor: a jack that hears an antenna is refused; the S-meter
// check with the internal generator), then the transmit steps into the load (drive at 5 / 20 / 50 W, the load SWR, or a meter re-reference / voltmeter
// check); then old against new and a YES before ~/.config/fireside/calibration/F5K_<serial>.txt is written (read-only, a dated copy of the old one kept
// in calibration/history/). The app only reads that file.
//
// The radio is run exactly as the app runs it: RadioSession (the reviewed start-up, tuning, preamp, RX antenna and transmit), one duplex FireWire stream
// for receive and transmit, TxControl for every carrier (the transmit gate and its limits). Ctrl-C unkeys at once. The radio goes back to standby at the end.
//
//   firesidecal [--fw /dev/fwN] [--backup TRX.bin] [--config DIR]
#include <atomic>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <csignal>
#include <poll.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <dirent.h>
#include <fstream>
#include <iostream>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include "fireside/calibration.h"
#include "fireside/calwizard.h"
#include "fireside/capture.h"
#include "fireside/cli.h"
#include "fireside/dsp.h"
#include "fireside/eeprom.h"
#include "fireside/fw_iso.h"
#include "fireside/rx_engine.h"
#include "fireside/rxant.h"
#include "fireside/session.h"
#include "fireside/siggen.h"
#include "fireside/tx_control.h"

using namespace fireside;

namespace {
std::atomic<bool> g_stop{false};
extern "C" void on_sigint(int) { g_stop.store(true); }

void say(const std::string& s) { std::printf("%s\n", s.c_str()); std::fflush(stdout); }
void sleep_s(double s) { std::this_thread::sleep_for(std::chrono::duration<double>(s)); }
std::string home() { const char* h = std::getenv("HOME"); return h ? h : "."; }
std::string read_text(const std::string& p) { std::ifstream in(p); if (!in) return {}; std::stringstream ss; ss << in.rdbuf(); return ss.str(); }
std::vector<uint8_t> read_bytes(const std::string& p) { std::ifstream in(p, std::ios::binary); if (!in) throw std::runtime_error("cannot read " + p); return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}; }
std::string utc_now() { const std::time_t t = std::time(nullptr); std::tm g{}; gmtime_r(&t, &g); char b[32]; std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &g); return b; }
bool file_exists(const std::string& p) { struct stat st{}; return ::stat(p.c_str(), &st) == 0; }
void mkdirs(const std::string& p) { std::string cur; for (size_t i = 0; i <= p.size(); ++i) { if (i == p.size() || p[i] == '/') { if (!cur.empty()) ::mkdir(cur.c_str(), 0755); } if (i < p.size()) cur += p[i]; } }

// Written whole or not at all: a temporary file, made read-only, renamed over the old one.
bool write_readonly(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".tmp";
    ::unlink(tmp.c_str());
    { std::ofstream o(tmp); if (!o) return false; o << text; o.flush(); if (!o) return false; }
    ::chmod(tmp.c_str(), 0444);
    return ::rename(tmp.c_str(), path.c_str()) == 0;
}

bool app_running() {                                                     // the Fireside app holds the radio: never both
    DIR* d = ::opendir("/proc"); if (!d) return false; bool found = false;
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        std::ifstream c(std::string("/proc/") + e->d_name + "/comm"); std::string name; std::getline(c, name);
        if (name == "fireside") { found = true; break; }
    }
    ::closedir(d); return found;
}

std::string newest_backup() {
    const std::string dir = home() + "/.local/share/fireside/backups"; DIR* d = ::opendir(dir.c_str()); if (!d) return {};
    std::string best; time_t best_t = 0;
    while (dirent* e = ::readdir(d)) {
        const std::string n = e->d_name; if (n.rfind("F5K_", 0) != 0 || n.size() < 8 || n.substr(n.size() - 8) != "_trx.bin") continue;
        struct stat st{}; if (::stat((dir + "/" + n).c_str(), &st) == 0 && st.st_mtime >= best_t) { best_t = st.st_mtime; best = dir + "/" + n; }
    }
    ::closedir(d); return best;
}

std::string find_radio_node() {                                         // the first /dev/fwN that is not this PC's own controller
    auto env = real_env();
    for (int i = 0; i < 16; ++i) {
        const std::string p = "/dev/fw" + std::to_string(i); if (!file_exists(p)) continue;
        try { auto h = env.open_bus(p); if (h && !h->is_local()) return p; } catch (...) {}
    }
    return {};
}

struct StdIo : cal::Io {
    void say(const std::string& l) override { ::say(l); }
    std::string ask(const std::string& prompt) override {
        std::printf("%s", prompt.c_str()); std::fflush(stdout);
        for (;;) {                                                              // polled, so Ctrl-C at a question stops at once (no Enter needed)
            if (g_stop.load()) { std::printf("\n"); return ""; }
            pollfd p{0, POLLIN, 0}; const int r = ::poll(&p, 1, 100);
            if (r > 0) { std::string line; if (!std::getline(std::cin, line)) { std::printf("\n"); return ""; } return line; }
            if (r < 0 && errno != EINTR) { std::printf("\n"); return ""; }
        }
    }
};

class RealRadio : public cal::Radio {
public:
    RealRadio(std::string node, std::vector<uint8_t> backup, std::string serial, cal::Calibration current)
        : session_(real_env().open_bus, [](double s) { sleep_s(s); }), node_(std::move(node)), backup_(std::move(backup)), serial_(std::move(serial)), cur_(std::move(current)) {
        rxcal_ = rx_level_cal(decode_eeprom(backup_, "TRX"));
    }
    ~RealRadio() override { finish(); }
    std::string serial() override { return serial_; }

    bool begin_receive(int ant, std::string* why) override {
        try {
            ant_ = ant;
            say("Starting the radio (receive antenna ANT" + std::to_string(ant) + ") ...");
            SessionOptions so; so.path = node_; so.allow_write = true; session_.connect(so);
            session_.start(7.030, "ANT" + std::to_string(ant), [](const std::string& m) { (void)m; });
            started_ = true; sleep_s(1.5); session_.reassert_rx_antenna();
            FwIsoOptions fo; fo.duplex = true;                                       // one stream: receive now, transmit later (as the app)
            eng_.set_source(std::make_unique<PcmIqSource>(open_fw_iso_pcm(48000, fo), 0, 1, 1024));
            RxOptions ro; ro.rc.sample_rate = 48000; ro.rc.if_offset_hz = session_.if_offset_hz(); ro.rc.mirror = true;
            ro.dc.mode = dsp::Mode::USB; ro.dc.input_rate = 48000; ro.dc.audio_rate = 48000; { const auto pb = dsp::passband_for(dsp::Mode::USB, 2400); ro.dc.lo_hz = pb.first; ro.dc.hi_hz = pb.second; }
            eng_.configure(ro); eng_.start(); rx_running_ = true;
            say("Reading the EEPROM to check it against the backup (read-only, about 16 s) ...");
            tx_ = session_.transmit([](double rate) -> std::unique_ptr<IPcmOut> {
                double r = 0; if (fw_iso_duplex_running(&r) && r == rate) return open_fw_iso_out();
                throw std::runtime_error("the duplex stream is not running at " + std::to_string(int(rate)) + " Hz"); });
            if (!tx_) { if (why) *why = "the radio did not start"; return false; }
            tx_->arm_from_radio(backup_, [](const std::string& m) { if (m.find("armed") != std::string::npos) say("  " + m); });
            watch_ = std::thread([this] { while (!done_) { if (g_stop.load() && tx_) tx_->abort(); sleep_s(0.05); } });   // Ctrl-C: the carrier off at once
            session_.set_preamp(false);
            return true;
        } catch (const std::exception& e) { if (why) *why = e.what(); return false; }
    }

    cal::NoiseReading noise(int band, double mhz) override {
        cal::NoiseReading r;
        const double off = meter_offset(band), pre = preamp_offset(band);
        if (!std::isfinite(off)) { r.why = "no S-meter calibration to turn dBFS into dBm"; return r; }
        tune(mhz); session_.set_preamp(false); sleep_s(1.5);
        const double a = mean_dbfs(20); session_.set_preamp(true); sleep_s(1.0);
        const double b = mean_dbfs(20); session_.set_preamp(false);
        if (!std::isfinite(a) || !std::isfinite(b)) { r.why = "no receive level"; return r; }
        r.ok = true; r.dbm = a + off; r.dbm_pre = b + off + (std::isfinite(pre) ? pre : 0.0); return r;
    }
    cal::GenReading smeter(int band, double mhz) override {
        (void)band; cal::GenReading g; tune(mhz); sleep_s(0.8);
        auto read = [this] { const auto s = eng_.status(); return std::pair<double, double>{s.signal_dbfs, s.peak_hz}; };
        auto pre = [this](bool on) { const auto r = session_.set_preamp(on); return r == PreampResult::Sent || r == PreampResult::Unchanged; };
        const auto r = tx_->sig_gen_check(mhz, 1000.0, read, pre, false, [](const std::string& m) { (void)m; });
        if (!r.restore_error.empty()) say("!!! The generator may still be on (" + r.restore_error + "): stop, then power the radio off and on.");
        if (!r.ok) { g.why = r.why; return g; }
        g.ok = true; g.meter_db = siggen::kLevelDbm - r.on_dbfs; g.preamp_db = r.preamp_measured ? -(r.preamp_dbfs - r.on_dbfs) : std::nan(""); return g;
    }
    void end_receive() override {}                                              // the stream stays: transmit uses it

    bool begin_transmit(int ant, std::string* why) override {
        if (!tx_ || !tx_->armed()) { if (why) *why = "transmit is not armed"; return false; }
        o_.rate = 48000; o_.tx_ant = ant; o_.calibration = true;
        if (!tx_->set_atu_relays(0, 0, true, [](const std::string& m) { say("  " + m); })) say("  The ATU did not confirm straight through: the gate's SWR limit still checks the match.");
        return true;
    }
    void use_band(int band, const cal::Band& b) override {
        tx_->set_drive(band, b.drive); auto sc = tx_->meter_scale(); sc[size_t(band)] = b.meter; tx_->set_meter_scale(sc);
    }
    cal::DriveReading drive(int band, double mhz, double target_w) override {
        (void)band; cal::DriveReading d; tune(mhz);
        const auto r = tx_->ramp(mhz, target_w, o_, {}, [](const std::string& m) { if (m.rfind("ramp trace", 0) == 0) say("  " + m); }, 2.0);
        d.unkey_failed = r.unkey_failed; d.why = r.stop;
        if (!r.reached) return d;
        d.ok = r.hold_k > 1000; d.k = r.hold_k; d.w = r.hold_fwd_w; d.swr = r.hold_swr; if (!d.ok) d.why = "no steady reading at the target";
        return d;
    }
    cal::CarrierReading carrier(int band, double mhz, double watts, double seconds, bool bare) override {
        (void)band; (void)bare; cal::CarrierReading c; tune(mhz);
        const auto r = tx_->bridge_burst(mhz, watts, seconds, 3.0, o_);
        c.unkey_failed = r.unkey_failed; c.why = r.why_not.empty() ? r.stop : r.why_not;
        c.ok = r.ok; c.fwd_w = r.fwd_w; c.raw_fwd_w = r.raw_fwd_w; c.swr = r.swr; return c;
    }
    void end_transmit() override {}
    bool stop_requested() override { return g_stop.load(); }

    void finish() {
        done_ = true; if (watch_.joinable()) watch_.join();
        if (rx_running_) { eng_.stop(); rx_running_ = false; }
        if (started_) { started_ = false; try { session_.shutdown([](const std::string& m) { (void)m; }); say("Radio back in standby."); } catch (const std::exception& e) { say(std::string("!!! shutdown: ") + e.what()); } }
    }

private:
    void tune(double mhz) { session_.tune(mhz * 1e6); for (int i = 0; i < 20; ++i) { session_.pump(); sleep_s(0.05); } }
    double mean_dbfs(int n) {
        double p = 0; int k = 0;
        for (int i = 0; i < n; ++i) { sleep_s(0.1); const double d = eng_.status().signal_dbfs; if (d > -199) { p += std::pow(10.0, d / 10); ++k; } }
        return k ? 10 * std::log10(p / k) : std::nan("");
    }
    double meter_offset(int band) const {                                       // dBm = dBFS + this (as the app's S-meter: the generator check, else the factory table)
        const auto& b = cur_.bands[size_t(band)];
        if (std::isfinite(b.smeter_db)) return b.smeter_db;
        return rxcal_.valid ? rxcal_.meter[size_t(band)] + 36.123599479677736 : std::nan("");
    }
    double preamp_offset(int band) const {
        const auto& b = cur_.bands[size_t(band)];
        if (std::isfinite(b.preamp_db)) return b.preamp_db;
        return rxcal_.valid ? rxcal_.preamp[size_t(band)] : std::nan("");
    }
    RadioSession session_; std::string node_; std::vector<uint8_t> backup_; std::string serial_; cal::Calibration cur_; RxLevelCal rxcal_;
    RxEngine eng_; std::shared_ptr<txc::TxControl> tx_; txc::Options o_; std::thread watch_; std::atomic<bool> done_{false};
    bool started_ = false, rx_running_ = false; int ant_ = 0;
};
}  // namespace

int main(int argc, char** argv) {
    std::string node, backup, cfg = home() + "/.config/fireside";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i]; auto next = [&] { if (i + 1 >= argc) { std::fprintf(stderr, "missing value after %s\n", a.c_str()); std::exit(2); } return std::string(argv[++i]); };
        if (a == "--fw") node = next(); else if (a == "--backup") backup = next(); else if (a == "--config") cfg = next();
        else { std::fprintf(stderr, "usage: firesidecal [--fw /dev/fwN] [--backup TRX.bin] [--config DIR]\n"); return 2; }
    }
    std::signal(SIGINT, on_sigint);
    if (app_running()) { say("The Fireside app is running: close it first (it holds the radio)."); return 1; }
    if (backup.empty()) backup = newest_backup();
    if (backup.empty()) { say("No EEPROM backup found (~/.local/share/fireside/backups). Start the app once with the radio and let it save one."); return 1; }
    std::vector<uint8_t> img; try { img = read_bytes(backup); } catch (const std::exception& e) { say(e.what()); return 1; }
    const auto dec = decode_eeprom(img, "TRX");
    if (!dec.header_valid || dec.header.serial.empty()) { say("The backup " + backup + " has no readable serial number."); return 1; }
    const std::string serial = dec.header.serial;
    const std::string dir = cfg + "/calibration", path = dir + "/" + cal::file_name(serial);
    mkdirs(dir + "/history");

    cal::Calibration current;
    if (file_exists(path)) current = cal::parse(read_text(path));
    else {
        current = cal::import_legacy(serial, read_text(cfg + "/tx-drive.txt"), read_text(cfg + "/meter-scale.txt"), read_text(cfg + "/loadcal.conf"), read_text(cfg + "/smeter.conf"));
        bool any = false; for (const auto& b : current.bands) if (!b.drive.empty() || b.meter.scale > 0 || b.load_swr > 0) any = true;
        if (any) {
            say("No calibration file yet. Found the app's earlier separate files (drive levels, meter correction, load SWR, S-meter checks):");
            for (int b = 0; b < txm::kBands; ++b) say("  " + std::string(txm::band_name(b)) + "  " + cal::describe(current.bands[size_t(b)]));
            StdIo io; const std::string a = io.ask("Import them as this radio's calibration now? Type YES to import: ");
            if (a == "YES" || a == "yes") { current.written_utc = utc_now();
                if (write_readonly(path, cal::to_text(current))) say("Imported: " + path); else { say("Could not write " + path); return 1; } }
            else { say("Not imported."); current = cal::Calibration{}; current.serial = serial; }
        } else current.serial = serial;
    }
    if (node.empty()) node = find_radio_node();
    if (node.empty()) { say("No radio found on FireWire (/dev/fwN). Is it powered and connected?"); return 1; }

    StdIo io; cal::Outcome out;
    {
        RealRadio radio(node, img, serial, current);
        try { out = cal::run(io, radio, current, utc_now()); }
        catch (const std::exception& e) { say(std::string("Stopped: ") + e.what() + ". Nothing written."); out.write = false; }
        radio.finish();
    }
    if (out.unkey_failed) return 3;
    if (!out.write) return out.aborted ? 1 : 0;
    if (file_exists(path)) {
        std::string stamp = utc_now(); for (auto& ch : stamp) if (ch == ':') ch = '-';
        const std::string hist = dir + "/history/" + cal::file_name(serial).substr(0, cal::file_name(serial).size() - 4) + "_" + stamp + ".txt";
        if (!write_readonly(hist, read_text(path))) { say("Could not keep a copy of the old calibration: nothing written."); return 1; }
        say("The old calibration is kept in " + hist);
    }
    if (!write_readonly(path, cal::to_text(out.cal))) { say("Could not write " + path + ": nothing changed."); return 1; }
    say("Written: " + path + " (read-only). The app uses it from its next start.");
    return 0;
}
