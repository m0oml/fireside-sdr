#include "fireside/calibration.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <sstream>

namespace fireside::cal {
namespace {
bool finite(double v) { return std::isfinite(v); }
double num(const std::string& s, bool& ok) { try { size_t n = 0; const double v = std::stod(s, &n); ok = n == s.size() && std::isfinite(v); return v; } catch (...) { ok = false; return 0; } }
bool good_k(double k) { return k > 1000 && k < 1e7; }
bool good_w(double w) { return w > 0.05 && w <= 150; }
void sort_drive(std::vector<DrivePoint>& d) {
    std::sort(d.begin(), d.end(), [](const DrivePoint& a, const DrivePoint& b) { return a.w < b.w; });
    d.erase(std::unique(d.begin(), d.end(), [](const DrivePoint& a, const DrivePoint& b) { return std::fabs(a.w - b.w) < 1e-9; }), d.end());
}
std::string fmt(double v, int prec) { char b[40]; std::snprintf(b, sizeof b, "%.*f", prec, v); return b; }
// QSettings INI: [band] sections of key=value.
std::map<std::string, std::map<std::string, std::string>> ini(const std::string& text) {
    std::map<std::string, std::map<std::string, std::string>> out; std::istringstream in(text); std::string line, sec;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() > 2 && line.front() == '[' && line.back() == ']') { sec = line.substr(1, line.size() - 2); continue; }
        const auto eq = line.find('='); if (eq == std::string::npos || sec.empty()) continue;
        out[sec][line.substr(0, eq)] = line.substr(eq + 1);
    }
    return out;
}
}  // namespace

Calibration parse(const std::string& text) {
    Calibration c; std::istringstream in(text); std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line); std::string kv; std::map<std::string, std::string> f;
        while (ls >> kv) { const auto eq = kv.find('='); if (eq != std::string::npos) f[kv.substr(0, eq)] = kv.substr(eq + 1); }
        if (f.count("serial")) c.serial = f["serial"];
        if (f.count("written")) c.written_utc = f["written"];
        if (!f.count("band")) continue;
        const int bi = txm::band_from_name(f["band"]); if (bi < 0) continue;
        Band& b = c.bands[size_t(bi)]; bool ok = false;
        if (f.count("drive")) {
            std::istringstream ds(f["drive"]); std::string pt;
            while (std::getline(ds, pt, ',')) { const auto colon = pt.find(':'); if (colon == std::string::npos) continue;
                bool a = false, k = false; const double w = num(pt.substr(0, colon), a), kv2 = num(pt.substr(colon + 1), k);
                if (a && k && good_w(w) && good_k(kv2)) b.drive.push_back({w, kv2}); }
            sort_drive(b.drive);
        }
        if (f.count("scale")) { const double v = num(f["scale"], ok); if (ok && v >= txm::kScaleMin && v <= txm::kScaleMax) b.meter.scale = v; }
        if (b.meter.scale > 0) {
            if (f.count("at")) { const double v = num(f["at"], ok); if (ok && v > 0 && v < 200) b.meter.at_w = v; }
            if (f.count("slope")) { const double v = num(f["slope"], ok); if (ok && v > 0 && v < 0.5) b.meter.slope = v; }
        }
        if (f.count("load_swr")) { const double v = num(f["load_swr"], ok); if (ok && v >= 1.0 && v < 10) b.load_swr = v; }
        if (f.count("smeter_db")) { const double v = num(f["smeter_db"], ok); if (ok && std::fabs(v) < 60) b.smeter_db = v; }
        if (f.count("preamp_db")) { const double v = num(f["preamp_db"], ok); if (ok && std::fabs(v) < 60) b.preamp_db = v; }
        if (f.count("noise")) { const double v = num(f["noise"], ok); if (ok && v < 0 && v > -200) b.noise_dbm = v; }
        if (f.count("noise_pre")) { const double v = num(f["noise_pre"], ok); if (ok && v < 0 && v > -200) b.noise_pre_dbm = v; }
        if (f.count("drive_utc")) b.drive_utc = f["drive_utc"];
        if (f.count("meter_utc")) b.meter_utc = f["meter_utc"];
        if (f.count("meter_how")) b.meter_how = f["meter_how"];
        if (f.count("swr_utc")) b.swr_utc = f["swr_utc"];
        if (f.count("smeter_utc")) b.smeter_utc = f["smeter_utc"];
    }
    return c;
}

std::string to_text(const Calibration& c) {
    std::ostringstream o;
    o << "# Fireside calibration: written by firesidecal only (the app reads it). Edit by hand at your own risk.\n";
    if (!c.serial.empty()) o << "serial=" << c.serial << "\n";
    if (!c.written_utc.empty()) o << "written=" << c.written_utc << "\n";
    for (int bi = 0; bi < txm::kBands; ++bi) {
        const Band& b = c.bands[size_t(bi)]; std::string l;
        if (!b.drive.empty()) { l += " drive="; for (size_t i = 0; i < b.drive.size(); ++i) l += (i ? "," : "") + fmt(b.drive[i].w, 1) + ":" + fmt(b.drive[i].k, 0);
                                if (!b.drive_utc.empty()) l += " drive_utc=" + b.drive_utc; }
        if (b.meter.scale > 0) { l += " scale=" + fmt(b.meter.scale, 4); if (b.meter.at_w > 0) l += " at=" + fmt(b.meter.at_w, 3); if (b.meter.slope > 0) l += " slope=" + fmt(b.meter.slope, 4);
                                 if (!b.meter_how.empty()) l += " meter_how=" + b.meter_how; if (!b.meter_utc.empty()) l += " meter_utc=" + b.meter_utc; }
        if (b.load_swr > 0) { l += " load_swr=" + fmt(b.load_swr, 2); if (!b.swr_utc.empty()) l += " swr_utc=" + b.swr_utc; }
        if (finite(b.smeter_db)) { l += " smeter_db=" + fmt(b.smeter_db, 2); if (finite(b.preamp_db)) l += " preamp_db=" + fmt(b.preamp_db, 2); if (!b.smeter_utc.empty()) l += " smeter_utc=" + b.smeter_utc; }
        if (finite(b.noise_dbm)) l += " noise=" + fmt(b.noise_dbm, 1);
        if (finite(b.noise_pre_dbm)) l += " noise_pre=" + fmt(b.noise_pre_dbm, 1);
        if (!l.empty()) o << "band=" << txm::band_name(bi) << l << "\n";
    }
    return o.str();
}

