// RTTY decoder against generated 45.45 baud / 170 Hz shift signals and variants.
#include <cmath>
#include <fstream>
#include "fireside/decode.h"
#include "fireside/dsp.h"
#include "test_util.h"
using namespace fireside::decode;

namespace {
std::string run(const std::vector<float>& x, RttyOptions o = {}, size_t chunk = 4096) { RttyDecoder d(o); std::string out; for (size_t i = 0; i < x.size(); i += chunk) d.process(x.data() + i, std::min(chunk, x.size() - i), out); return out; }
size_t edit(const std::string& a, const std::string& b) {
    std::vector<size_t> p(b.size() + 1), c(b.size() + 1); for (size_t j = 0; j <= b.size(); ++j) p[j] = j;
    for (size_t i = 1; i <= a.size(); ++i) { c[0] = i; for (size_t j = 1; j <= b.size(); ++j) c[j] = std::min({p[j] + 1, c[j - 1] + 1, p[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1)}); std::swap(p, c); }
    return p[b.size()];
}
std::string trim(std::string s) { while (!s.empty() && (s.back() == ' ' || s.back() == '\n')) s.pop_back(); size_t i = 0; while (i < s.size() && s[i] == ' ') ++i; return s.substr(i); }
}  // namespace

TEST(ita2_tables_round_trip) {
    for (char c : std::string("ABCDEFGHIJKLMNOPQRSTUVWXYZ 0123456789-?:$!&#()'\",./;")) { bool f = false; const int code = ita2_code(c, &f); CHECK(code >= 0); CHECK_EQ(ita2_char(code, f), c); }
    bool f = true; CHECK_EQ(ita2_code('E', &f), 1); CHECK(!f); CHECK_EQ(ita2_code('3', &f), 1); CHECK(f); CHECK_EQ(ita2_code('t', &f), 16);   // ITA2, first bit sent = bit 0 CHECK_EQ(ita2_code(' ', &f), 4); CHECK_EQ(ita2_code('\n', &f), 2);   // LF = 01000 as sent
    CHECK_EQ(ita2_code('~', &f), -1); CHECK_EQ(ita2_char(31, false), char(0)); CHECK_EQ(ita2_char(27, true), char(0)); CHECK_EQ(ita2_char(99, false), char(0));
}
TEST(rtty_decodes_clean_text_with_figures) {
    const std::string text = "CQ CQ CQ DE M0OML M0OML K RST 599 QTH LONDON 73";
    CHECK_EQ(trim(run(synth_rtty(text + " ", 2125, 170, 45.45))), text);
}
TEST(rtty_handles_figure_shifts_unshift_on_space_and_newlines) {
    const std::string text = "NAME IS JOHN 1234567890 AGE 42\nQTH: LONDON, UK (G3XYZ)";
    CHECK_EQ(trim(run(synth_rtty(text + " ", 2125, 170, 45.45))), text);
}
TEST(rtty_other_frequencies_shifts_and_bauds) {
    const std::string text = "THE QUICK BROWN FOX JUMPS OVER THE LAZY DOG 0123456789";
    struct Case { double mark, shift, baud; }; for (Case c : {Case{1275, 170, 45.45}, Case{2125, 85, 45.45}, Case{2125, 170, 50.0}, Case{1000, 425, 75.0}, Case{2125, 170, 45.45}}) {
        RttyOptions o; o.mark_hz = c.mark; o.shift_hz = c.shift; o.baud = c.baud;
        CHECK(edit(trim(run(synth_rtty(text + " ", c.mark, c.shift, c.baud), o)), text) <= 1);
    }
}
TEST(rtty_reverse_polarity) {
    const std::string text = "RYRYRY DE M0OML";
    RttyOptions o; o.reverse = true; CHECK_EQ(trim(run(synth_rtty(text + " ", 2125, 170, 45.45, 48000, 0.5, 0.5, true), o)), text);
    CHECK(edit(trim(run(synth_rtty(text + " ", 2125, 170, 45.45, 48000, 0.5, 0.5, true))), text) > 3);                     // without reverse set it is garbage, not silently right
}
TEST(rtty_survives_noise) {
    const std::string text = "CQ CQ DE M0OML K";
    auto x = synth_rtty(text + " ", 2125, 170, 45.45, 48000, 0.5, 1.0);
    for (double rms : {0.3, 0.8}) { auto y = x; add_noise(y, rms, 9); CHECK(edit(trim(run(y)), text) <= (rms < 0.5 ? 0 : 3)); }
}
TEST(rtty_tolerates_a_few_hertz_of_mistuning) {
    const std::string text = "CQ DE M0OML K";
    for (double off : {-10.0, -5.0, 5.0, 10.0}) CHECK(edit(trim(run(synth_rtty(text + " ", 2125 + off, 170, 45.45))), text) <= 1);
}
TEST(rtty_is_independent_of_chunking) {
    auto x = synth_rtty("CQ DE M0OML K 599 ", 2125, 170, 45.45); const auto whole = run(x, {}, x.size());
    for (size_t chunk : {size_t(1), size_t(777), size_t(4800)}) CHECK_EQ(run(x, {}, chunk), whole);
}
TEST(rtty_prints_nothing_for_silence_or_noise_and_reports_status) {
    std::vector<float> silence(48000 * 6, 0.0f); CHECK_EQ(run(silence), std::string());
    std::vector<float> noise(48000 * 20, 0.0f); add_noise(noise, 0.5, 4); CHECK(run(noise).size() <= 3);
    RttyDecoder d; std::string out; auto x = synth_rtty("RYRYRYRYRYRY ", 2125, 170, 45.45, 48000, 0.5, 2.0); d.process(x.data(), x.size(), out); CHECK(d.signal_present()); CHECK_EQ(d.framing_errors(), size_t(0)); CHECK(d.status().find("45.45 baud") != std::string::npos);
    d.reset(); CHECK(!d.signal_present());
}

