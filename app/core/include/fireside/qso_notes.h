#pragma once
// What a QSO said, for the log's notes, and the day files of every FT8/FT4 decode and over (like WSJT-X's ALL.TXT). Pure: no Qt, no radio.
#include <cstdint>
#include <string>
#include <vector>

namespace fireside::qsonotes {
struct Line { int64_t utc_s = 0; int hz = 0; std::string msg; };   // the slot it went out / was heard in, the audio frequency, the message
std::string format_line(const Line& l);                             // "08:13:00  2630  JI1OYZ M0OML -15"
// One line per message, oldest first. More than max_lines: the first `head`, a "... N lines left out ..." line, then the newest.
std::string notes(const std::vector<Line>& lines, size_t max_lines = 40, size_t head = 8);
}

namespace fireside::alltext {
// "2026-12-03 08:13:15  14.074000  Rx FT8  -20  0.2 1890  M0OML JI1OYZ R-20"  /  "... Tx FT8    0  0.0 2630  JI1OYZ M0OML -15"
std::string rx_line(int64_t slot_utc_s, double dial_hz, const std::string& mode, int snr, double dt, int hz, const std::string& msg);
std::string tx_line(int64_t slot_utc_s, double dial_hz, const std::string& mode, int hz, const std::string& msg);
std::string file_name(int64_t utc_s);                               // the UTC day's file: "2026-12-03.txt"
// The slot a decoder label ("081315") belongs to, on the UTC day of now (or the day before, for a label just after midnight's late decode).
int64_t slot_from_label(const std::string& hhmmss, int64_t now_utc_s);
// Deletes day files ("YYYY-MM-DD.txt") older than keep_days, then the oldest until all together are under max_bytes (today's is kept).
// Returns the names deleted. Other files in dir are never touched.
std::vector<std::string> prune(const std::string& dir, int64_t now_utc_s, int keep_days, uint64_t max_bytes);
}
