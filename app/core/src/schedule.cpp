#include "fireside/schedule.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>

#include "fireside/bandplan.h"
#include "fireside/logbook.h"

namespace fireside::schedule {
namespace {
std::string upper(std::string s) { for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c))); return s; }
std::string lower(std::string s) { for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v; std::string cur;
    for (char c : s) { if (c == sep) { v.push_back(cur); cur.clear(); } else cur += c; }
    v.push_back(cur); return v;
}
bool hhmm(const std::string& s, int& min) {                       // "6:00", "06:00", "0600"
    int h = -1, m = -1;
    const size_t c = s.find(':');
    try {
        if (c != std::string::npos) { if (c == 0 || c > 2 || s.size() != c + 3) return false; h = std::stoi(s.substr(0, c)); m = std::stoi(s.substr(c + 1)); }
        else if (s.size() == 4) { h = std::stoi(s.substr(0, 2)); m = std::stoi(s.substr(2)); }
        else return false;
    } catch (...) { return false; }
    for (char ch : s) if (!std::isdigit(static_cast<unsigned char>(ch)) && ch != ':') return false;
    if (h < 0 || m < 0 || m > 59 || h > 24 || (h == 24 && m != 0)) return false;
    min = h * 60 + m; if (min == 24 * 60) min = 0; return true;
}
bool duration(const std::string& s, int& secs) {                  // "4m", "90s", "1h", "5" (minutes)
    if (s.empty()) return false;
    char unit = 'm'; std::string n = s;
    if (std::isalpha(static_cast<unsigned char>(s.back()))) { unit = char(std::tolower(static_cast<unsigned char>(s.back()))); n = s.substr(0, s.size() - 1); }
    if (n.empty()) return false;
    for (char ch : n) if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
    const long v = std::stol(n); if (v > 24 * 3600) return false;
    if (unit == 's') secs = int(v); else if (unit == 'm') secs = int(v * 60); else if (unit == 'h') secs = int(v * 3600); else return false;
    return true;
}
std::string band_name(std::string b) {                            // "20", "20m", "20M" -> "20m"
    b = lower(b); if (!b.empty() && b.back() != 'm') b += 'm';
    return b;
}
const char* kAutos[] = {"seq", "needed", "cq", "attended", "clear", "atu", "hunt", "hunt_band"};
std::string mm(int m) { char b[16]; std::snprintf(b, sizeof b, "%02d:%02d", m / 60, m % 60); return b; }
}  // namespace

double dial_hz(const Pair& p) {
    for (const auto& m : bandplan::marks_between(1.0e6, 60.0e6))
        if (upper(m.label) == upper(p.mode) && logbook::band_for_hz(m.hz) == lower(p.band)) return m.hz;
    return 0;
}

