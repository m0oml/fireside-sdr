// firesidekey: the supervised stage 3 transmit tests (analysis/transmit-stage2.md section 7). Every command is one step, run on purpose by the user.
//   firesidekey --fw /dev/fw1 --backup F.bin atu-report                   no RF: ask the tuner for its relays
//   firesidekey --fw /dev/fw1 --backup F.bin atu-relays IND CAP HIZ        no RF: set the tuner's relays directly, read them back
//   firesidekey --fw /dev/fw1 --backup F.bin bias                         no RF: radio start-up, PA bias pots from the EEPROM, shutdown
//   firesidekey --fw /dev/fw1 --backup F.bin key-silent --freq MHZ [--seconds S] [--rate 48000|96000|192000] [--alsa hw:CARD=MyProduct,DEV=0]
//        (--rate: what snd-dice offers now: /proc/asound/cardN/firewire/formation)
//        start-up, bias, carrier null, TX on ANT1 at MHZ (USB), I/Q stream of ZEROS on ch0/1, key for S s (<= 3) through the TxGate reading
//        the PA meter every 50 ms (unkeys above 5 W or on any error), unkey, shutdown. Expect ~0 W: anything else means carrier leakage or a fault.
//   firesidekey --fw /dev/fw1 --backup F.bin ramp --freq MHZ --confirm-clear [--target W] [--tone HZ] [--no-mirror-q (re-test only: mirrored is right)] [--rate HZ]
//        THE FIRST RF: as key-silent, then a single tone (USB, `tone` Hz above the TX DDS) starting at 1/10 of the EEPROM's 1 W drive, +2 dB every 200 ms,
//        PA meter read every 50 ms. Holds 0.5 s at the target and unkeys. Aborts (unkey at once) on: under 5 mW once the drive reaches the table's 1 W point,
//        SWR > 3 (above 0.5 W), forward power > 1.5 x target, a meter error, the 6 s gate deadline. Output clamped to the EEPROM table's 100 W drive (measured ~10-15 W on 20 m) whatever happens.
//        --confirm-clear is required: listen to the frequency first. --hold S (<= 10) keeps a steady tone at the target, e.g. to find it on another receiver.
//   firesidekey --fw /dev/fw1 --backup F.bin tune --freq MHZ --confirm-clear [--power W] [--swr X] [--k W_PER_DRIVE2] [--memory FILE]
//        ATU full tune from our app (PowerSDR's sequence): tuner init, TX mode CWU, key, carrier at the drive for --power (<= 15 W, as PowerSDR) from the MEASURED
//        calibration (~/.config/fireside/tx-drive.txt, written by `ramp` and the GUI's Measure drive; or --k), SWR threshold + full tune,
//        poll tuner and PA meter, unkey. The gate: 15 s, forward reading <= 30 W, reflected <= 20 W (fixed: the readings swing while the tuner searches); SWR is NOT a stop while the tuner searches (as PowerSDR:
//        atu_tuning skips its SWR protection), which is why the power is limited to 15 W (PowerSDR tunes at 15 W). On a pass the band's relays go to --memory
//        (default ~/.config/fireside/atu-memory.txt).
//   firesidekey --fw /dev/fw1 --backup F.bin bridge-null --load-connected [--ant N (1..3, default 1)] [--freq MHZ (default 28.1)] [--power W (default 50, <= 50)]
//        [--seconds S (burst, default 3, <= 4)] [--max-swr X (default 3.0, 1.5..4)]
//        PA bridge null (FLEX-5000 BITE "Null Bridge"): with a 50 ohm load (or a 20 dB+ power attenuator) on the jack, each Enter keys ONE short carrier and prints
//        the reflected detector in mV (target < 10 mV, > 50 mV a problem) against the last and the best burst. Turn trimmer C45 on the PA board (beside T5, near
//        PA OUT) only with the carrier OFF, tool removed before the next Enter. q + Enter (or Ctrl-D) ends. Needs the band's measured drive (tx-drive.txt).
//        --hold S: one steady carrier of S s (<= 20) per Enter, the reflected mV printed twice a second, C45 turned while keyed (factory method).
//        --bare-meter: the gate uses the factory meter table without meter-scale (after C45 moves, the old correction reads high and trips the
//        gate); the drive level, so the real power, is unchanged.
//        Meant to be run over SSH from a phone at the radio. A 10 m reading of SWR ~3 on a good load is what this fixes: --max-swr 4 if the gate trips at first.
// Before any write the EEPROM is read and must equal --backup byte for byte (the calibration the steps use is the radio's own).
// The gate's limits for these tests: 3 s, 5 W. Never more.
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <poll.h>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <dirent.h>
#include <fstream>
#include <unistd.h>
#include <vector>
#include <array>
#include <thread>
#include "fireside/calibration.h"
#include "fireside/atu.h"
#include "fireside/atu_memory.h"
#include <cstdlib>
#include <ctime>
#include <sys/stat.h>
#include "fireside/cli.h"
#include "fireside/eeprom.h"
#include "fireside/pal.h"
#include "fireside/startup.h"
#include "fireside/tuning.h"
#include "fireside/tx_gate.h"
#include "fireside/tx_out.h"
#include "fireside/tx_control.h"
#include "fireside/tx_setup.h"
#include "fireside/fw_iso.h"
#include "fireside/codec.h"

