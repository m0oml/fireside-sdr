#pragma once
// The band scheduler (user 2026-12-17): a plain text file, ~/.config/fireside/schedule.txt, that an agent, a script or a text editor can
// change while the app runs. One rule per line:
//
//   06:00-15:00  FT8,FT4  10m,12m,15m,30m  quiet=6/4m min=6m  hunt=1 hunt_band=1 seq=1 needed=1 cq=0 power=60
//   18:00-22:00 UTC  FT8  40m  stay  cq=1 attended=1
//
// Inside a rule's time window the app visits its band/mode pairs in the order written (each band with each mode). A band is quiet when
// fewer than N different stations were decoded in the last M minutes; after at least min= on it, a quiet band gives way to the next pair.
// When every pair was quiet in a round, the busiest one is kept for 15 minutes before trying again. "stay": no hopping.
// The settings (the CAT \set_auto names, plus hunt / hunt_band and power) apply when the rule starts and after each move.
// This file holds only the parsing and the decisions: no radio, no Qt; the app does the moving (gui/Scheduler.cpp).
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace fireside::schedule {

struct Pair { std::string band, mode; };            // "20m", "FT8"
inline bool operator==(const Pair& a, const Pair& b) { return a.band == b.band && a.mode == b.mode; }

struct Rule {
    int line = 0;                                    // 1-based line in the file
    std::string text;                                // the line as written (trimmed): a reload keeps the position when it is unchanged
    int start_min = 0, end_min = 0;                  // minutes after midnight; end < start runs past midnight; start == end: all day
    bool utc = false;                                // times are UTC (default: local time)
    std::vector<Pair> pairs;                         // in visiting order: bands outer, modes inner
    bool stay = false;
    int quiet_n = 5; int window_s = 240; int min_s = 360;
    std::vector<std::pair<std::string, bool>> autos; // in the order written: seq, needed, cq, attended, clear, atu, hunt, hunt_band
    double power_w = -1;                             // FT8/FT4 power; -1 = leave it
};

struct Parsed { std::vector<Rule> rules; std::vector<std::string> errors; };   // errors: "line 3: ..." (the line is skipped)

Parsed parse(const std::string& text);
bool in_window(const Rule& r, int minute_of_day);
int active_rule(const Parsed& p, int local_min, int utc_min);   // first rule whose window holds now; -1 none
double dial_hz(const Pair& p);                                   // the FT8 / FT4 dial frequency of a band (bandplan marks); 0 unknown
std::string describe(const Rule& r);                             // "06:00-15:00: 10m FT8, 10m FT4, ... (quiet < 6 in 4 min, at least 6 min)"

// The decisions, one step at a time (the app calls step() every few seconds).
struct Tick {
    double now_s = 0;                 // a steady clock, seconds
    int local_min = 0, utc_min = 0;   // minutes after midnight
    bool idle = true;                 // no QSO, no over, nothing being answered: the radio may be moved
    int stations = 0;                 // different callsigns decoded on this band/mode in the last window (since arriving)
    int on_pair = -1;                 // the active rule's pair the radio is on now; -1 elsewhere (or no rule)
};
struct Action {
    enum Kind { None, Start, Move, End } kind = None;
    int rule = -1; int pair = -1;     // Start / Move: where to go (pair -1 = stay where it is)
    std::string why;                  // for the log
};
class Planner {
public:
    void set_rules(Parsed p);         // a new file: keeps its place if the active rule's line is unchanged
    Action step(const Tick& t);
    void moved(double now_s, int pair);   // the app went there (Start / Move done)
    void failed(int pair);                // the app could not go there: left out of this rule until it restarts
    void pause() { paused_ = true; }      // moved by hand: no more hopping until the next rule or resume()
    void resume() { paused_ = false; }
    bool paused() const { return paused_; }
    int rule() const { return rule_; }
    int pair() const { return pair_; }
    double arrived_s() const { return arrived_; }
    double hold_until_s() const { return hold_until_; }
    const Parsed& rules() const { return p_; }
    const Rule* current() const { return rule_ >= 0 && rule_ < int(p_.rules.size()) ? &p_.rules[size_t(rule_)] : nullptr; }
private:
    Parsed p_; int rule_ = -1; int pair_ = -1; double arrived_ = 0, hold_until_ = 0; bool paused_ = false;
    std::vector<int> quiet_;          // this round: the stations counted when each pair was left quiet; -1 not yet
    std::vector<bool> bad_;           // pairs the app could not reach
    int next_pair(int from) const;
};

}  // namespace fireside::schedule