Parsed parse(const std::string& text) {
    Parsed out; std::istringstream in(text); std::string raw; int ln = 0;
    while (std::getline(in, raw)) {
        ++ln;
        const size_t hash = raw.find('#'); std::string s = hash == std::string::npos ? raw : raw.substr(0, hash);
        std::istringstream ts(s); std::vector<std::string> tok; std::string t; while (ts >> t) tok.push_back(t);
        if (tok.empty()) continue;
        auto err = [&](const std::string& why) { out.errors.push_back("line " + std::to_string(ln) + ": " + why); };
        Rule r; r.line = ln;
        { std::string joined; for (size_t i = 0; i < tok.size(); ++i) joined += (i ? " " : "") + tok[i]; r.text = joined; }
        size_t i = 0;
        const auto w = split(tok[i++], '-');
        if (w.size() != 2 || !hhmm(w[0], r.start_min) || !hhmm(w[1], r.end_min)) { err("the time window should look like 06:00-15:00, not \"" + tok[0] + "\""); continue; }
        if (i < tok.size() && upper(tok[i]) == "UTC") { r.utc = true; ++i; }
        if (i >= tok.size()) { err("modes and bands are missing (e.g. FT8,FT4 20m,40m)"); continue; }
        std::vector<std::string> modes, bands; bool bad = false;
        if (i < tok.size()) for (const auto& m : split(tok[i++], ',')) { const std::string u = upper(m); if (u != "FT8" && u != "FT4") { err("mode \"" + m + "\": FT8 or FT4 only"); bad = true; break; } modes.push_back(u); }
        if (bad) continue;
        if (i >= tok.size()) { err("the bands are missing (e.g. 10m,12m)"); continue; }
        for (const auto& b : split(tok[i++], ',')) {
            const std::string bn = band_name(b);
            if (b.empty() || bn.size() < 2) { err("band \"" + b + "\" is not a band"); bad = true; break; }
            bands.push_back(bn);
        }
        if (bad) continue;
        for (; i < tok.size(); ++i) {
            const std::string k0 = lower(tok[i]);
            if (k0 == "stay") { r.stay = true; continue; }
            const size_t eq = k0.find('='); if (eq == std::string::npos || eq == 0) { err("\"" + tok[i] + "\" is not a setting (name=value)"); bad = true; break; }
            const std::string k = k0.substr(0, eq), v = k0.substr(eq + 1);
            if (k == "quiet") {
                const auto qv = split(v, '/'); int n = -1;
                try { size_t used = 0; n = std::stoi(qv[0], &used); if (used != qv[0].size()) n = -1; } catch (...) { n = -1; }
                if (n < 1 || n > 1000 || qv.size() > 2 || (qv.size() == 2 && !duration(qv[1], r.window_s))) { err("quiet= should be like quiet=6/4m (6 stations in 4 minutes)"); bad = true; break; }
                r.quiet_n = n;
            } else if (k == "window") { if (!duration(v, r.window_s)) { err("window= should be like window=4m"); bad = true; break; } }
            else if (k == "min") { if (!duration(v, r.min_s)) { err("min= should be like min=6m"); bad = true; break; } }
            else if (k == "power") {
                double p = -1; try { size_t used = 0; p = std::stod(v, &used); if (used != v.size()) p = -1; } catch (...) { p = -1; }
                if (!(p > 0 && p <= 200)) { err("power= should be watts, like power=40"); bad = true; break; }
                r.power_w = p;
            } else if (std::find(std::begin(kAutos), std::end(kAutos), k) != std::end(kAutos)) {
                if (v != "1" && v != "0" && v != "on" && v != "off") { err(k + "= should be 1 or 0"); bad = true; break; }
                const bool on = v == "1" || v == "on";
                auto it = std::find_if(r.autos.begin(), r.autos.end(), [&](const auto& a) { return a.first == k; });
                if (it != r.autos.end()) it->second = on; else r.autos.push_back({k, on});
            } else { err("unknown setting \"" + k + "\" (known: quiet min window stay power seq needed cq attended clear atu hunt hunt_band)"); bad = true; break; }
        }
        if (bad) continue;
        if (r.window_s < 30) { err("the quiet window must be at least 30 s"); continue; }
        std::vector<std::string> unknown;
        for (const auto& b : bands) for (const auto& m : modes) { const Pair p{b, m}; if (dial_hz(p) > 0) r.pairs.push_back(p); else unknown.push_back(b + " " + m); }
        for (const auto& u : unknown) out.errors.push_back("line " + std::to_string(ln) + ": no dial frequency for " + u + " (left out)");
        if (r.pairs.empty()) { err("no band/mode pair it can tune to"); continue; }
        out.rules.push_back(std::move(r));
    }
    return out;
}

bool in_window(const Rule& r, int m) {
    if (r.start_min == r.end_min) return true;                                     // all day
    if (r.start_min < r.end_min) return m >= r.start_min && m < r.end_min;
    return m >= r.start_min || m < r.end_min;                                       // past midnight
}
int active_rule(const Parsed& p, int local_min, int utc_min) {
    for (size_t i = 0; i < p.rules.size(); ++i) if (in_window(p.rules[i], p.rules[i].utc ? utc_min : local_min)) return int(i);
    return -1;
}
std::string describe(const Rule& r) {
    std::string s = mm(r.start_min) + "-" + mm(r.end_min) + (r.utc ? " UTC" : "") + ": ";
    for (size_t i = 0; i < r.pairs.size(); ++i) s += (i ? ", " : "") + r.pairs[i].band + " " + r.pairs[i].mode;
    if (r.stay || r.pairs.size() == 1) s += " (stay)";
    else s += " (quiet < " + std::to_string(r.quiet_n) + " stations in " + std::to_string(r.window_s / 60) + " min, at least " + std::to_string(r.min_s / 60) + " min on each)";
    return s;
}

