// The log's QSO notes (messages both ways, one per line) and the day files of every decode (ALL.TXT style), with their pruning.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include "fireside/logbook.h"
#include "fireside/qso_notes.h"
#include "test_util.h"
using namespace fireside;

namespace { const int64_t k0813 = 1795767060 - (1795767060 % 86400) + 8 * 3600 + 13 * 60; }   // 08:13:00 UTC on a day

TEST(qso_notes_one_message_per_line_with_time_and_audio_frequency) {
    std::vector<qsonotes::Line> v{{k0813 - 15, 1890, "M0OML JI1OYZ PM95"}, {k0813, 2630, "JI1OYZ M0OML -15"}, {k0813 + 15, 1890, "M0OML JI1OYZ R-20"}};
    CHECK_EQ(qsonotes::notes(v), std::string("08:12:45  1890  M0OML JI1OYZ PM95\n08:13:00  2630  JI1OYZ M0OML -15\n08:13:15  1890  M0OML JI1OYZ R-20"));
    CHECK_EQ(qsonotes::format_line({k0813, 440, "X"}), std::string("08:13:00   440  X"));
}
TEST(qso_notes_a_long_qso_keeps_its_start_and_end) {
    std::vector<qsonotes::Line> v; for (int i = 0; i < 100; ++i) v.push_back({k0813 + i * 15, 1000, "MSG" + std::to_string(i)});
    const std::string n = qsonotes::notes(v, 40, 8);
    int lines = 1; for (char c : n) lines += c == '\n';
    CHECK_EQ(lines, 40);
    CHECK(n.find("MSG0\n") != std::string::npos); CHECK(n.find("MSG7\n") != std::string::npos); CHECK(n.find("MSG8\n") == std::string::npos);
    CHECK(n.find("... 61 lines left out ...") != std::string::npos);
    CHECK(n.size() >= 5 && n.compare(n.size() - 5, 5, "MSG99") == 0);
}
TEST(qso_notes_go_into_adif_notes) {
    logbook::Qso q; q.call = "JI1OYZ"; q.freq_hz = 14074000; q.mode = "FT8"; q.time_on_utc = k0813; q.notes = "08:13:00  2630  JI1OYZ M0OML -15\n08:13:15  1890  M0OML JI1OYZ R-20";
    const std::string r = logbook::adif_record(q);
    CHECK(r.find("<NOTES:" + std::to_string(q.notes.size()) + ">" + q.notes) != std::string::npos);
    q.notes.clear(); CHECK(logbook::adif_record(q).find("NOTES") == std::string::npos);
}
TEST(alltext_lines_and_slot_labels) {
    CHECK_EQ(alltext::rx_line(k0813 + 15, 14074000, "FT8", -20, 0.2, 1890, "M0OML JI1OYZ R-20"), std::string("2026-11-27 08:13:15   14.074000  Rx FT8   -20  0.2 1890  M0OML JI1OYZ R-20"));
    CHECK_EQ(alltext::tx_line(k0813, 14074000, "FT8", 2630, "JI1OYZ M0OML -15"), std::string("2026-11-27 08:13:00   14.074000  Tx FT8     0  0.0 2630  JI1OYZ M0OML -15"));
    CHECK_EQ(alltext::file_name(k0813), std::string("2026-11-27.txt"));
    CHECK_EQ(alltext::slot_from_label("081315", k0813 + 17), k0813 + 15);
    const int64_t midnight = k0813 - 8 * 3600 - 13 * 60 + 86400;                                 // 00:00:00 the next day
    CHECK_EQ(alltext::slot_from_label("235945", midnight + 2), midnight - 15);                  // the last slot of the day, decoded just after midnight
    CHECK_EQ(alltext::slot_from_label("bad", k0813), k0813);
}
TEST(alltext_prune_keeps_recent_days_under_the_size_cap_and_nothing_else) {
    namespace fs = std::filesystem;
    const fs::path d = fs::temp_directory_path() / ("fireside-alltext-" + std::to_string(::getpid())); fs::remove_all(d); fs::create_directories(d);
    auto put = [&](const std::string& n, size_t bytes) { std::ofstream(d / n) << std::string(bytes, 'x'); };
    for (int day = 10; day <= 27; ++day) put("2026-11-" + std::to_string(day) + ".txt", 1000);
    put("notes.txt", 10); put("2026-11-01.bak", 10);
    const auto gone = alltext::prune(d.string(), k0813, 14, 1u << 30);
    CHECK_EQ(gone.size(), size_t(4));                                                           // 10..13 are older than 14 days (14..27 kept)
    CHECK(!fs::exists(d / "2026-11-13.txt")); CHECK(fs::exists(d / "2026-11-14.txt")); CHECK(fs::exists(d / "notes.txt")); CHECK(fs::exists(d / "2026-11-01.bak"));
    const auto gone2 = alltext::prune(d.string(), k0813, 14, 3500);                            // size cap: the oldest go until under it; today's stays
    CHECK_EQ(gone2.size(), size_t(11)); CHECK(fs::exists(d / "2026-11-27.txt")); CHECK(fs::exists(d / "2026-11-25.txt")); CHECK(!fs::exists(d / "2026-11-24.txt"));
    fs::remove_all(d);
}
