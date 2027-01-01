// What a decoded station would add to the log: a new DXCC entity, continent, CQ / ITU zone or grid square, overall or on this band. Built from the user's own log
// (Wavelog's QSO list) with the entity worked out from each callsign by the cty.dat table (dxcc.h): Wavelog's QSO records carry no country. Pure: no network, no radio.
#pragma once
#include <cstddef>
#include <set>
#include <string>
#include <vector>
#include <utility>

namespace fireside::award {
// Tag numbers continue the decoder's worked-before tags (0 NEW call, 1 new band/mode, 2 worked); highest value first in this order.
enum Tag { kNone = -1, kNewDxcc = 3, kNewDxccBand = 4, kNewCont = 5, kNewCq = 6, kNewItu = 7, kNewGrid = 8, kNewGridBand = 9 };
struct Options { bool dxcc = true, dxcc_band = true, cont = true, cq = false, itu = false, grid = true, grid_band = false; };   // zones off: cty.dat gives one zone for all of the US, Canada, Russia, Australia...
const char* tag_text(int tag);                  // "NEW DXCC", "DXCC new band"...; also the three worked-before tags; "" for an unknown tag

std::string grid4(const std::string& grid);     // "io92ar" -> "IO92"; "" unless it starts with a valid 4-character locator (RR73 is not a grid)
std::string norm_band(const std::string& band); // "20M" -> "20m"

class WorkedIndex {
public:
    void clear();
    void add(const std::string& call, const std::string& band, const std::string& grid, bool count = true);   // one logged QSO (grid: theirs, any length, may be empty); count=false: worked, but Wavelog will report it (no double count)
    // The best tag the options allow for working this station on this band now, or kNone. grid: the locator they sent ("" when not known).
    int tag(const std::string& call, const std::string& band, const std::string& grid, const Options& o) const;
    size_t qsos() const { return qsos_; }
    size_t dxcc_count() const { return dxcc_.size(); }
    size_t grid_count() const { return grid_.size(); }
    bool worked(const std::string& entity) const { return dxcc_.count(entity); }
    std::vector<std::string> bands_of(const std::string& entity) const { std::vector<std::string> o; for (const auto& b : dxcc_band_) if (b.first == entity && !b.second.empty()) o.push_back(b.second); return o; }
private:
    using Key = std::pair<std::string, std::string>;   // (value, band)
    std::set<std::string> dxcc_, cont_, grid_; std::set<int> cq_, itu_; std::set<Key> dxcc_band_, grid_band_;
    size_t qsos_ = 0;
};

// DXCC entities with a CONFIRMED QSO (LoTW or a paper card received: as for the DXCC award; eQSL and "requested" do not count), from the user's log.
// Entities come from each QSO's callsign by cty.dat, as for WorkedIndex, so a decoded call and a logged one map the same way. needed(): a station whose
// entity is known and not confirmed (worked but unconfirmed is still needed; user 2026-11-29).
class ConfirmedDxcc {
public:
    void clear() { dxcc_.clear(); band_.clear(); }
    void add(const std::string& call, const std::string& band = "", const std::string& grid = "");   // one confirmed QSO (band: its ADIF band, grid: their locator; "" when not known)
    bool needed(const std::string& call, const std::string& grid = "") const;   // grid: the one sent on air, for cty.dat exact entries (dxcc.h)
    bool needed_on_band(const std::string& call, const std::string& band, const std::string& grid = "") const;   // the entity is not confirmed on this band (also true when not confirmed at all)
    size_t count() const { return dxcc_.size(); }
    std::vector<std::string> bands_of(const std::string& entity) const { std::vector<std::string> o; for (const auto& b : band_) if (b.first == entity && !b.second.empty()) o.push_back(b.second); return o; }
    bool has(const std::string& entity) const { return dxcc_.count(entity); }
    bool has_bands() const { return !band_.empty(); }   // false: no confirmed QSO came with a band, so the by-band answer means nothing
private:
    std::set<std::string> dxcc_; std::set<std::pair<std::string, std::string>> band_;
};
}  // namespace fireside::award
