#pragma once
// Stations never to transmit to by itself: callsigns and whole DXCC entities (user 2026-01-01, for scam "DXpeditions" that the hunt would call).
// Text form, one a line: "call TL8GD" / "entity Central African Republic". Pure; the GUI owns the file.
#include <set>
#include <string>

namespace fireside {
class IgnoreList {
public:
    bool add_call(const std::string& call);                    // false: not a callsign
    bool add_entity(const std::string& name);                  // false: no such DXCC entity (any case; stored as cty.dat spells it)
    bool remove_call(const std::string& call);                 // false: was not listed
    bool remove_entity(const std::string& name);
    bool ignored(const std::string& call, const std::string& grid = "") const;   // the call (also its base call), or its entity
    void parse(const std::string& text);                       // replaces the list; unknown lines are skipped
    std::string text() const;
    const std::set<std::string>& calls() const { return calls_; }
    const std::set<std::string>& entities() const { return entities_; }
private:
    std::set<std::string> calls_, entities_;
};
}  // namespace fireside
