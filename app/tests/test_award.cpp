// The DXCC entity of a callsign (exact calls, portable calls, WAE-only entities) and the "new DXCC / continent / zone / grid" tags built from the user's log.
#include "fireside/award.h"
#include "fireside/dxcc.h"
#include "test_util.h"
using namespace fireside;

TEST(dxcc_entity_counts_calls_as_a_logger_does) {
    auto ent = [](const char* c) { return decode::dxcc_entity(c); };
    CHECK(ent("M0OML").ok && ent("M0OML").dxcc == "England" && ent("M0OML").cont == "EU" && ent("M0OML").cq == 14 && ent("M0OML").itu == 27);
    CHECK_EQ(ent("gm4abc").dxcc, std::string("Scotland"));                                     // lower case is fine
    CHECK_EQ(ent("IT9ABC").dxcc, std::string("Italy"));                                        // Sicily is a WAE entity only: it counts for Italy
    CHECK_EQ(ent("TA1ABC").dxcc, std::string("Asiatic Turkey")); CHECK_EQ(ent("TA1ABC").cont, std::string("EU"));   // ...but keeps its own continent
    CHECK_EQ(ent("EA8/G4ABC").dxcc, std::string("Canary Islands")); CHECK_EQ(ent("G4ABC/EA8").dxcc, std::string("Canary Islands")); CHECK_EQ(ent("EA8/G4ABC").cont, std::string("AF"));
    CHECK_EQ(ent("G4ABC/P").dxcc, std::string("England")); CHECK_EQ(ent("W1AW/4").dxcc, std::string("United States")); CHECK_EQ(ent("G4ABC/QRP").dxcc, std::string("England"));
    CHECK_EQ(ent("KH6ABC").dxcc, std::string("Hawaii"));
    CHECK_EQ(ent("3D2CCC").dxcc, std::string("Conway Reef")); CHECK_EQ(ent("3D2ABC").dxcc, std::string("Fiji"));   // an exact-call entry beats its prefix
    CHECK_EQ(ent("4U0ITU").dxcc, std::string("ITU HQ"));
    CHECK_EQ(ent("KG4AB").dxcc, std::string("Guantanamo Bay")); CHECK_EQ(ent("KG4R").dxcc, std::string("United States"));   // Guantanamo: KG4 + 2 letters only
    CHECK_EQ(ent("KG4ABC").dxcc, std::string("United States")); CHECK_EQ(ent("KG4R/P").dxcc, std::string("United States")); CHECK_EQ(ent("KG4AB/P").dxcc, std::string("Guantanamo Bay"));
    CHECK_EQ(ent("KG4/W1ABC").dxcc, std::string("Guantanamo Bay"));                           // operating from Guantanamo
    CHECK(!ent("G4ABC/MM").ok); CHECK(!ent("G4ABC/AM").ok); CHECK(!ent("<...>").ok); CHECK(!ent("").ok); CHECK(!ent("A/B/C/D").ok);
    CHECK(decode::dxcc_lookup("IT9ABC") && std::string(decode::dxcc_lookup("IT9ABC")->name) == "Sicily");         // the PSK Reporter column keeps cty.dat's own name
}
TEST(callsigns_with_a_prefix_no_country_uses_are_spotted) {
    for (const char* bad : {"0J0BQR", "0J0BQR/P", "EA8/0J0BQR", "1Z1ABC"}) CHECK(!decode::callsign_prefix_known(bad));
    for (const char* good : {"M0OML", "3X4U", "1A0KM", "4U1ITU", "3D2CCC", "G4ABC/P", "EA8/G4ABC", "KH6ABC/MM", "<...>", "<PJ4/K1ABC>", "CQ", "RR73", "R-09", "+05", "JA35", "73", "CALL1X", "TNX", ""})
        CHECK(decode::callsign_prefix_known(good));
}
TEST(grid4_and_band_normalising) {
    CHECK_EQ(award::grid4("io92ar"), std::string("IO92")); CHECK_EQ(award::grid4("JN58"), std::string("JN58"));
    for (const char* bad : {"", "IO9", "RR73", "SS12", "IOAB", "73"}) CHECK_EQ(award::grid4(bad), std::string(""));
    CHECK_EQ(award::norm_band(" 20M "), std::string("20m"));
}
TEST(worked_index_tags_the_most_valuable_new_thing) {
    award::WorkedIndex w; award::Options o;
    w.add("DL2AL", "20m", "JN58"); w.add("G4ABC", "40M", "IO91ab"); w.add("F5XYZ", "40m", ""); w.add("PA4PS", "20m", "JO22");
    CHECK_EQ(w.qsos(), size_t(4)); CHECK_EQ(w.dxcc_count(), size_t(4)); CHECK_EQ(w.grid_count(), size_t(3));
    CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewDxcc));                         // Japan: never worked
    CHECK_EQ(w.tag("DL9XX", "40m", "JN58", o), int(award::kNewDxccBand));                     // Germany on 20 m only
    CHECK_EQ(w.tag("DL9XX", "20m", "JO40", o), int(award::kNewGrid));                         // Germany on 20 m done; JO40 is new
    CHECK_EQ(w.tag("DL9XX", "20m", "JN58", o), int(award::kNone));
    CHECK_EQ(w.tag("DL9XX", "20m", "", o), int(award::kNone));                                // no grid sent: nothing to say about grids
    CHECK_EQ(w.tag("DL9XX", "20m", "RR73", o), int(award::kNone));
    o.grid_band = true; CHECK_EQ(w.tag("G4ZZZ", "40m", "JN58", o), int(award::kNewGridBand)); o.grid_band = false;
    o.dxcc = false; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewDxccBand));   // each tag can be turned off
    o.dxcc_band = false; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewCont));   // Asia: a new continent
    o.cont = false; o.cq = true; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewCq));
    o.cq = false; o.itu = true; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewItu));
    o.itu = false; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNewGrid));
    o.grid = false; CHECK_EQ(w.tag("JA1ABC", "20m", "PM95", o), int(award::kNone));
    CHECK_EQ(w.tag("G4ABC/MM", "20m", "", award::Options()), int(award::kNone));             // no entity, no grid: no tag
    w.add("JA1ABC", "20m", "PM95"); CHECK_EQ(w.tag("JA2XYZ", "20m", "PM95", award::Options()), int(award::kNone));   // logging updates the index at once
    w.clear(); CHECK_EQ(w.qsos(), size_t(0));
    CHECK_EQ(std::string(award::tag_text(award::kNewDxcc)), std::string("NEW DXCC")); CHECK_EQ(std::string(award::tag_text(99)), std::string(""));
    for (int t = 0; t <= 9; ++t) CHECK(std::string(award::tag_text(t)).size() <= 15);          // fits the decoder's tag column
}
TEST(confirmed_dxcc_counts_lotw_and_cards_only_and_the_rest_is_needed) {
    CHECK(award::qsl_received("Y")); CHECK(award::qsl_received("y"));
    for (const char* no : {"N", "R", "I", "V", "", "YES"}) CHECK(!award::qsl_received(no));     // "R" = requested (pending): not confirmed
    award::ConfirmedDxcc c;
    CHECK(c.needed("DL2AL")); CHECK_EQ(c.count(), size_t(0));                                // nothing confirmed yet: every known entity is needed
    c.add("DL2AL"); c.add("DK0ULR"); c.add("IT9ABC");                                        // Germany twice, Sicily counts for Italy
    CHECK_EQ(c.count(), size_t(2));
    CHECK(!c.needed("DL9XX")); CHECK(!c.needed("I2IFT")); CHECK(!c.needed("DL9XX/P"));
    CHECK(c.needed("JA1ABC")); CHECK(c.needed("EA8/DL9XX"));                                  // Canary Islands, not Germany
    CHECK(!c.needed("0J0BQR")); CHECK(!c.needed("G4ABC/MM"));                                 // no entity: never "needed"
}
TEST(confirmed_dxcc_by_band_for_the_new_band_hunt) {
    award::ConfirmedDxcc c; c.add("DL2AL", "20M"); c.add("F5XYZ", "40m"); c.add("G4ABC");   // a QSO with no band still confirms the entity
    CHECK(!c.needed_on_band("DL9XX", "20m")); CHECK(c.needed_on_band("DL9XX", "40m"));     // ADIF band case does not matter
    CHECK(c.needed_on_band("F4ABC", "20m")); CHECK(!c.needed_on_band("F4ABC", "40m"));
    CHECK(c.needed_on_band("JA1ABC", "20m"));                                               // not confirmed at all: needed on every band too
    CHECK(c.needed_on_band("G4XYZ", "20m")); CHECK(!c.needed("G4XYZ"));                     // confirmed, band unknown: not counted for any band
    CHECK(!c.needed_on_band("DL9XX", "")); CHECK(c.has_bands());
    award::ConfirmedDxcc nb; nb.add("DL2AL"); CHECK(!nb.has_bands());                                                   // outside the bands: never
}
TEST(an_exact_cty_entry_gives_way_to_the_grid_sent_on_air) {   // 2026-12-13: EA4HUK (cty.dat: Ceuta & Melilla) in IN80, Madrid, hunted as a new band
    CHECK_EQ(decode::dxcc_entity("EA4HUK").dxcc, std::string("Ceuta & Melilla"));                   // no grid: cty.dat as it is
    CHECK_EQ(decode::dxcc_entity("EA4HUK", "IN80").dxcc, std::string("Spain"));                     // at home in Madrid
    CHECK_EQ(decode::dxcc_entity("EA4HUK", "IM75").dxcc, std::string("Ceuta & Melilla"));           // operating from Ceuta
    CHECK_EQ(decode::dxcc_entity("EA5ASQ", "IM75").dxcc, std::string("Spain"));                      // an ordinary call: the grid never moves it
    award::ConfirmedDxcc c; c.add("EA5ASQ", "20m");
    CHECK(!c.needed_on_band("EA4HUK", "20m", "IN80")); CHECK(c.needed_on_band("EA4HUK", "20m", "IM75"));
}
TEST(the_hunt_only_takes_plausible_callsigns) {
    for (const char* ok : {"7Q7AB", "EA4HUK", "G4ABC/P", "EA8/G4ABC", "G4ABC/EA8", "K1ABC/7", "VP2V/K1ABC", "M0OML", "3DA0AB", "JA1ABC/QRP", "KG4AB"})
        { if (!decode::callsign_plausible(ok)) std::printf("  refused %s\n", ok); CHECK(decode::callsign_plausible(ok)); }
    for (const char* bad : {"7Q05SYS10S/", "7Q05SYS10S", "G4ABC/", "/G4ABC", "GB2025ABC", "0J0BQR", "A1", "<...>", "K1ABCDE", "G4ABC/P/P/P"})
        { if (decode::callsign_plausible(bad)) std::printf("  took %s\n", bad); CHECK(!decode::callsign_plausible(bad)); }
}