// 2026-12-12: the tables were bit-reversed and every test used them both ways, so the tests passed and real stations decoded as nonsense.
// This builds the audio from the standard's own bits, in the order sent (bit 1 first): LTRS 11111, T 00001, E 10000, S 10100. Not from our tables.
TEST(rtty_reads_standard_ita2_bits) {
    const double fs = 48000, baud = 45.45, mark = 2125, space = mark - 170; std::vector<float> x; double ph = 0;
    auto tone = [&](bool m, double bits) { const size_t n = size_t(bits * fs / baud); for (size_t i = 0; i < n; ++i) { x.push_back(float(0.5 * std::sin(ph))); ph += 2 * M_PI * (m ? mark : space) / fs; } };
    tone(true, 20);
    for (const char* bits : {"11111", "00001", "10000", "10100", "00001"}) { tone(false, 1); for (const char* c = bits; *c; ++c) tone(*c == '1', 1); tone(true, 1.5); }
    tone(true, 10); CHECK_EQ(trim(run(x)), std::string("TEST"));
}
TEST(rtty_auto_find_locks_onto_a_signal_anywhere_and_reports_it) {
    const std::string text = "CQ TEST DE M0OML M0OML K";
    auto x = synth_rtty(text + " ", 1234, 170, 45.45, 48000, 0.3, 1.5); add_noise(x, 0.2, 5);
    RttyOptions o; o.auto_find = true; o.mark_out = std::make_shared<std::atomic<double>>(0);   // starts on 2125 Hz: nowhere near
    RttyDecoder d(o); std::string out; for (size_t i = 0; i < x.size(); i += 4096) d.process(x.data() + i, std::min<size_t>(4096, x.size() - i), out);
    CHECK(std::abs(o.mark_out->load() - 1234) < 8); CHECK(edit(trim(out), text) <= 2); CHECK(d.status().find("mark 1234 Hz (auto)") != std::string::npos || d.status().find("(auto)") != std::string::npos);
}
TEST(rtty_auto_find_in_lsb_takes_the_lower_audio_tone_as_mark) {
    const std::string text = "TEST DE M0OML";
    auto x = synth_rtty(text + " ", 900, 170, 45.45, 48000, 0.3, 1.5, /*reverse=*/true); add_noise(x, 0.1, 6);   // LSB: space = mark + 170
    RttyOptions o; o.auto_find = true; o.reverse = true; o.mark_out = std::make_shared<std::atomic<double>>(0);
    CHECK(edit(trim(run(x, o)), text) <= 1); CHECK(std::abs(o.mark_out->load() - 900) < 8);
}
TEST(rtty_a_click_picks_the_signal_near_it_not_the_strongest) {
    auto a = synth_rtty("AAAA STRONG ONE AAAA ", 1000, 170, 45.45, 48000, 0.4, 1.5), b = synth_rtty("WEAK STATION HERE ", 2200, 170, 45.45, 48000, 0.15, 1.5);
    if (a.size() < b.size()) a.resize(b.size(), 0.0f); for (size_t i = 0; i < b.size(); ++i) a[i] += b[i]; add_noise(a, 0.05, 7);
    RttyOptions o; o.auto_find = true; o.pin_hz = 2050; o.mark_out = std::make_shared<std::atomic<double>>(0);   // clicked on the weak one's space tone
    CHECK(edit(trim(run(a, o)), "WEAK STATION HERE") <= 1); CHECK(std::abs(o.mark_out->load() - 2200) < 8);
    o.pin_hz = 0; CHECK(edit(trim(run(a, o)), "AAAA STRONG ONE AAAA") <= 2);                                  // no click: the strongest
}
TEST(rtty_auto_off_stays_on_its_signal_through_a_gap) {
    auto x = synth_rtty("FIRST STATION ", 1000, 170, 45.45, 48000, 0.2, 1.5); x.resize(x.size() + 48000 * 6, 0.0f);   // then 6 s quiet (more than the 4 s hold)
    auto b = synth_rtty("OTHER LOUDER ONE ", 2200, 170, 45.45, 48000, 0.4, 0.5); x.insert(x.end(), b.begin(), b.end()); add_noise(x, 0.05, 9);
    RttyOptions o; o.auto_find = true; o.mark_out = std::make_shared<std::atomic<double>>(0);
    const std::string moved = run(x, o);
    CHECK(moved.find("OTHER") != std::string::npos); CHECK(std::abs(o.mark_out->load() - 2200) < 8);       // Auto: moves on
    o.hop = false; const std::string held = run(x, o);
    CHECK(held.find("FIRST") != std::string::npos); CHECK(held.find("OTHER") == std::string::npos); CHECK(std::abs(o.mark_out->load() - 1000) < 8);   // Auto off: stays
}
TEST(rtty_auto_find_prints_nothing_on_noise) {
    std::vector<float> x(48000 * 10, 0.0f); add_noise(x, 0.3, 8); RttyOptions o; o.auto_find = true; o.mark_out = std::make_shared<std::atomic<double>>(0);
    CHECK(run(x, o).size() <= 2); CHECK_EQ(o.mark_out->load(), 0.0);
}
// A contest on 40 m (ON5GQ working ES5JR, 2026-12-12), 27 s of the recording at 12 kHz. Off-air, so not in the repository: skipped when missing.
TEST(rtty_reads_a_real_contest_station) {
    const std::string wav = std::string(FIRESIDE_FT8_DIR) + "/rtty_on5gq_7055.wav";
    if (!std::ifstream(wav).good()) { std::printf("  (skipped: rtty_on5gq_7055.wav is not in this checkout)\n"); return; }
    auto r = fireside::dsp::read_iq_wav(wav, 0, 0); std::vector<float> x; for (auto& v : r.samples) x.push_back(v.real());
    RttyOptions o; o.sample_rate = 12000; o.auto_find = true; o.mark_out = std::make_shared<std::atomic<double>>(0);
    const std::string out = run(x, o);
    CHECK(out.find("TU DE ON5GQ QRZ?") != std::string::npos); CHECK(out.find("ES5JR 599 172 TRC") != std::string::npos); CHECK(std::abs(o.mark_out->load() - 906) < 15);
}