using namespace fireside;
namespace {
void usage() { std::fputs("usage: firesidekey --fw /dev/fwN --backup TRX.bin (key-test [--seconds S] (no RF, read-only: the KEY jack and PTT) | mic-test [--freq MHZ] [--seconds S] (no RF: mic level + PTT) | atu-report | atu-relays IND CAP HIZ | bias | key-silent --freq MHZ [--seconds S] [--rate HZ] [--alsa DEV] |\n              ramp --freq MHZ --confirm-clear [--target W (<= 5, default 2)] [--hold S (<= 10, default 0.5)] [--tone HZ (default 1000)] [--no-mirror-q (re-test only: mirrored is right)] [--rate HZ] [--alsa DEV] |\n"
               "              meter-hold --load-connected --freq MHZ [--ant N] [--power W (5, <= 30)] [--seconds S (12, <= 15)] (a steady carrier by the pre-change drive level; ours vs the tuner) |\n"
               "              meter-ref --load-connected [--ant N] [--power W (20)] [--seconds S (3)] [BAND ...] (the forward meter per band after a bridge null: meter-scale.txt) |\n"
               "              bridge-null --load-connected [--ant N] [--freq MHZ (28.1)] [--power W (50)] [--bare-meter] [--hold S (<= 20: one steady carrier per Enter, live mV)] [--seconds S (3)] [--max-swr X (3.0)] [--rate HZ] [--alsa DEV])\n", stderr); }
void say(const std::string& s) { std::printf("%s\n", s.c_str()); std::fflush(stdout); }
std::vector<uint8_t> read_file(const std::string& p) { std::ifstream in(p, std::ios::binary); if (!in) throw std::runtime_error("cannot read " + p); return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}; }
void sleep_s(double s) { std::this_thread::sleep_for(std::chrono::duration<double>(s)); }
// Ctrl-C (2026-12-04: it used to kill the program and skip the shutdown, leaving the radio out of standby with PA bias on): the handler only sets a
// flag; a watcher thread aborts the transmit controller in use at once (the carrier off), the loops end, and the normal way out runs the shutdown.
std::atomic<bool> g_stop{false};
std::atomic<txc::TxControl*> g_tx{nullptr};
extern "C" void on_sigint(int) { g_stop.store(true); }
struct TxReg { explicit TxReg(txc::TxControl& t) { g_tx.store(&t); } ~TxReg() { g_tx.store(nullptr); } };
struct StopWatch {
    std::atomic<bool> done{false}; std::thread t;
    StopWatch() : t([this] { bool told = false; while (!done.load()) { if (g_stop.load()) { if (auto* x = g_tx.load()) x->abort(); if (!told) { std::fprintf(stderr, "\nCtrl-C: carrier off, putting the radio back in standby ...\n"); told = true; } } sleep_s(0.05); } }) {}
    ~StopWatch() { done.store(true); t.join(); }
};
// Another Fireside program on the radio (2026-12-04: firesidekey started while the app was operating; both used the mailbox, the app read garbage,
// saw phantom PTT presses and impossible meter readings). Any process named fireside* other than this one: never both on the radio.
std::string other_fireside() {
    DIR* d = ::opendir("/proc"); if (!d) return {}; std::string found; const std::string self = std::to_string(::getpid());
    while (dirent* e = ::readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9' || self == e->d_name) continue;
        std::ifstream c(std::string("/proc/") + e->d_name + "/comm"); std::string name; std::getline(c, name);
        if (name.rfind("fireside", 0) == 0) { found = name + " (pid " + e->d_name + ")"; break; }
    }
    ::closedir(d); return found;
}
// One line from the keyboard; false at the end of input or on Ctrl-C (polled, so Ctrl-C does not wait for Enter).
bool read_line(std::string& out) {
    for (;;) {
        if (g_stop.load()) return false;
        pollfd p{0, POLLIN, 0}; const int r = ::poll(&p, 1, 100);
        if (r > 0) return bool(std::getline(std::cin, out));
        if (r < 0 && errno != EINTR) return false;
    }
}
// This radio's calibration file (firesidecal) when there is one; otherwise the older separate files. Returns what was used.
std::string load_calibration(txc::TxControl& tx, const std::string& cfg, const std::vector<uint8_t>& img) {
    const auto d = decode_eeprom(img, "TRX");
    if (d.header_valid && !d.header.serial.empty()) {
        const std::string p = cfg + "/calibration/" + cal::file_name(d.header.serial); std::ifstream in(p);
        if (in) { std::string t((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); tx.set_calibration(cal::parse(t)); return p; }
    }
    { std::ifstream in(cfg + "/tx-drive.txt"); std::string t; if (in) t.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.set_all_k(txc::parse_drive_text(t)); }
    { std::ifstream in(cfg + "/meter-scale.txt"); std::string t; if (in) { t.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.set_meter_scale(txm::parse_scale_text(t)); } }
    return cfg + "/tx-drive.txt (older files: run firesidecal to make this radio's calibration file)";
}
// Once start-up has run, the reviewed shutdown (MOX 0, standby, PA bias off) runs on every way out, errors included.
struct ShutdownGuard { Flex& fx; bool armed = false; ~ShutdownGuard() { if (armed) { try { run_steps(fx, shutdown_steps(), say); say("radio back in standby"); } catch (const std::exception& e) { std::fprintf(stderr, "SHUTDOWN FAILED: %s\n", e.what()); } } } };
void print_status(const atu::Status& s) {
    auto o = [](const std::optional<int>& v) { return v ? std::to_string(*v) : std::string("?"); };
    say("tuner: ind " + o(s.ind) + " cap " + o(s.cap) + " hiz " + o(s.hiz) + " antenna " + o(s.antenna));
}
}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_sigint); StopWatch stop_watch;
    std::string fw, backup, cmd, alsa = "hw:CARD=MyProduct,DEV=0"; double freq = 0, seconds = 1.0, rate = 48000, target_w = 2.0, tone_hz = 1000, hold_s = 0.5, tune_w = 3.0, threshold = 1.5, kcal = 0; std::string memfile; bool confirm = false, mirror_q = true, reset_relays = false, load_ok = false, bare_meter = false, null_hold = false, power_set = false, seconds_set = false; int tx_ant = 1; double bn_power = 50, bn_seconds = 3, bn_swr = 3.0; std::vector<std::string> rest;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i]; auto next = [&] { if (i + 1 >= argc) throw std::invalid_argument("missing value after " + a); return std::string(argv[++i]); };
        try {
            if (a == "--fw") fw = next(); else if (a == "--backup") backup = next(); else if (a == "--alsa") alsa = next();
            else if (a == "--freq") freq = std::stod(next()); else if (a == "--rate") rate = std::stod(next()); else if (a == "--target") target_w = std::stod(next()); else if (a == "--tone") tone_hz = std::stod(next()); else if (a == "--hold") hold_s = std::stod(next());
            else if (a == "--power") { tune_w = std::stod(next()); power_set = true; } else if (a == "--swr") threshold = std::stod(next()); else if (a == "--k") kcal = std::stod(next());
            else if (a == "--memory") memfile = next();
            else if (a == "--load-connected") load_ok = true; else if (a == "--bare-meter") bare_meter = true; else if (a == "--hold") { null_hold = true; seconds = std::stod(next()); seconds_set = true; } else if (a == "--ant") tx_ant = std::stoi(next()); else if (a == "--max-swr") bn_swr = std::stod(next());
            else if (a == "--confirm-clear") confirm = true; else if (a == "--reset-relays") reset_relays = true; else if (a == "--mirror-q") mirror_q = true; else if (a == "--no-mirror-q") mirror_q = false; else if (a == "--seconds") { seconds = std::stod(next()); seconds_set = true; }
            else if (cmd.empty()) cmd = a; else rest.push_back(a);
        } catch (const std::exception& e) { std::fprintf(stderr, "%s\n", e.what()); usage(); return 2; }
    }
    if (fw.empty() || backup.empty() || cmd.empty()) { usage(); return 2; }
    if (const auto other = other_fireside(); !other.empty()) { std::fprintf(stderr, "%s is running and holds the radio: close it first. Nothing was sent.\n", other.c_str()); return 1; }
    try {
        const auto want = read_file(backup);
        auto env = real_env(); auto h = env.open_bus(fw);
        if (h->is_local()) throw std::runtime_error(fw + " is the local controller");
        auto pr = probe_order(h->bus()); if (!pr.order) throw std::runtime_error("mailbox byte order not proven; nothing written");
        PalMailbox mb(h->bus(), *pr.order);
        if (!mb.verify(10.0)) throw std::runtime_error("firmware revision implausible; nothing written");
        Safety sf; sf.allow_write = true; Flex fx(mb, sf);

        if (cmd == "key-test") {                                      // NO RF, nothing written: the KEY jack and PTT as the EVENT register and READ_PTT report them
            say("key-test (read-only, nothing is written): press the paddles / key and the PTT. EVENT = the register the app reads for CW; READ_PTT = the command.");
            const auto t0 = std::chrono::steady_clock::now(); uint32_t le = 0xFFFFFFFF, lp = 0xFFFFFFFF; double ev_s = 0, pt_s = 0; long ne = 0, np = 0, ev_fail = 0;
            auto el = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
            while (el() < (seconds > 1 ? seconds : 30) && !g_stop.load()) {
                double a = el(); uint32_t e = 0; bool eok = true; try { e = mb.read_event().raw & 0xF; } catch (...) { eok = false; ++ev_fail; } ev_s += el() - a; ++ne;
                if (eok && e != le) { char m[96]; std::snprintf(m, sizeof m, "%8.3f s  EVENT    %X  dot %d dash %d rca_ptt %d mic_ptt %d", el(), e, e & 1, (e >> 1) & 1, (e >> 2) & 1, (e >> 3) & 1); say(m); le = e; }
                if (ne % 10 == 0) { a = el(); const uint32_t p = uint32_t(fx.get("RDAL_OP_READ_PTT", 0)) & 0xF; pt_s += el() - a; ++np;
                    if (p != lp) { char m[96]; std::snprintf(m, sizeof m, "%8.3f s  READ_PTT %X  dot %d dash %d rca_ptt %d mic_ptt %d", el(), p, p & 1, (p >> 1) & 1, (p >> 2) & 1, (p >> 3) & 1); say(m); lp = p; } }
                sleep_s(0.002);
            }
            char m[160]; std::snprintf(m, sizeof m, "EVENT: %ld reads, %.2f ms each (%ld failed); READ_PTT: %ld reads, %.2f ms each", ne, ne ? 1000 * ev_s / double(ne) : 0.0, ev_fail, np, np ? 1000 * pt_s / double(np) : 0.0); say(m);
            return 0;
        }
        say("reading the EEPROM (read-only) and comparing with " + backup + " ...");
        const auto img = read_image(fx, "TRX", kTrxLen);               // one pass is enough: any misread byte fails the comparison with the backup below
        if (img != want) throw std::runtime_error("the radio's EEPROM differs from the backup: refusing (run eeprom-dump and compare first)");
        const auto cal = txs::from_image(img); if (!cal.valid) throw std::runtime_error("transmit calibration: " + cal.problem);
        say("EEPROM identical to the backup; PA bias from row 0, " + std::to_string(cal.carrier.size()) + " carrier-null entries");

        if (cmd == "atu-report" || cmd == "atu-relays") {
            atu::Atu a(fx); a.drain();
            if (cmd == "atu-report") {                                 // no RF: relays, antenna and the tuner's firmware version (reports only)
                a.request_update(); print_status(a.status());
                a.send(atu::VERSION); for (int i = 0; i < 20 && !a.status().version; ++i) a.poll(100);
                char b[64]; std::snprintf(b, sizeof b, "tuner firmware version: %s", a.status().version ? std::to_string(*a.status().version).substr(0, 4).c_str() : "no answer"); say(b);
                return 0; }
            if (rest.size() != 3) { usage(); return 2; }
            const int ind = std::stoi(rest[0]), cap = std::stoi(rest[1]); const bool hiz = std::stoi(rest[2]) != 0;
            a.request_update(); say("before:"); print_status(a.status());
            const auto& b = a.status();
            if (b.ind && b.cap && b.hiz && *b.ind == ind && *b.cap == cap && (*b.hiz != 0) == hiz) { say("already set: nothing sent"); return 0; }
            bool ok = a.set_relays(ind, cap, hiz);
            if (!ok && !a.status().ind) { say("no report yet: asking again"); a.request_update(); const auto& t = a.status();
                ok = t.ind && t.cap && t.hiz && *t.ind == ind && *t.cap == cap && (*t.hiz != 0) == hiz; }
            say("after:"); print_status(a.status());
            say(ok ? "OK: the tuner reports the requested relays" : "MISMATCH: the tuner does not report what was set (the direct-set encoding needs another look)");
            return ok ? 0 : 1;
        }
        ShutdownGuard down{fx};
        if (cmd == "mic-test") {                                      // NO RF: the mic input level and the PTT bits (analysis/voice-tx.md stage A)
            run_startup(fx, freq > 0 ? freq : 7.1, "ANT1", say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            auto rd = [&](uint32_t reg) { return uint32_t(codec::read_reg(fx, reg)); };
            std::string regs; for (uint32_t r : {0x07u, 0x0Au, 0x0Bu, 0x0Cu, 0x0Du, 0x0Eu, 0x0Fu, 0x13u, 0x14u, 0x15u, 0x16u, 0x1Bu}) { char b[24]; std::snprintf(b, sizeof b, " %02X=%02X", r, rd(r)); regs += b; }
            say("codec registers (read):" + regs);
            const uint32_t orig = rd(codec::kMicGainReg);
            struct MicRestore { Flex& fx; uint32_t v; ~MicRestore() { try { codec::set_mic_gain_reg(fx, uint8_t((v == 0 || v >= 0x80) ? v : 0x80)); say("mic gain register put back"); } catch (...) {} } } restore{fx, orig};
            codec::set_mic_gain_db(fx, 0);                             // 0 dB, PowerSDR's FLEX-5000 default (the one reviewed codec write: core/src/codec.cpp)
            say("mic gain 0x16: " + std::to_string(orig) + " -> 0 (0 dB). Speak into the mic, press its PTT. Nothing transmits.");
            FwIsoOptions fo; fo.duplex = true; auto pcm = open_fw_iso_pcm(96000, fo);
            const int ch = pcm->channels(); std::vector<int32_t> buf(size_t(ch) * 4096); std::vector<double> sq(size_t(ch), 0.0); size_t n = 0;
            const auto t0 = std::chrono::steady_clock::now(); auto next = t0 + std::chrono::milliseconds(500);
            uint32_t last_ptt = 0xFFFFFFFF;
            while (std::chrono::steady_clock::now() - t0 < std::chrono::duration<double>(seconds > 1 ? seconds : 20) && !g_stop.load()) {
                const size_t got = pcm->read(buf.data(), 4096, 0.1);
                for (size_t f = 0; f < got; ++f) for (int c = 0; c < ch; ++c) { const double v = buf[f * size_t(ch) + size_t(c)] / 2147483648.0; sq[size_t(c)] += v * v; }
                n += got;
                if (std::chrono::steady_clock::now() >= next) {
                    const uint32_t ptt = uint32_t(fx.get("RDAL_OP_READ_PTT", 0)) & 0xF;
                    std::string line = "levels dBFS:"; for (int c = 2; c < ch; ++c) { char b[24]; std::snprintf(b, sizeof b, "  ch%d %6.1f", c, n ? 10 * std::log10(sq[size_t(c)] / double(n) + 1e-20) : -200.0); line += b; }
                    char p[64]; std::snprintf(p, sizeof p, "   PTT bits %X%s", ptt, (ptt & 8) ? " (MIC PTT)" : (ptt & 4) ? " (RCA PTT)" : ""); line += p;
                    say(line); if (ptt != last_ptt) last_ptt = ptt;
                    std::fill(sq.begin(), sq.end(), 0.0); n = 0; next += std::chrono::milliseconds(500);
                }
            }
            pcm.reset(); return 0;                                    // stream closed; the mic register and the shutdown follow (destructors)
        }
        if (cmd == "bias") {
            run_startup(fx, 14.336, "ANT1", say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txs::write_bias(fx, cal, say);
            uint32_t rb = fx.get("RDAL_OP_PA_POT_GET_RDAC"); char m[64]; std::snprintf(m, sizeof m, "PA_POT_GET_RDAC (read-only) -> 0x%08X", rb); say(m);
            say("done: bias written"); return 0;
        }
        if (cmd == "key-silent") {
            const int band = txm::band_of(freq * 1e6);
            if (band < 0) throw std::invalid_argument("--freq must be inside an amateur band");
            if (!(seconds > 0) || seconds > 3) throw std::invalid_argument("--seconds must be 0..3");
            run_startup(fx, freq, "ANT1", say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txs::write_bias(fx, cal, say);
            fx.set("RDAL_OP_SET_TX_ANT", 1, 0);
            fx.set("RDAL_OP_SET_TX_DSP_MODE", 1, 0);                    // USB
            fx.set("RDAL_OP_SET_TX_FREQ_TW", double(freq_to_tw(freq)), freq);
            txs::write_carrier_null(fx, cal, freq); fx.sync();
            if (rate != 48000 && rate != 96000 && rate != 192000) throw std::invalid_argument("--rate 48000, 96000 or 192000");
            txo::ToneSource src(rate, 8); src.set_cap(txs::drive_for_watts(cal, band, 1.0)); src.set_target(0.0);
            int rc = 0;
            {
                txo::Stream st(open_alsa_play(alsa, rate, 8, 1024), src);
                sleep_s(0.5);
                if (st.failed()) throw std::runtime_error("the I/Q playback stream failed to start");
                GateConfig gc; gc.max_key_s = seconds + 0.2; gc.max_fwd_w = 5.0; gc.max_swr = 5.0;
                TxGate gate(fx, gc); gate.arm(); std::string why;
                double max_fwd = 0, max_rev = 0;
                if (!gate.key("silent key-down test", seconds, &why)) throw std::runtime_error("gate refused: " + why);
                src.set_keyed(true);                                          // target 0: ch0/1 stay exactly zero
                const auto t0 = std::chrono::steady_clock::now();
                while (gate.keyed()) {
                    if (g_stop.load()) { gate.unkey("Ctrl-C"); break; }
                    try {
                        const int f = int(fx.get("RDAL_OP_READ_PA_ADC", txm::kAdcFwd)), r = int(fx.get("RDAL_OP_READ_PA_ADC", txm::kAdcRev));
                        const auto rd = txm::read(cal.meter, band, f, r); max_fwd = std::max(max_fwd, rd.fwd_w); max_rev = std::max(max_rev, rd.rev_w);
                        char m[120]; std::snprintf(m, sizeof m, "  t=%.2f s  fwd ADC %4d = %6.3f W   rev ADC %4d = %6.3f W", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), f, rd.fwd_w, r, rd.rev_w); say(m);
                        gate.report(rd);
                    } catch (const std::exception& e) { gate.unkey(std::string("meter read failed: ") + e.what()); rc = 1; }
                    gate.tick(); sleep_s(0.05);
                }
                src.set_keyed(false);
                char m[160]; std::snprintf(m, sizeof m, "unkeyed (%s). max forward %.3f W, max reflected %.3f W; stream %llu frames, %llu underruns", gate.last_unkey_reason().c_str(),
                                           max_fwd, max_rev, (unsigned long long)st.frames(), (unsigned long long)st.underruns()); say(m);
                for (auto& l : gate.log()) say("  gate: " + l);
            }
            return rc;
        }
        if (cmd == "bridge-null") {                                   // through the shared transmit controller (TxControl::bridge_burst), one burst per Enter
            if (!load_ok) throw std::invalid_argument("put a 50 ohm load (or a 20 dB+ power attenuator) on the jack, then add --load-connected");
            const double mhz = freq > 0 ? freq : 28.1; const int band = txm::band_of(mhz * 1e6);
            if (power_set) bn_power = tune_w; if (seconds_set) bn_seconds = seconds;
            if (band < 0) throw std::invalid_argument("--freq must be inside an amateur band");
            if (rate != 48000 && rate != 96000 && rate != 192000) throw std::invalid_argument("--rate 48000, 96000 or 192000");
            txc::Options o; o.rate = rate; o.tone_hz = tone_hz; o.mirror_q = mirror_q; o.tx_ant = tx_ant;
            const std::string ant = "ANT" + std::to_string(tx_ant);
            run_startup(fx, mhz, ant, say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txc::TxControl tx(fx, [&](double r) { return open_alsa_play(alsa, r, 8, 1024); }); TxReg tx_reg(tx);
            tx.arm(img, want, say);
            const char* home = std::getenv("HOME"); const std::string drive_file = std::string(home ? home : ".") + "/.config/fireside/tx-drive.txt";
            say("calibration: " + load_calibration(tx, drive_file.substr(0, drive_file.rfind('/')), img));
            if (bare_meter) { tx.set_meter_scale({}); say("--bare-meter: the gate reads the factory meter table, without meter-scale (the drive, and so the real power, is unchanged)"); }
            {   // the ATU (in front of every jack) straight through for a load
                atu::Atu a(fx); a.drain(); const bool ok = a.set_relays(0, 0, true); say(ok ? "ATU set straight through (ind 0 cap 0, no RF)" : "ATU relays NOT confirmed straight through: continuing, the gate's SWR limit checks the match"); }
            char m[260];
            if (null_hold) std::snprintf(m, sizeof m, "bridge null on %.4f MHz, %s, %.0f W, HOLD of %.0f s per Enter (SWR limit %.1f); the reading is printed twice a second. q + Enter = end.\n"
                          "As the factory procedure: turn C45 with the NON-CONDUCTING tool while the carrier is on; keep fingers off the board. Target: under 10 mV (over 50 mV is a problem).",
                          mhz, ant.c_str(), bn_power, bn_seconds, bn_swr);
            else std::snprintf(m, sizeof m, "bridge null on %.4f MHz, %s, %.0f W bursts of %.1f s (SWR limit %.1f). Enter = one burst; q + Enter = end.\n"
                          "Turn C45 ONLY with the carrier off, and take the tool away before pressing Enter. Target: under 10 mV (over 50 mV is a problem).",
                          mhz, ant.c_str(), bn_power, bn_seconds, bn_swr);
            say(m);
            double last = -1, best = -1; int nb = 0, rc = 0;
            for (std::string line; ; ) {
                std::printf("> "); std::fflush(stdout);
                if (!read_line(line) || line == "q" || line == "Q") break;
                ++nb;
                double sm = -1, shown = -1, low = -1;                // the live reading while holding: smoothed as PowerSDR (0.8 old + 0.2 new)
                txc::ProgressFn live;
                if (null_hold) live = [&](const txc::Progress& g) {
                    const double mv = txc::rev_millivolts(g.adc_rev); sm = sm < 0 ? mv : 0.8 * sm + 0.2 * mv;
                    if (g.t >= 1.0 && (low < 0 || sm < low)) low = sm;
                    if (g.t - shown >= 0.5) { shown = g.t; std::printf("  %4.1f s  %6.1f mV   lowest %6.1f mV   fwd %5.1f W  SWR %.2f\n", g.t, sm, low < 0 ? sm : low, g.rd.fwd_w, g.rd.swr.value_or(0)); std::fflush(stdout); }
                };
                const auto r = tx.bridge_burst(mhz, bn_power, bn_seconds, bn_swr, o, live, false, null_hold);
                if (null_hold && low >= 0) { std::snprintf(m, sizeof m, "hold %d: lowest %.1f mV during the hold", nb, low); say(m); }
                if (r.unkey_failed) { say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); rc = 1; break; }
                if (!r.why_not.empty()) { say("burst refused: " + r.why_not); rc = 1; break; }
                if (!r.ok) { std::snprintf(m, sizeof m, "burst %d STOPPED: %s (fwd %.1f W, rev %.2f W). Nothing more is sent until you press Enter again.", nb, r.stop.c_str(), r.fwd_w, r.rev_w); say(m); continue; }
                const char* trend = last < 0 ? "first" : r.rev_mv < last - 0.3 ? "LOWER than last" : r.rev_mv > last + 0.3 ? "HIGHER than last" : "about the same as last";
                if (best < 0 || r.rev_mv < best) best = r.rev_mv;
                std::snprintf(m, sizeof m, "burst %d: %5.1f mV  (%s%s)  best %.1f mV   fwd %.1f W  rev %.2f W  SWR %.2f", nb, r.rev_mv, trend,
                              last < 0 ? "" : (" " + std::to_string(last).substr(0, std::to_string(last).find('.') + 2) + " mV").c_str(), best, r.fwd_w, r.rev_w, r.swr); say(m);
                if (r.rev_mv < 10) say("  under 10 mV: a good null");
                last = r.rev_mv;
            }
            std::snprintf(m, sizeof m, "bridge null ended after %d burst(s); best %.1f mV", nb, best < 0 ? 0.0 : best); say(m);
            return rc;
        }
        if (cmd == "meter-hold") {                                    // one steady carrier into a load, for reading an external voltmeter: power from the PRE-CHANGE drive levels
            if (!load_ok) throw std::invalid_argument("put a 50 ohm load (or a 20 dB+ power attenuator) on the jack, then add --load-connected");
            const int band = txm::band_of(freq * 1e6); if (band < 0) throw std::invalid_argument("--freq must be inside an amateur band");
            const double p_w = power_set ? tune_w : 5.0, secs = seconds_set ? seconds : 12.0;
            if (!(p_w >= 1 && p_w <= txc::kHoldMaxW)) throw std::invalid_argument("--power 1..30 W");
            if (rate != 48000 && rate != 96000 && rate != 192000) throw std::invalid_argument("--rate 48000, 96000 or 192000");
            txc::Options o; o.rate = rate; o.tone_hz = tone_hz; o.mirror_q = mirror_q; o.tx_ant = tx_ant;
            const std::string ant = "ANT" + std::to_string(tx_ant);
            run_startup(fx, freq, ant, say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txc::TxControl tx(fx, [&](double r) { return open_alsa_play(alsa, r, 8, 1024); }); TxReg tx_reg(tx);
            tx.arm(img, want, say);
            const char* home = std::getenv("HOME"); const std::string cfg = std::string(home ? home : ".") + "/.config/fireside";
            std::string kfile = cfg + "/tx-drive.before-c45-2026-11-29.txt"; { std::ifstream t(kfile); if (!t) kfile = cfg + "/tx-drive.txt"; }
            { std::ifstream in(kfile); std::string text; if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.set_all_k(txc::parse_drive_text(text)); }
            { std::ifstream in(cfg + "/meter-scale.txt"); std::string text; if (in) { text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.set_meter_scale(txm::parse_scale_text(text)); } }
            { atu::Atu a(fx); a.drain(); const bool ok = a.set_relays(0, 0, true); say(ok ? "ATU set straight through (ind 0 cap 0, no RF)" : "ATU relays NOT confirmed straight through: continuing, the gate's SWR limit checks the match"); }
            char m[300]; std::snprintf(m, sizeof m, "steady carrier %.4f MHz on %s: %.1f W by the drive level in %s (k %.0f), %.0f s", freq, ant.c_str(), p_w, kfile.c_str(), tx.k_for(band), secs); say(m);
            const auto r = tx.bridge_burst(freq, p_w, secs, bn_swr, o, {}, true);
            if (r.unkey_failed) { say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); return 1; }
            if (!r.why_not.empty()) { say("refused: " + r.why_not); return 1; }
            std::snprintf(m, sizeof m, "%s: %.1f s. ours %.2f W (uncorrected %.2f W), SWR %.2f | tuner %s", r.ok ? "held" : ("STOPPED (" + r.stop + ")").c_str(), r.seconds, r.fwd_w, r.raw_fwd_w, r.swr,
                          r.atu_samples ? (std::to_string(r.atu_fwd_w).substr(0, 5) + " W, SWR " + std::to_string(r.atu_swr).substr(0, 4) + " (" + std::to_string(r.atu_samples) + " reads)").c_str() : "no report");
            say(m); return r.ok ? 0 : 1;
        }
        if (cmd == "meter-ref") {                                     // the forward meter re-referenced per band after the bridge was re-nulled (C45): one burst per band, through bridge_burst
            if (!load_ok) throw std::invalid_argument("put a 50 ohm load (or a 20 dB+ power attenuator) on the jack, then add --load-connected");
            static constexpr double kRefMhz[txm::kBands] = {1.830, 3.530, 5.357, 7.030, 10.120, 14.050, 18.080, 21.050, 24.900, 28.050, 50.050};   // as Calibrate with a load
            const double p_w = power_set ? tune_w : 20.0, secs = seconds_set ? seconds : 3.0;
            if (!(p_w >= 5 && p_w <= 30)) throw std::invalid_argument("--power 5..30 W (default 20)");
            std::vector<int> bands; for (const auto& b : rest) { const int n = txm::band_from_name(b); if (n < 0) throw std::invalid_argument("unknown band " + b); bands.push_back(n); }
            if (bands.empty()) for (int b = 0; b < txm::kBands; ++b) bands.push_back(b);
            if (rate != 48000 && rate != 96000 && rate != 192000) throw std::invalid_argument("--rate 48000, 96000 or 192000");
            txc::Options o; o.rate = rate; o.tone_hz = tone_hz; o.mirror_q = mirror_q; o.tx_ant = tx_ant;
            const std::string ant = "ANT" + std::to_string(tx_ant);
            run_startup(fx, kRefMhz[bands.front()], ant, say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txc::TxControl tx(fx, [&](double r) { return open_alsa_play(alsa, r, 8, 1024); }); TxReg tx_reg(tx);
            tx.arm(img, want, say);
            const char* home = std::getenv("HOME"); const std::string cfg = std::string(home ? home : ".") + "/.config/fireside";
            { std::ifstream in(cfg + "/tx-drive.txt"); std::string text; if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.set_all_k(txc::parse_drive_text(text)); }
            txm::ScaleTable scale{}; { std::ifstream in(cfg + "/meter-scale.txt"); std::string text; if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); scale = txm::parse_scale_text(text); }
            const auto before = scale; tx.set_meter_scale({});                                    // measure with the bare factory table
            { atu::Atu a(fx); a.drain(); const bool ok = a.set_relays(0, 0, true); say(ok ? "ATU set straight through (ind 0 cap 0, no RF)" : "ATU relays NOT confirmed straight through: continuing, the gate's SWR limit checks the match"); }
            char m[260]; std::snprintf(m, sizeof m, "meter reference on %s: %zu band(s), %.0f W by each band's drive level (measured before the bridge change), %.1f s bursts", ant.c_str(), bands.size(), p_w, secs); say(m);
            int rc = 0, got = 0;
            for (int b : bands) { if (g_stop.load()) { say("Ctrl-C: the remaining bands are left out"); rc = 1; break; }
                const auto r = tx.bridge_burst(kRefMhz[b], p_w, secs, bn_swr, o);
                if (r.unkey_failed) { say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW."); return 1; }
                if (!r.why_not.empty()) { std::snprintf(m, sizeof m, "%-4s %.3f MHz: refused: %s", txm::band_name(b), kRefMhz[b], r.why_not.c_str()); say(m); rc = 1; continue; }
                if (!r.ok || !(r.fwd_w > 1.0)) { std::snprintf(m, sizeof m, "%-4s %.3f MHz: STOPPED: %s (fwd %.1f W): not changed", txm::band_name(b), kRefMhz[b], r.stop.c_str(), r.fwd_w); say(m); rc = 1; continue; }
                const double sc = p_w / r.fwd_w; const bool sane = sc >= txm::kScaleMin && sc <= txm::kScaleMax;   // r.fwd_w is uncorrected here (scale cleared above)
                std::snprintf(m, sizeof m, "%-4s %.3f MHz: meter reads %5.1f W for %.0f W -> x%.3f%s   (SWR %.2f, rev %.1f mV)%s", txm::band_name(b), kRefMhz[b], r.fwd_w, p_w, sc,
                              before[size_t(b)].scale > 0 ? (" (was x" + std::to_string(before[size_t(b)].scale).substr(0, 5) + ")").c_str() : "", r.swr, r.rev_mv, sane ? "" : "  OUT OF RANGE: not saved");
                say(m);
                if (sane) { const double keep = before[size_t(b)].slope > 0 ? before[size_t(b)].slope : txm::kDefaultSlope;   // one power: the slope measured on 160/80/40 m
                            scale[size_t(b)] = txm::ScaleFix{sc, r.fwd_w, keep}; ++got; } else rc = 1;
            }
            if (got) {
                const std::string path = cfg + "/meter-scale.txt";
                { std::ifstream in(path); if (in) { std::ofstream bak(path + ".bak"); bak << in.rdbuf(); } }
                std::ofstream(path) << txm::scale_text(scale); say("saved " + std::to_string(got) + " band(s) to " + path + " (the app uses it from the next start)");
            }
            return rc;
        }
        if (cmd == "ramp" || cmd == "tune") {                         // both through the shared transmit controller (fireside/tx_control.h), as the GUI
            const int band = txm::band_of(freq * 1e6);
            if (band < 0) throw std::invalid_argument("--freq must be inside an amateur band");
            if (!confirm) throw std::invalid_argument("listen to the frequency first, then add --confirm-clear");
            if (rate != 48000 && rate != 96000 && rate != 192000) throw std::invalid_argument("--rate 48000, 96000 or 192000");
            txc::Options o; o.rate = rate; o.tone_hz = tone_hz; o.mirror_q = mirror_q;
            run_startup(fx, freq, "ANT1", say); down.armed = true; sleep_s(kSettleBeforeAudioS);
            txc::TxControl tx(fx, [&](double r) { return open_alsa_play(alsa, r, 8, 1024); }); TxReg tx_reg(tx);
            tx.arm(img, want, say);
            const char* home = std::getenv("HOME"); const std::string cfg = std::string(home ? home : ".") + "/.config/fireside";
            ::mkdir((std::string(home ? home : ".") + "/.config").c_str(), 0755); ::mkdir(cfg.c_str(), 0755);
            const std::string drive_file = cfg + "/tx-drive.txt";       // this radio's measured drive levels (shared with the GUI); no built-in default
            say("calibration: " + load_calibration(tx, drive_file.substr(0, drive_file.rfind('/')), img));
            char m[220];
            auto prog = [&](const txc::Progress& p) {
                std::snprintf(m, sizeof m, "  t=%.2f s  drive %.5f (%5.1f dBFS)  fwd %6.3f W  rev %6.3f W  SWR %s", p.t, p.drive, p.drive > 0 ? 20 * std::log10(p.drive) : -999.0,
                              p.rd.fwd_w, p.rd.rev_w, p.rd.swr ? std::to_string(*p.rd.swr).substr(0, 4).c_str() : "-"); say(m); };
            if (cmd == "ramp") {
                auto r = tx.ramp(freq, target_w, o, prog, say, hold_s);
                if (r.reached && r.k > 0) say("measured " + std::to_string(long(r.k)) + " W per drive^2 on " + txm::band_name(band) + " (not saved: calibration is written only by firesidecal)");
                if (r.unkey_failed) say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW.");
                std::snprintf(m, sizeof m, "%s: %s; max forward %.2f W after %.1f s", r.reached ? "target reached" : "aborted", r.stop.c_str(), r.max_fwd_w, r.seconds); say(m);
                if (r.k > 0) { std::snprintf(m, sizeof m, "measured: %.0f W per drive^2  ->  1 W at %.1f dBFS, 5 W at %.1f dBFS", r.k, 20 * std::log10(std::sqrt(1 / r.k)), 20 * std::log10(std::sqrt(5 / r.k))); say(m); }
                return r.reached ? 0 : 1;
            }
            // tune
            std::string path = memfile;
            if (path.empty()) { const char* home = std::getenv("HOME"); const std::string base = std::string(home ? home : ".") + "/.config"; ::mkdir(base.c_str(), 0755); ::mkdir((base + "/fireside").c_str(), 0755); path = base + "/fireside/atu-memory.txt"; }
            { std::ifstream in(path); std::string text; if (in) text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); tx.memory() = atu::Memory::from_text(text); }
            if (kcal > 0) tx.set_k(band, kcal);
            if (reset_relays) { atu::Atu a(fx); a.drain(); const bool ok = a.set_relays(0, 0, false); say(ok ? "relays cleared to 0 / 0 / Lo-Z (no RF)" : "relays NOT cleared as asked (continuing)"); }
            auto r = tx.tune(freq, tune_w, threshold, o, [&](const txc::Progress& p) { std::snprintf(m, sizeof m, "  t=%.2f s  fwd %5.1f W  rev %5.1f W", p.t, p.rd.fwd_w, p.rd.rev_w); say(m); }, say);
            if (r.unkey_failed) say("!!! THE UNKEY DID NOT GET THROUGH: THE RADIO MAY STILL BE TRANSMITTING. POWER IT OFF NOW.");
            if (!r.outcome) throw std::runtime_error("tune refused: " + r.why_not);
            const auto& s2 = r.outcome->status; auto oi = [](const std::optional<int>& v) { return v ? std::to_string(*v) : std::string("?"); };
            auto od = [](const std::optional<double>& v, int pr) { if (!v) return std::string("?"); char b2[32]; std::snprintf(b2, sizeof b2, "%.*f", pr, *v); return std::string(b2); };
            const char* res = r.outcome->result == atu::Atu::TuneResult::Pass ? "PASS" : r.outcome->result == atu::Atu::TuneResult::Fail ? "FAIL" : "STOPPED";
            std::snprintf(m, sizeof m, "tune %s after %.1f s%s%s (%s); our meter: max %.1f W, last %.1f W", res, r.outcome->seconds, r.outcome->result == atu::Atu::TuneResult::Fail ? ": " : "",
                          r.outcome->result == atu::Atu::TuneResult::Fail ? atu::fail_text(r.outcome->fail_reason) : "", r.stop.c_str(), r.max_fwd_w, r.last_fwd_w); say(m);
            say("tuner reports: ind " + oi(s2.ind) + " cap " + oi(s2.cap) + " hiz " + oi(s2.hiz) + ", fwd " + od(s2.fwd_w, 2) + " W, rev " + od(s2.rev_w, 2) + " W, SWR " + od(s2.swr, 2) +
                ", threshold " + od(s2.threshold, 1) + ", TX freq " + od(s2.tx_freq_mhz, 3) + " MHz");
            if (r.saved) { std::ofstream(path) << tx.memory().to_text(); say("saved the " + std::string(txm::band_name(band)) + " tune to " + path); }
            if (auto rep = tx.atu_report()) say("relays now (read back, no RF): ind " + oi(rep->ind) + " cap " + oi(rep->cap) + " hiz " + oi(rep->hiz));
            return r.saved ? 0 : 1;
        }
        usage(); return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "firesidekey: %s\n", e.what()); return 1;
    }
}
