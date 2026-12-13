// RTTY decoder (ITA2 / Baudot, asynchronous 1 start + 5 data + 1.5 stop): two narrow tone detectors, a mark/space decision, mid-bit sampling.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <complex>
#include <vector>
#include "fireside/decode.h"

namespace fireside::decode {
namespace {
constexpr double kPi = 3.14159265358979323846;
// ITA2, code = 5 bits as received (first data bit = least significant, so E = 1, T = 16). Index 0..31. '\0' = prints nothing; '~' marks the shift codes.
// 2026-12-12: these were bit-reversed (T = 1), so real stations decoded as nonsense and our RTTY transmit sent it; checked against minimodem on a recording.
const char kLetters[32] = {0, 'E', '\n', 'A', ' ', 'S', 'I', 'U', '\r', 'D', 'R', 'J', 'N', 'F', 'C', 'K', 'T', 'Z', 'L', 'W', 'H', 'Y', 'P', 'Q', 'O', 'B', 'G', '~', 'M', 'X', 'V', '~'};
const char kFigures[32] = {0, '3', '\n', '-', ' ', 7, '8', '7', '\r', '$', '4', '\'', ',', '!', ':', '(', '5', '"', ')', '2', '#', '6', '0', '1', '9', '?', '&', '~', '.', '/', ';', '~'};   // US TTY figures (as fldigi): S = BEL, J = '
}  // namespace
char ita2_char(int code, bool figs) { if (code < 0 || code > 31) return 0; const char c = figs ? kFigures[code] : kLetters[code]; return c == '~' ? 0 : c; }
int ita2_code(char ch, bool* figs) {
    ch = char(std::toupper(static_cast<unsigned char>(ch)));
    if (ch == ' ') { if (figs) *figs = false; return 4; } if (ch == '\n') { if (figs) *figs = false; return 2; } if (ch == '\r') { if (figs) *figs = false; return 8; }
    for (int i = 0; i < 32; ++i) if (kLetters[i] == ch && ch != 0 && ch != '~') { if (figs) *figs = false; return i; }
    for (int i = 0; i < 32; ++i) if (kFigures[i] == ch && ch != 0 && ch != '~') { if (figs) *figs = true; return i; }
    return -1;
}

struct RttyDecoder::Impl {
    RttyOptions o; int D = 24; double rate, T;                  // decision rate 2 kHz; T = samples per bit
    double phase[2] = {0, 0}, step[2]; std::complex<double> lp[2][2]; double alpha;
    int count = 0; double env_m = 0, env_s = 0, d = 0, prev_d = 0, hi = 0, lo = 0;
    enum { IDLE, FRAME } state = IDLE; long t = 0, frame_start = 0; int bits[5]; bool figures = false; size_t errors = 0; bool present = false; double avg_hi = 0, avg_lo = 0;
    // ---- auto-find (2026-12-12): a smoothed spectrum of the audio at ~6 kHz; the best pair of peaks shift_hz apart is the signal ----
    int fd = 8; double frate = 6000; static constexpr int kN = 2048; std::vector<float> fbuf; std::vector<double> spec; double facc = 0; int fcnt = 0;
    bool locked = false, replay = false; double quiet_s = 0; std::vector<double> seen; std::vector<float> hist;   // hist: the last 4 s, decoded again on a new lock (a burst starts before it is found)   // seen: the last few measured marks, for the drift (the peaks wander with the data)
    explicit Impl(RttyOptions op) : o(op) {
        D = std::max(1, int(op.sample_rate / 2000)); rate = op.sample_rate / D; T = rate / op.baud;
        tune(op.mark_hz); alpha = 1.0 - std::exp(-2 * kPi * (0.75 * op.baud) / op.sample_rate); reset();
        fd = std::max(1, int(std::lround(op.sample_rate / 6000))); frate = op.sample_rate / fd;
        if (o.auto_find && o.pin_hz > 0) o.mark_hz = o.pin_hz;                           // a click: start there, the search refines it
        publish();
    }
    void tune(double mark) {                                                              // listen on another mark tone; a character in progress is dropped
        o.mark_hz = mark; const double sp = o.reverse ? mark + o.shift_hz : mark - o.shift_hz;
        step[0] = 2 * kPi * mark / o.sample_rate; step[1] = 2 * kPi * sp / o.sample_rate; for (auto& a : lp) a[0] = a[1] = {0, 0}; state = IDLE;
    }
    void publish() { if (o.mark_out) o.mark_out->store(!o.auto_find || locked ? o.mark_hz : 0.0); }
    static void fft(std::vector<std::complex<double>>& a) {                               // radix 2, in place
        const size_t n = a.size(); for (size_t i = 1, j = 0; i < n; ++i) { size_t b = n >> 1; for (; j & b; b >>= 1) j ^= b; j ^= b; if (i < j) std::swap(a[i], a[j]); }
        for (size_t len = 2; len <= n; len <<= 1) { const std::complex<double> w = std::polar(1.0, -2 * kPi / double(len));
            for (size_t i = 0; i < n; i += len) { std::complex<double> u = 1; for (size_t k = 0; k < len / 2; ++k) { const auto v = a[i + k + len / 2] * u; a[i + k + len / 2] = a[i + k] - v; a[i + k] += v; u *= w; } } }
    }
    // the pair's strength (the weaker tone over the noise floor, linear) and the interpolated mark frequency; 0 if no pair near lo..hi
    double best_pair(double lo, double hi, double& mark) const {
        const double bin = frate / kN; const int s = int(std::lround(o.shift_hz / bin)); std::vector<double> v(spec.begin() + 1, spec.begin() + kN / 2); std::nth_element(v.begin(), v.begin() + long(v.size() / 2), v.end());
        const double floor = std::max(v[v.size() / 2], 1e-20); double best = 0;
        auto peak = [&](int k) { int m = k; for (int d = -1; d <= 1; ++d) if (k + d > 0 && k + d < kN / 2 && spec[size_t(k + d)] > spec[size_t(m)]) m = k + d; return m; };
        auto interp = [&](int k) { if (k <= 0 || k >= kN / 2 - 1) return double(k); const double a = spec[size_t(k - 1)], b = spec[size_t(k)], c = spec[size_t(k + 1)], den = a - 2 * b + c; return den < 0 ? k + 0.5 * (a - c) / den : double(k); };
        for (int k = std::max(2 + s, int(lo / bin)); k <= std::min(kN / 2 - 3, int(hi / bin)); ++k) {      // k = the higher tone (mark unless reverse)
            const int a = peak(k), b = peak(k - s); if (a != k) continue;                                     // only real peaks
            const double pa = spec[size_t(a)], pb = spec[size_t(b)], w = std::min(pa, pb) / floor;
            if (w < 6.0 || std::min(pa, pb) < 0.15 * std::max(pa, pb)) continue;                              // both tones clearly up, and of similar strength
            if (w > best) { best = w; const double hi_hz = interp(a) * bin, lo_hz = interp(b) * bin; mark = o.reverse ? lo_hz : hi_hz; (void)lo_hz; }
        }
        return best;
    }
    void look() {                                                                          // every kN/2 decimated samples (~0.17 s)
        std::vector<std::complex<double>> a(kN); for (int i = 0; i < kN; ++i) a[size_t(i)] = double(fbuf[size_t(i)]) * (0.5 - 0.5 * std::cos(2 * kPi * i / (kN - 1)));
        fft(a); if (spec.empty()) spec.assign(kN / 2, 0.0);
        for (int k = 0; k < kN / 2; ++k) spec[size_t(k)] = 0.6 * spec[size_t(k)] + 0.4 * std::norm(a[size_t(k)]);   // a burst shows within ~0.5 s
        const double dt = double(kN / 2) / frate, span = o.shift_hz + 60;
        double m_here = 0; const double here = locked ? best_pair(o.mark_hz - 25 + (o.reverse ? o.shift_hz : 0), o.mark_hz + 25 + (o.reverse ? o.shift_hz : 0), m_here) : 0;   // our pair, by its higher tone
        if (here > 0) {                                                                      // follow a real drift only: the median of 7 looks (~1.2 s), 10 Hz or more
            quiet_s = 0; seen.push_back(m_here); if (seen.size() > 7) seen.erase(seen.begin());
            if (seen.size() == 7) { std::vector<double> v = seen; std::nth_element(v.begin(), v.begin() + 3, v.end()); if (std::abs(v[3] - o.mark_hz) >= 10) { tune(v[3]); seen.clear(); } }
        }
        else {
            quiet_s += dt;
            if (!locked || (o.hop && quiet_s >= o.hold_s)) {                                            // nothing on our pair for a while: the strongest one allowed
                const double lo = o.pin_hz > 0 ? o.pin_hz - span : o.search_lo, hi = o.pin_hz > 0 ? o.pin_hz + span : o.search_hi;
                double m = 0; if (best_pair(lo, hi, m) > 0) { tune(m); locked = true; quiet_s = 0; seen.clear(); replay = true; }
            }
        }
        publish();
    }
    void feed_find(const float* x, size_t n) {
        for (size_t i = 0; i < n; ++i) { facc += x[i]; if (++fcnt < fd) continue; fbuf.push_back(float(facc / fd)); facc = 0; fcnt = 0;
            if (fbuf.size() >= size_t(kN)) { look(); fbuf.erase(fbuf.begin(), fbuf.begin() + kN / 2); } }
    }
    void reset() { for (auto& a : lp) a[0] = a[1] = {0, 0}; phase[0] = phase[1] = 0; count = 0; env_m = env_s = d = prev_d = 0; state = IDLE; t = 0; figures = false; errors = 0; present = false; avg_hi = avg_lo = 0; }
    void emit(int code, std::string& out) {
        if (code == 31) { figures = false; return; } if (code == 27) { figures = true; return; }
        const char c = ita2_char(code, figures);
        if (code == 4 && o.usos) figures = false;                     // unshift on space
        if (c == '\n') out.push_back('\n'); else if (c == '\r' || c == 0 || c == 7) return; else out.push_back(c);
    }
    void decision(std::string& out) {                            // called at the decision rate
        const double sum = env_m + env_s; hi = std::max(env_m, env_s); lo = std::min(env_m, env_s);
        avg_hi = 0.995 * avg_hi + 0.005 * hi; avg_lo = 0.995 * avg_lo + 0.005 * lo;
        present = avg_hi > 1e-6 && avg_hi / std::max(avg_lo, 1e-3 * avg_hi) > o.min_ratio;
        prev_d = d; d = sum > 1e-12 ? (env_m - env_s) / sum : 0.0;                  // +1 = mark, -1 = space
        if (!present) { state = IDLE; return; }
        if (state == IDLE) { if (prev_d > 0.0 && d <= 0.0) { state = FRAME; t = 0; } return; }   // a mark -> space edge is the start of a character
        ++t;
        auto at = [&](double bits_from_start) { return t == long(std::lround(bits_from_start * T)); };
        if (at(0.5)) { if (d > 0) { state = IDLE; ++errors; } return; }                                  // the start bit must still be space half a bit later
        for (int k = 0; k < 5; ++k) if (at(1.5 + k)) bits[k] = d > 0 ? 1 : 0;
        if (at(6.5)) {
            if (d > 0) { int code = 0; for (int k = 0; k < 5; ++k) code |= bits[k] << k; emit(code, out); } else ++errors;     // the stop bit must be mark
        }
        if (t >= long(std::lround(7.0 * T))) state = IDLE;
    }
    void audio(const float* x, size_t n, std::string& out) {
        if (o.auto_find) {
            hist.insert(hist.end(), x, x + n); const size_t keep = size_t(4.0 * o.sample_rate); if (hist.size() > keep) hist.erase(hist.begin(), hist.end() - long(keep));
            feed_find(x, n);
            if (replay) { replay = false; const std::vector<float> h = hist; demod(h.data(), h.size(), out); return; }   // includes this chunk
        }
        demod(x, n, out);
    }
    void demod(const float* x, size_t n, std::string& out) {
        for (size_t i = 0; i < n; ++i) {
            for (int r = 0; r < 2; ++r) {
                const std::complex<double> m = double(x[i]) * std::polar(1.0, -phase[r]); phase[r] += step[r]; if (phase[r] > 2 * kPi) phase[r] -= 2 * kPi;
                lp[r][0] += alpha * (m - lp[r][0]); lp[r][1] += alpha * (lp[r][0] - lp[r][1]);
            }
            if (++count == D) { count = 0; env_m = std::abs(lp[0][1]); env_s = std::abs(lp[1][1]); decision(out); }
        }
    }
};
RttyDecoder::RttyDecoder(RttyOptions o) : p_(std::make_unique<Impl>(o)) {}
RttyDecoder::~RttyDecoder() = default;
void RttyDecoder::process(const float* a, size_t n, std::string& out) { p_->audio(a, n, out); }
void RttyDecoder::reset() { p_->reset(); }
bool RttyDecoder::signal_present() const { return p_->present; }
size_t RttyDecoder::framing_errors() const { return p_->errors; }
std::string RttyDecoder::status() const {
    char b[160]; const auto& o = p_->o;
    if (o.auto_find && !p_->locked) std::snprintf(b, sizeof b, "RTTY: looking for a %.0f Hz pair%s", o.shift_hz, o.pin_hz > 0 ? " near the click" : "");
    else if (!p_->present) std::snprintf(b, sizeof b, "RTTY: no signal on %.0f Hz%s", o.mark_hz, o.auto_find ? (o.pin_hz > 0 ? " (picked)" : " (auto)") : "");
    else std::snprintf(b, sizeof b, "RTTY %.2f baud, %.0f Hz shift, mark %.0f Hz%s: %zu framing errors", o.baud, o.shift_hz, o.mark_hz, o.auto_find ? (o.pin_hz > 0 ? " (picked)" : " (auto)") : "", p_->errors);
    return b;
}

std::vector<float> synth_rtty(const std::string& text, double mark, double shift, double baud, double fs, double amp, double lead_s, bool reverse) {
    const double space = reverse ? mark + shift : mark - shift; std::vector<int> bitstream;                 // 1 = mark, 0 = space (one entry per bit; stop bit = 1.5 entries handled by timing)
    struct Sym { int bit; double len; }; std::vector<Sym> syms; syms.push_back({1, lead_s * baud}); bool figs = false, first = true;
    auto send = [&](int code) { syms.push_back({0, 1.0}); for (int k = 0; k < 5; ++k) syms.push_back({(code >> k) & 1, 1.0}); syms.push_back({1, 1.5}); };
    for (char c : text) {
        bool need_figs = false; const int code = ita2_code(c, &need_figs); if (code < 0) continue;
        if (c != ' ' && c != '\n' && c != '\r') { if (first || need_figs != figs) { send(need_figs ? 27 : 31); figs = need_figs; } }
        else if (c == ' ' || c == '\n') { /* letters/figures independent */ }
        send(code); first = false;
    }
    syms.push_back({1, 2.0});
    std::vector<float> out; double ph = 0; double acc_t = 0;
    for (const auto& s : syms) {
        const size_t n = size_t(s.len * fs / baud); const double w = 2 * kPi * (s.bit ? mark : space) / fs;
        for (size_t i = 0; i < n; ++i) { out.push_back(float(amp * std::sin(ph))); ph += w; } (void)acc_t;
    }
    return out;
}
}  // namespace fireside::decode
