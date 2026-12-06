#include "fireside/tx_meter.h"
#include <sstream>
#include <algorithm>
#include <cmath>

namespace fireside::txm {
namespace {
struct Edge { const char* name; double lo, hi; };
constexpr Edge kEdges[kBands] = {{"160m", 1.8e6, 2.0e6}, {"80m", 3.5e6, 4.0e6}, {"60m", 5.1e6, 5.5e6}, {"40m", 7.0e6, 7.3e6}, {"30m", 10.1e6, 10.15e6},
                                 {"20m", 14.0e6, 14.35e6}, {"17m", 18.068e6, 18.168e6}, {"15m", 21.0e6, 21.45e6}, {"12m", 24.89e6, 24.99e6},
                                 {"10m", 28.0e6, 29.7e6}, {"6m", 50.0e6, 54.0e6}};
const TableResult* find(const Decoded& d, const char* name) { for (auto& t : d.tables) if (t.name == name) return &t; return nullptr; }
}  // namespace

const char* band_name(int b) { return b >= 0 && b < kBands ? kEdges[b].name : ""; }
int band_of(double f) { for (int b = 0; b < kBands; ++b) if (f >= kEdges[b].lo && f <= kEdges[b].hi) return b; return -1; }
int band_from_name(const std::string& n) { for (int b = 0; b < kBands; ++b) if (n == kEdges[b].name) return b; return -1; }

PaCal PaCal::from_eeprom(const Decoded& d) {
    PaCal c;
    const TableResult* br = find(d, "PA bridge"); const TableResult* sw = find(d, "PA SWR");
    if (!br || !sw) { c.problem = "the EEPROM decode has no PA bridge / PA SWR table"; return c; }
    if (!br->pointer_ok || !br->checksum_ok || br->has_nan || br->values.size() != size_t(kBands)) { c.problem = "PA bridge table unusable"; return c; }
    if (!sw->pointer_ok || !sw->checksum_ok || sw->has_nan || sw->values.size() != size_t(kBands)) { c.problem = "PA SWR table unusable"; return c; }
    for (int b = 0; b < kBands; ++b) {
        if (br->values[size_t(b)].size() != 6 || sw->values[size_t(b)].empty()) { c.problem = "table row size"; return c; }
        for (int j = 0; j < 6; ++j) c.bridge[size_t(b)][size_t(j)] = br->values[size_t(b)][size_t(j)];
        for (int j = 1; j < 6; ++j) if (!(c.bridge[size_t(b)][size_t(j)] > c.bridge[size_t(b)][size_t(j - 1)])) { c.problem = std::string("PA bridge not increasing on ") + band_name(b); return c; }
        c.rev_corr[size_t(b)] = sw->values[size_t(b)][0];
        if (!(c.rev_corr[size_t(b)] > 0.1 && c.rev_corr[size_t(b)] < 10)) { c.problem = std::string("PA SWR factor implausible on ") + band_name(b); return c; }
    }
    c.valid = true; return c;
}

double watts(const PaCal& c, int band, int adc) {
    if (!c.valid || band < 0 || band >= kBands || adc < 2) return 0.0;
    static const double kP[6] = {1.0, 2.0, 5.0, 10.0, 20.0, 90.0};
    const auto& t = c.bridge[size_t(band)];
    const double v = adc / 4096.0 * 2.5, v2 = v * v;
    int hi = 6; for (int i = 0; i < 6; ++i) if (v < t[size_t(i)]) { hi = i; break; }
    if (hi != 6) {
        const double vl = hi ? t[size_t(hi - 1)] : 0.0, pl = hi ? kP[hi - 1] : 0.0, vh = t[size_t(hi)], ph = kP[hi];
        return pl + (ph - pl) * ((v2 - vl * vl) / (vh * vh - vl * vl));
    }
    const double vl2 = t[4] * t[4], vh2 = t[5] * t[5];            // above the 90 W point: PowerSDR's extrapolation
    if (vl2 == vh2) return 0.0;
    const double a = 70.0 / (vh2 - vl2), b = 90.0 / (a * vh2);
    return a * v2 + b;
}

Reading read(const PaCal& c, int band, int adc_fwd, int adc_rev) {
    Reading r; if (!c.valid || band < 0 || band >= kBands) return r;
    const double raw = watts(c, band, adc_fwd), sc = scale_for(c.scale[size_t(band)], raw);
    r.fwd_w = raw * sc; r.rev_w = watts(c, band, adc_rev) * c.rev_corr[size_t(band)] * sc;
    if ((adc_fwd == 0 && adc_rev == 0) || (r.fwd_w <= 1.0 && r.rev_w <= 1.0)) return r;
    if (r.rev_w >= r.fwd_w) { r.swr = 25.0; return r; }
    const double q = std::sqrt(r.rev_w / r.fwd_w);
    r.swr = std::min(25.0, (1 + q) / (1 - q));
    return r;
}
static double gamma_of(double swr) { return swr > 1.0 ? (swr - 1.0) / (swr + 1.0) : 0.0; }
double swr_less_leak(double swr, double load_swr) {
    if (!(load_swr > 1.0) || !(swr >= 1.0)) return swr;
    const double q = std::max(0.0, gamma_of(swr) - gamma_of(load_swr));
    return std::min(25.0, (1 + q) / (1 - q));
}
Reading less_leak(const Reading& r, double load_swr) {
    if (!(load_swr > 1.0) || !r.swr || !(r.fwd_w > 0)) return r;
    Reading o = r;
    const double q = std::max(0.0, std::sqrt(std::min(1.0, r.rev_w / r.fwd_w)) - gamma_of(load_swr));
    o.rev_w = r.fwd_w * q * q; o.swr = std::min(25.0, (1 + q) / (1 - q));
    return o;
}
double scale_for(const ScaleFix& f, double raw_fwd_w) {
    if (!(f.scale >= kScaleMin && f.scale <= kScaleMax)) return 1.0;
    if (!(f.at_w > 0) || !(f.slope > 0)) return f.scale;
    const double r = std::clamp(raw_fwd_w, 0.5, 150.0);                       // a tiny reading must not blow the factor up
    return std::clamp(f.scale * std::pow(r / f.at_w, -f.slope), kScaleMin, kScaleMax);
}
ScaleTable parse_scale_text(const std::string& text) {
    ScaleTable out{}; std::istringstream in(text); std::string line;
    while (std::getline(in, line)) {
        std::istringstream ls(line); std::string kv; int band = -1; ScaleFix f;
        while (ls >> kv) { const auto eq = kv.find('='); if (eq == std::string::npos) continue;
            const std::string key = kv.substr(0, eq), val = kv.substr(eq + 1);
            try { if (key == "band") band = band_from_name(val); else if (key == "scale") f.scale = std::stod(val); else if (key == "at") f.at_w = std::stod(val); else if (key == "slope") f.slope = std::stod(val); } catch (...) {} }
        if (!(f.at_w > 0 && f.at_w < 200)) f.at_w = 0;
        if (!(f.slope > 0 && f.slope < 0.5)) f.slope = 0;
        if (band >= 0 && f.scale >= kScaleMin && f.scale <= kScaleMax) out[size_t(band)] = f;
    }
    return out;
}
std::string scale_text(const ScaleTable& s) {
    std::ostringstream o; o.setf(std::ios::fixed);
    for (int b = 0; b < kBands; ++b) { const ScaleFix& f = s[size_t(b)]; if (!(f.scale >= kScaleMin && f.scale <= kScaleMax)) continue;
        o.precision(4); o << "band=" << band_name(b) << " scale=" << f.scale;
        if (f.at_w > 0) { o.precision(3); o << " at=" << f.at_w; }
        if (f.slope > 0) { o.precision(4); o << " slope=" << f.slope; }
        o << "\n"; }
    return o.str();
}
}  // namespace fireside::txm
