// cwbench: the CW decoder on a recorded I/Q file, offline (no radio).
//   cwbench <iq.wav> [--mirror 0|1] [--if-offset HZ (9000)] [--top N (12)] [--offset HZ ...] [--from-hz HZ] [--to-hz HZ] [--seconds S]
// Finds keyed carriers (Morse: the power in a narrow bin jumps between two levels) across the file, or takes --offset (Hz from the dial),
// then runs the receiver's CW chain (the GUI's: IF shift, CW demodulator at a 700 Hz pitch, +-250 Hz) and CwDecoder on each, printing the copy.
// A test bench for improving the decoder on real band recordings (2026-11-28: a 40 m CW contest).
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>
#include "fireside/decode.h"
#include "fireside/dsp.h"
#include "fireside/iqsource.h"

using namespace fireside;

namespace {
struct Station { double offset_hz; double ratio; double peak_db; };

std::map<std::string, std::string> sidecar(const std::string& wav) {
    std::map<std::string, std::string> m; std::string p = wav; const auto dot = p.rfind(".wav"); if (dot == std::string::npos) return m;
    std::ifstream in(p.substr(0, dot) + ".txt"); std::string tok;
    while (in >> tok) { const auto eq = tok.find('='); if (eq != std::string::npos) m[tok.substr(0, eq)] = tok.substr(eq + 1); }
    return m;
}

// One pass: an FFT every `hop` samples; per bin, the frame powers. A keyed carrier has frames at two levels: p95 / p30 large.
std::vector<Station> scan(const std::string& path, bool mirror, double if_offset, double from_hz, double to_hz, double seconds, int top) {
    auto src = open_iq_file(path); const double fs = src->sample_rate();
    const size_t N = 8192; dsp::Fft fft(N); std::vector<float> win(N); for (size_t i = 0; i < N; ++i) win[i] = float(0.5 - 0.5 * std::cos(2 * M_PI * double(i) / double(N)));
    std::vector<std::vector<float>> frames;                    // per frame, power per bin (only the bins in range)
    const double bin_hz = fs / double(N); std::vector<size_t> bins; std::vector<double> bin_off;
    for (size_t k = 0; k < N; ++k) { double f = double(k) * bin_hz; if (f >= fs / 2) f -= fs; if (mirror) f = -f; const double off = f - if_offset; if (off >= from_hz && off <= to_hz) { bins.push_back(k); bin_off.push_back(off); } }
    std::vector<dsp::cf> buf, b(N); size_t total = 0;
    while (true) {
        buf.clear(); if (src->read(buf, N) < N) break; total += N;
        if (seconds > 0 && double(total) / fs > seconds) break;
        for (size_t i = 0; i < N; ++i) b[i] = buf[i] * win[i];
        fft.forward(b.data());
        std::vector<float> p(bins.size()); for (size_t j = 0; j < bins.size(); ++j) p[j] = std::norm(b[bins[j]]);
        frames.push_back(std::move(p));
    }
    std::vector<Station> st;
    if (frames.size() < 20) return st;
    std::vector<double> score(bins.size()), pk(bins.size());
    for (size_t j = 0; j < bins.size(); ++j) {
        std::vector<float> v(frames.size()); for (size_t i = 0; i < frames.size(); ++i) v[i] = frames[i][j];
        std::vector<float> s = v; const size_t a = size_t(0.30 * double(s.size())), c = size_t(0.95 * double(s.size()));
        std::nth_element(s.begin(), s.begin() + long(a), s.end()); const double lo = s[a];
        std::nth_element(s.begin(), s.begin() + long(c), s.end()); const double hi = s[c];
        score[j] = hi / std::max(lo, 1e-20); pk[j] = 10 * std::log10(std::max(hi, 1e-20));
    }
    // local maxima of the score, at least 150 Hz apart, strongest first
    std::vector<size_t> idx(bins.size()); for (size_t j = 0; j < idx.size(); ++j) idx[j] = j;
    std::sort(idx.begin(), idx.end(), [&](size_t x, size_t y) { return score[x] > score[y]; });
    for (size_t j : idx) {
        if (score[j] < 8.0) break;
        bool near = false; for (auto& s : st) if (std::fabs(s.offset_hz - bin_off[j]) < 150) { near = true; break; }
        if (near) continue;
        st.push_back({bin_off[j], score[j], pk[j]});
        if (int(st.size()) >= top) break;
    }
    return st;
}

struct Copy { std::string text; double wpm = 0, pitch = 0; std::vector<float> audio; };
// A contest-copy score without the true text: the share of the printed characters that sit in tokens a CW contest is made of (callsigns, 5NN, TU, TEST,
// CQ, serials / zones). Junk (lone E / I / T / S / H, '*') counts against. Only for comparing decoder versions on the same recording.
struct Score { size_t good = 0, total = 0, junk = 0; double ratio() const { return total ? double(good) / double(total) : 0.0; } };
Score score(const std::string& text) {
    static const std::regex call("^[A-Z0-9]{1,3}[0-9][A-Z0-9]*[A-Z]$"), serial("^(5NN|ENN)?[0-9]{1,4}$"), zone("^[A-Z]?[0-9]{1,3}[A-Z]?$");
    static const std::vector<std::string> words = {"5NN", "TU", "TEST", "CQ", "R", "QRZ", "?", "AGN", "NR", "UR", "TNX", "EE", "73", "GL"};
    Score sc; std::istringstream in(text); std::string t;
    while (in >> t) {
        sc.total += t.size();
        const bool junk = t.find('*') != std::string::npos || t == "E" || t == "I" || t == "T" || t == "S" || t == "H" || t == "EE" || t == "II" || t == "IE" || t == "EI";
        if (junk) { ++sc.junk; continue; }
        bool ok = std::find(words.begin(), words.end(), t) != words.end() || (t.size() >= 3 && t.size() <= 8 && std::regex_match(t, call)) || std::regex_match(t, serial) || std::regex_match(t, zone);
        if (ok) sc.good += t.size();
    }
    return sc;
}
std::vector<float> read_mono_f32(const std::string& path, double* fs) {    // the WAVs --dump writes (float32, mono)
    std::ifstream in(path, std::ios::binary); std::vector<char> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()); std::vector<float> out;
    if (d.size() < 44) return out; uint32_t rate = 0; std::memcpy(&rate, d.data() + 24, 4); if (fs) *fs = rate;
    size_t p = 12; while (p + 8 <= d.size()) { uint32_t len = 0; std::memcpy(&len, d.data() + p + 4, 4); if (std::memcmp(d.data() + p, "data", 4) == 0) { out.resize(std::min<size_t>(len, d.size() - p - 8) / 4); std::memcpy(out.data(), d.data() + p + 8, out.size() * 4); break; } p += 8 + len; }
    return out;
}
Copy decode_at(const std::string& path, bool mirror, double if_offset, double offset_hz, double seconds, decode::CwOptions co) {
    auto src = open_iq_file(path); const double fs = src->sample_rate();
    dsp::ReceiveConfig rc; rc.sample_rate = fs; rc.if_offset_hz = if_offset + offset_hz; rc.mirror = mirror;
    dsp::DemodConfig dc; dc.mode = dsp::Mode::CW; dc.input_rate = fs; dc.audio_rate = 48000; dc.lo_hz = -250; dc.hi_hz = 250; dc.cw_pitch_hz = 700; dc.agc = dsp::AgcMode::Med;
    dsp::ReceiveChain chain(rc, dc);
    decode::CwDecoder dec(co); Copy c; std::vector<dsp::cf> buf; std::vector<float> audio; size_t total = 0;
    while (true) {
        buf.clear(); const size_t n = src->read(buf, 19200); if (n == 0) break; total += n;
        if (seconds > 0 && double(total) / fs > seconds) break;
        audio.clear(); chain.process(buf.data(), buf.size(), audio);
        dec.process(audio.data(), audio.size(), c.text); c.audio.insert(c.audio.end(), audio.begin(), audio.end());
        if (dec.wpm() > 0) c.wpm = dec.wpm(); c.pitch = dec.pitch();
    }
    return c;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: cwbench <iq.wav> [--mirror 0|1] [--if-offset HZ] [--top N] [--offset HZ ...] [--from-hz HZ] [--to-hz HZ] [--seconds S] [--no-adapt] [--bw HZ]\n"); return 2; }
    const std::string path = argv[1]; auto notes = sidecar(path);
    bool mirror = notes.count("mirror") ? notes["mirror"] == "1" : false; double if_offset = notes.count("if_offset_hz") ? std::atof(notes["if_offset_hz"].c_str()) : 9000;
    int top = 12; double from_hz = -90000, to_hz = 85000, seconds = 0; std::vector<double> offsets; decode::CwOptions co; std::string dump; std::vector<std::string> audio_files;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i]; auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--mirror") mirror = next() == "1"; else if (a == "--if-offset") if_offset = std::atof(next().c_str()); else if (a == "--top") top = std::atoi(next().c_str());
        else if (a == "--offset") offsets.push_back(std::atof(next().c_str())); else if (a == "--from-hz") from_hz = std::atof(next().c_str()); else if (a == "--to-hz") to_hz = std::atof(next().c_str());
        else if (a == "--seconds") seconds = std::atof(next().c_str()); else if (a == "--no-adapt") co.adaptive_bandwidth = false; else if (a == "--bw") co.bandwidth_hz = std::atof(next().c_str());
        else if (a == "--on") co.on_level = std::atof(next().c_str()); else if (a == "--off") co.off_level = std::atof(next().c_str());
        else if (a == "--bwdit") co.bw_per_dit = std::atof(next().c_str()); else if (a == "--wordgap") co.word_gap_letters = std::atof(next().c_str()); else if (a == "--wordmin") co.word_gap_min_dits = std::atof(next().c_str());
        else if (a == "--mindits") co.min_pulse_dits = std::atof(next().c_str());
        else if (a == "--minpulse") co.min_pulse_level = std::atof(next().c_str()); else if (a == "--sep") co.min_separation = std::atof(next().c_str());
        else if (a == "--dump") dump = next(); else if (a == "--audio") { while (i + 1 < argc && argv[i + 1][0] != '-') audio_files.push_back(argv[++i]); }
    }
    if (path == "-" || !audio_files.empty()) {                     // fast mode: decode audio dumped earlier (cwbench - --audio DIR/*.wav)
        Score all; for (const auto& f : audio_files) {
            double fs = 48000; const auto a = read_mono_f32(f, &fs); co.sample_rate = fs; decode::CwDecoder dec(co); std::string text;
            for (size_t i = 0; i < a.size(); i += 4800) dec.process(a.data() + i, std::min<size_t>(4800, a.size() - i), text);
            const Score sc = score(text); all.good += sc.good; all.total += sc.total; all.junk += sc.junk;
            std::printf("%-40s %4.1f WPM  score %3.0f %%  junk %3zu | %s\n", f.substr(f.rfind('/') + 1).c_str(), dec.wpm(), 100 * sc.ratio(), sc.junk, text.c_str());
        }
        std::printf("TOTAL score %.1f %%  (%zu of %zu characters in contest-like tokens)  junk tokens %zu\n", 100 * all.ratio(), all.good, all.total, all.junk);
        return 0;
    }
    const double dial = notes.count("dial_hz") ? std::atof(notes["dial_hz"].c_str()) : 0;
    std::vector<Station> st;
    if (offsets.empty()) { st = scan(path, mirror, if_offset, from_hz, to_hz, seconds, top); std::printf("%zu keyed carriers found\n", st.size()); }
    else for (double o : offsets) st.push_back({o, 0, 0});
    for (const auto& s : st) {
        const Copy c = decode_at(path, mirror, if_offset, s.offset_hz, seconds, co);
        if (!dump.empty()) { char n[64]; std::snprintf(n, sizeof n, "/off_%+06.0f.wav", s.offset_hz); dsp::write_wav_f32(dump + n, 48000, 1, c.audio); }
        std::printf("%+8.0f Hz (%.4f MHz)  keyed %5.1f  %5.1f dB  %4.1f WPM  | %s\n", s.offset_hz, (dial + s.offset_hz) / 1e6, s.ratio, s.peak_db, c.wpm, c.text.c_str());
    }
    return 0;
}