void Planner::set_rules(Parsed p) {
    std::string keep; if (const Rule* r = current()) keep = r->text;
    p_ = std::move(p);
    int same = -1; for (size_t i = 0; i < p_.rules.size(); ++i) if (!keep.empty() && p_.rules[i].text == keep) same = int(i);
    if (same >= 0) { rule_ = same; return; }                                       // the active rule is unchanged: carry on where it is
    rule_ = -1; pair_ = -1; quiet_.clear(); bad_.clear(); hold_until_ = 0;          // changed or gone: the next step starts afresh
}
int Planner::next_pair(int from) const {
    const Rule* r = current(); if (!r) return -1;
    const int n = int(r->pairs.size());
    for (int k = 1; k <= n; ++k) { const int j = ((from < 0 ? -1 : from) + k) % n; if (!bad_[size_t(j)]) return j; }
    return -1;
}
void Planner::moved(double now_s, int pair) { if (pair >= 0) pair_ = pair; arrived_ = now_s; }
void Planner::failed(int pair) { if (pair >= 0 && pair < int(bad_.size())) bad_[size_t(pair)] = true; }

Action Planner::step(const Tick& t) {
    const int want = active_rule(p_, t.local_min, t.utc_min);
    if (want != rule_) {
        if (!t.idle) return {};                                                    // never in the middle of a QSO or an over
        if (want < 0) { const int was = rule_; rule_ = -1; pair_ = -1; paused_ = false; return {Action::End, was, -1, "the schedule window ended"}; }
        rule_ = want; paused_ = false; hold_until_ = 0;
        const Rule& r = p_.rules[size_t(want)];
        quiet_.assign(r.pairs.size(), -1); bad_.assign(r.pairs.size(), false);
        const int at = t.on_pair >= 0 && t.on_pair < int(r.pairs.size()) ? t.on_pair : 0;   // already on one of its pairs: start there
        pair_ = at; arrived_ = t.now_s;
        return {Action::Start, want, at, "rule from line " + std::to_string(r.line) + " starts"};
    }
    const Rule* r = current(); if (!r) return {};
    if (paused_ || !t.idle) return {};
    if (t.on_pair != pair_) { paused_ = true; return {Action::None, rule_, -1, "band or mode changed by hand: hopping paused"}; }
    if (r->stay || r->pairs.size() < 2) return {};
    if (t.now_s - arrived_ < r->min_s || t.now_s < hold_until_) return {};
    if (t.stations >= r->quiet_n) { std::fill(quiet_.begin(), quiet_.end(), -1); return {}; }   // busy: stay; the quiet round starts again
    quiet_[size_t(pair_)] = t.stations;
    bool all = true; for (size_t i = 0; i < quiet_.size(); ++i) if (!bad_[i] && quiet_[i] < 0) all = false;
    const std::string here = r->pairs[size_t(pair_)].band + " " + r->pairs[size_t(pair_)].mode + " quiet (" + std::to_string(t.stations) + " stations in " + std::to_string(r->window_s / 60) + " min)";
    if (all) {                                                                     // every pair quiet this round: the busiest, for 15 minutes
        int best = pair_; for (size_t i = 0; i < quiet_.size(); ++i) if (!bad_[i] && quiet_[i] > quiet_[size_t(best)]) best = int(i);
        std::fill(quiet_.begin(), quiet_.end(), -1); hold_until_ = t.now_s + 15 * 60;
        if (best == pair_) return {Action::None, rule_, -1, "every pair is quiet: staying on the busiest, " + here + ", for 15 min"};
        return {Action::Move, rule_, best, "every pair is quiet: going back to the busiest for 15 min"};
    }
    int nx = next_pair(pair_);
    for (int k = 0; nx >= 0 && quiet_[size_t(nx)] >= 0 && k < int(quiet_.size()); ++k) nx = next_pair(nx);   // one not yet tried this round
    if (nx < 0 || nx == pair_) return {};
    return {Action::Move, rule_, nx, here};
}

}  // namespace fireside::schedule
