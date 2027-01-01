// The band scheduler's file and decisions (user 2026-12-17): fake clock, no radio.
#include "fireside/schedule.h"
#include "test_util.h"
using namespace fireside::schedule;

TEST(schedule_file_parses_rules_settings_and_reports_bad_lines) {
    const Parsed p = parse(
        "# morning: the high bands\n"
        "06:00-15:00  FT8,FT4  10m,12m,15m,30m  quiet=6/4m min=6m  hunt=1 hunt_band=1 seq=1 needed=1 cq=0 power=60\n"
        "\n"
        "18:00-02:00 UTC ft8 40 stay cq=on attended=1   # past midnight, UTC\n"
        "07:00-08:00 PSK31 20m\n"                                     // bad mode
        "25:00-08:00 FT8 20m\n"                                       // bad time
        "09:00-10:00 FT8 20m speed=3\n"                               // unknown setting
        "09:00-10:00 FT8 20m power=x\n"
        "09:00-10:00 FT8\n");                                         // no bands
    CHECK_EQ(p.rules.size(), size_t(2));
    CHECK_EQ(p.errors.size(), size_t(5));
    const Rule& a = p.rules[0];
    CHECK_EQ(a.line, 2); CHECK_EQ(a.start_min, 6 * 60); CHECK_EQ(a.end_min, 15 * 60); CHECK(!a.utc);
    CHECK_EQ(a.quiet_n, 6); CHECK_EQ(a.window_s, 240); CHECK_EQ(a.min_s, 360); CHECK(!a.stay); CHECK(a.power_w == 60);
    CHECK_EQ(a.pairs.size(), size_t(8));                                                         // 4 bands x 2 modes, bands outer
    CHECK(a.pairs[0] == (Pair{"10m", "FT8"})); CHECK(a.pairs[1] == (Pair{"10m", "FT4"})); CHECK(a.pairs[7] == (Pair{"30m", "FT4"}));
    CHECK_EQ(a.autos.size(), size_t(5)); CHECK(a.autos[0].first == "hunt" && a.autos[0].second); CHECK(a.autos[4].first == "cq" && !a.autos[4].second);
    const Rule& b = p.rules[1];
    CHECK(b.utc && b.stay && b.start_min == 18 * 60 && b.end_min == 2 * 60); CHECK(b.pairs.size() == 1 && b.pairs[0] == (Pair{"40m", "FT8"}));
    CHECK(b.power_w < 0);
    CHECK(p.errors[0].rfind("line 5:", 0) == 0); CHECK(p.errors[1].rfind("line 6:", 0) == 0);
    CHECK(dial_hz({"20m", "FT8"}) == 14074000.0); CHECK(dial_hz({"30m", "FT4"}) == 10140000.0); CHECK(dial_hz({"2m", "FT8"}) == 0);
}
TEST(schedule_windows_and_the_first_matching_rule) {
    const Parsed p = parse("06:00-15:00 FT8 20m\n22:00-06:00 FT8 40m\n12:00-13:00 UTC FT8 15m\n00:00-00:00 FT8 17m\n");
    CHECK_EQ(p.rules.size(), size_t(4));
    CHECK_EQ(active_rule(p, 6 * 60, 0), 0); CHECK_EQ(active_rule(p, 15 * 60 - 1, 0), 0);
    CHECK_EQ(active_rule(p, 23 * 60, 0), 1); CHECK_EQ(active_rule(p, 5 * 60, 0), 1);          // past midnight
    CHECK_EQ(active_rule(p, 16 * 60, 12 * 60 + 30), 2);                                        // the UTC rule, by UTC time
    CHECK_EQ(active_rule(p, 16 * 60, 14 * 60), 3);                                             // all day: the fallback
}
namespace {
Tick tk(double s, int pair, int stations, bool idle = true) { Tick t; t.now_s = s; t.local_min = 8 * 60; t.utc_min = 8 * 60; t.idle = idle; t.stations = stations; t.on_pair = pair; return t; }
}
TEST(schedule_hops_on_quiet_bands_after_the_minimum_and_never_mid_qso) {
    Planner pl; pl.set_rules(parse("06:00-15:00 FT8 10m,12m,15m quiet=6/4m min=6m\n"));
    Action a = pl.step(tk(0, -1, 0, false)); CHECK(a.kind == Action::None);                     // a QSO running: not even the start
    a = pl.step(tk(1, -1, 0)); CHECK(a.kind == Action::Start && a.pair == 0); pl.moved(1, a.pair);
    CHECK(pl.step(tk(100, 0, 0)).kind == Action::None);                                         // under 6 minutes: no judgement yet
    CHECK(pl.step(tk(400, 0, 9)).kind == Action::None);                                         // busy: stay
    CHECK(pl.step(tk(500, 0, 2, false)).kind == Action::None);                                  // quiet, but a QSO is on
    a = pl.step(tk(510, 0, 2)); CHECK(a.kind == Action::Move && a.pair == 1); pl.moved(510, 1);
    CHECK(pl.step(tk(600, 1, 0)).kind == Action::None);                                         // the minimum again on the new band
    a = pl.step(tk(900, 1, 4)); CHECK(a.kind == Action::Move && a.pair == 2); pl.moved(900, 2);
    a = pl.step(tk(1300, 2, 1));                                                                 // every pair quiet: back to the busiest (12m, 4)
    CHECK(a.kind == Action::Move && a.pair == 1); pl.moved(1300, 1);
    CHECK(pl.step(tk(1300 + 14 * 60, 1, 0)).kind == Action::None);                              // held there for 15 minutes
    a = pl.step(tk(1300 + 16 * 60, 1, 0)); CHECK(a.kind == Action::Move && a.pair == 2);        // then a new round
}
TEST(schedule_starts_on_a_pair_it_is_already_on_and_pauses_on_a_hand_change) {
    Planner pl; pl.set_rules(parse("06:00-15:00 FT8,FT4 20m quiet=3/4m min=2m\n"));
    Action a = pl.step(tk(0, 1, 0)); CHECK(a.kind == Action::Start && a.pair == 1); pl.moved(0, 1);   // on 20m FT4 already: start there
    a = pl.step(tk(10, -1, 0)); CHECK(a.kind == Action::None && pl.paused());                   // the user tuned elsewhere
    CHECK(pl.step(tk(500, -1, 0)).kind == Action::None);                                        // paused: no moves
    pl.resume(); a = pl.step(tk(510, 1, 0)); CHECK(a.kind == Action::Move && a.pair == 0);
}
TEST(schedule_window_end_reload_and_unreachable_pairs) {
    Planner pl; const std::string f = "06:00-15:00 FT8 10m,12m quiet=3/4m min=1m\n";
    pl.set_rules(parse(f)); Action a = pl.step(tk(0, -1, 0)); pl.moved(0, a.pair);
    pl.set_rules(parse("# a comment added\n" + f)); CHECK_EQ(pl.rule(), 0); CHECK_EQ(pl.pair(), 0);   // the same rule: keeps its place
    pl.set_rules(parse("06:00-15:00 FT8 10m,12m quiet=4/4m min=1m\n")); CHECK_EQ(pl.rule(), -1);       // changed: starts again
    a = pl.step(tk(5, 0, 0)); CHECK(a.kind == Action::Start); pl.moved(5, a.pair);
    pl.failed(1); CHECK(pl.step(tk(200, 0, 0)).kind == Action::None);                           // the only other pair cannot be reached
    Tick late = tk(300, 0, 0); late.local_min = 16 * 60;
    a = pl.step(late); CHECK(a.kind == Action::End); CHECK_EQ(pl.rule(), -1);
    CHECK(pl.step(late).kind == Action::None);
}