bool transmit_ready(const Band& b) { for (const auto& p : b.drive) if (good_k(p.k) && good_w(p.w)) return true; return false; }

double k_at(const Band& b, double watts) {
    if (!transmit_ready(b)) return 0;
    const auto& d = b.drive;
    if (!(watts > 0) || watts <= d.front().w) return d.front().k;
    if (watts >= d.back().w) return d.back().k;
    for (size_t i = 1; i < d.size(); ++i) if (watts <= d[i].w) {
        const double t = std::log(watts / d[i - 1].w) / std::log(d[i].w / d[i - 1].w);
        return d[i - 1].k + t * (d[i].k - d[i - 1].k);
    }
    return d.back().k;
}

std::string file_name(const std::string& serial) { return "F5K_" + serial + ".txt"; }

Calibration import_legacy(const std::string& serial, const std::string& drive_text, const std::string& scale_text, const std::string& loadcal_ini,
                          const std::string& smeter_ini, double legacy_w) {
    Calibration c; c.serial = serial;
    {   // tx-drive.txt: "band=40m k=25184"
        std::istringstream in(drive_text); std::string line;
        while (std::getline(in, line)) {
            std::istringstream ls(line); std::string kv; int bi = -1; double k = 0; bool ok = false;
            while (ls >> kv) { const auto eq = kv.find('='); if (eq == std::string::npos) continue;
                if (kv.substr(0, eq) == "band") bi = txm::band_from_name(kv.substr(eq + 1)); else if (kv.substr(0, eq) == "k") k = num(kv.substr(eq + 1), ok); }
            if (bi >= 0 && ok && good_k(k)) { c.bands[size_t(bi)].drive = {{legacy_w, k}}; c.bands[size_t(bi)].drive_utc = "imported"; }
        }
    }
    const auto sc = txm::parse_scale_text(scale_text);
    for (int bi = 0; bi < txm::kBands; ++bi) if (sc[size_t(bi)].scale > 0) { c.bands[size_t(bi)].meter = sc[size_t(bi)]; c.bands[size_t(bi)].meter_how = "imported"; }
    for (auto& [sec, kv] : ini(loadcal_ini)) {
        const int bi = txm::band_from_name(sec); if (bi < 0) continue; Band& b = c.bands[size_t(bi)]; bool ok = false;
        double s5 = 0, s15 = 0; if (kv.count("swr_5w")) s5 = num(kv["swr_5w"], ok); if (!ok) s5 = 0; ok = false; if (kv.count("swr_15w")) s15 = num(kv["swr_15w"], ok); if (!ok) s15 = 0;
        const double s = std::max(s5, s15); if (s >= 1.0 && s < 10) { b.load_swr = s; b.swr_utc = kv.count("utc") ? kv["utc"] : "imported"; }
        ok = false; if (kv.count("noise_dbm")) { const double v = num(kv["noise_dbm"], ok); if (ok) b.noise_dbm = v; }
        ok = false; if (kv.count("noise_preamp_dbm")) { const double v = num(kv["noise_preamp_dbm"], ok); if (ok) b.noise_pre_dbm = v; }
    }
    for (auto& [sec, kv] : ini(smeter_ini)) {
        const int bi = txm::band_from_name(sec); if (bi < 0) continue; Band& b = c.bands[size_t(bi)]; bool ok = false;
        if (kv.count("meter_db")) { const double v = num(kv["meter_db"], ok); if (ok) b.smeter_db = v; }
        ok = false; if (kv.count("preamp_db")) { const double v = num(kv["preamp_db"], ok); if (ok) b.preamp_db = v; }
        if (kv.count("utc")) b.smeter_utc = kv["utc"];
    }
    return c;
}

std::string describe(const Band& b) {
    std::string s;
    if (b.drive.empty()) s += "drive: NOT CALIBRATED";
    else { s += "drive"; for (size_t i = 0; i < b.drive.size(); ++i) s += (i ? ", " : " ") + fmt(b.drive[i].w, 0) + " W " + fmt(b.drive[i].k, 0); }
    if (b.meter.scale > 0) s += "; meter x" + fmt(b.meter.scale, 2) + (b.meter.at_w > 0 ? "@" + fmt(b.meter.at_w, 1) + " W" : "") + (b.meter_how.empty() ? "" : " (" + b.meter_how + ")");
    if (b.load_swr > 0) s += "; load SWR " + fmt(b.load_swr, 2);
    if (finite(b.smeter_db)) s += "; S-meter " + std::string(b.smeter_db >= 0 ? "+" : "") + fmt(b.smeter_db, 1) + " dB";
    return s;
}

}  // namespace fireside::cal
