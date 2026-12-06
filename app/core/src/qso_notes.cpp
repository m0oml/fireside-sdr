#include "fireside/qso_notes.h"
#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <regex>

namespace fireside::qsonotes {
std::string format_line(const Line& l) {
    const int64_t d = ((l.utc_s % 86400) + 86400) % 86400;
    char b[32]; std::snprintf(b, sizeof b, "%02d:%02d:%02d  %4d  ", int(d / 3600), int(d / 60 % 60), int(d % 60), l.hz);
    return b + l.msg;
}
std::string notes(const std::vector<Line>& lines, size_t max_lines, size_t head) {
    std::vector<std::string> out;
    if (max_lines < 3) max_lines = 3;
    if (head > max_lines - 2) head = max_lines - 2;
    if (lines.size() <= max_lines) { for (const auto& l : lines) out.push_back(format_line(l)); }
    else {
        const size_t tail = max_lines - head - 1, left = lines.size() - head - tail;
        for (size_t i = 0; i < head; ++i) out.push_back(format_line(lines[i]));
        out.push_back("... " + std::to_string(left) + " lines left out ...");
        for (size_t i = lines.size() - tail; i < lines.size(); ++i) out.push_back(format_line(lines[i]));
    }
    std::string s; for (const auto& o : out) { if (!s.empty()) s += '\n'; s += o; }
    return s;
}
}

namespace fireside::alltext {
namespace {
std::string stamp(int64_t t) {
    const std::time_t tt = std::time_t(t); std::tm g{}; gmtime_r(&tt, &g);
    char b[32]; std::strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &g); return b;
}
std::string row(int64_t slot, double dial_hz, const char* dir, const std::string& mode, int snr, double dt, int hz, const std::string& msg) {
    char b[96]; std::snprintf(b, sizeof b, "%s  %10.6f  %s %-4s %4d %4.1f %4d  ", stamp(slot).c_str(), dial_hz / 1e6, dir, mode.c_str(), snr, dt, hz);
    return b + msg;
}
}
std::string rx_line(int64_t slot, double dial_hz, const std::string& mode, int snr, double dt, int hz, const std::string& msg) { return row(slot, dial_hz, "Rx", mode, snr, dt, hz, msg); }
std::string tx_line(int64_t slot, double dial_hz, const std::string& mode, int hz, const std::string& msg) { return row(slot, dial_hz, "Tx", mode, 0, 0.0, hz, msg); }
std::string file_name(int64_t utc_s) { return stamp(utc_s).substr(0, 10) + ".txt"; }
int64_t slot_from_label(const std::string& l, int64_t now) {
    if (l.size() < 6 || !std::all_of(l.begin(), l.begin() + 6, [](char c) { return c >= '0' && c <= '9'; })) return now;
    const int64_t secs = std::stoi(l.substr(0, 2)) * 3600 + std::stoi(l.substr(2, 2)) * 60 + std::stoi(l.substr(4, 2));
    int64_t t = now - (((now % 86400) + 86400) % 86400) + secs;
    if (t > now + 3600) t -= 86400;                                    // 23:59:45 decoded at 00:00:01
    return t;
}
std::vector<std::string> prune(const std::string& dir, int64_t now, int keep_days, uint64_t max_bytes) {
    namespace fs = std::filesystem;
    std::vector<std::string> gone; std::error_code ec;
    if (!fs::is_directory(dir, ec)) return gone;
    static const std::regex day(R"(\d{4}-\d{2}-\d{2}\.txt)");
    struct F { std::string name; uint64_t size; };
    std::vector<F> files;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string n = e.path().filename().string();
        if (e.is_regular_file(ec) && std::regex_match(n, day)) files.push_back({n, uint64_t(e.file_size(ec))});
    }
    std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.name < b.name; });   // ISO dates: oldest first
    const std::string today = file_name(now), oldest_kept = file_name(now - int64_t(std::max(0, keep_days - 1)) * 86400);
    uint64_t total = 0; for (const auto& f : files) total += f.size;
    for (const auto& f : files) {
        if (f.name == today) continue;
        if (f.name < oldest_kept || total > max_bytes) { if (fs::remove(fs::path(dir) / f.name, ec)) { gone.push_back(f.name); total -= f.size; } }
    }
    return gone;
}
}
