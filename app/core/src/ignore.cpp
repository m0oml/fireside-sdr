#include "fireside/ignore.h"
#include <cctype>
#include <sstream>
#include "fireside/dxcc.h"
#include "fireside/logbook.h"
#include "fireside/qrz.h"

namespace fireside {
namespace {
std::string upper_call(const std::string& in) { std::string o; for (char c : in) o += char(std::toupper(static_cast<unsigned char>(c))); return o; }
}  // namespace
bool IgnoreList::add_call(const std::string& in) { const std::string c = upper_call(in); if (!logbook::valid_call(c)) return false; calls_.insert(c); return true; }
bool IgnoreList::add_entity(const std::string& name) { const std::string n = decode::dxcc_entity_name(name); if (n.empty()) return false; entities_.insert(n); return true; }
bool IgnoreList::remove_call(const std::string& c) { return calls_.erase(upper_call(c)) > 0; }
bool IgnoreList::remove_entity(const std::string& name) { return entities_.erase(decode::dxcc_entity_name(name)) > 0; }
bool IgnoreList::ignored(const std::string& in, const std::string& grid) const {
    const std::string c = upper_call(in); if (c.empty()) return false;
    if (calls_.count(c) || calls_.count(qrz::base_call(c))) return true;
    if (entities_.empty()) return false;
    const decode::Entity e = decode::dxcc_entity(c, grid.substr(0, 4)); return e.ok && entities_.count(e.dxcc);
}
void IgnoreList::parse(const std::string& text) {
    calls_.clear(); entities_.clear(); std::istringstream in(text); std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.rfind("call ", 0) == 0) add_call(line.substr(5)); else if (line.rfind("entity ", 0) == 0) add_entity(line.substr(7));
    }
}
std::string IgnoreList::text() const { std::string o; for (const auto& c : calls_) o += "call " + c + "\n"; for (const auto& e : entities_) o += "entity " + e + "\n"; return o; }
}  // namespace fireside
