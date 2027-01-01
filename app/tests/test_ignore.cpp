#include "test_util.h"
#include "fireside/ignore.h"

TEST(ignore_list_blocks_calls_and_entities) {
    fireside::IgnoreList l;
    CHECK(l.add_call("tl8gd")); CHECK(!l.add_call("NOTACALL")); CHECK(l.add_entity("central african republic")); CHECK(!l.add_entity("Narnia"));
    CHECK(l.ignored("TL8GD")); CHECK(l.ignored("TL8GD/P")); CHECK(l.ignored("TL8ZZ")); CHECK(!l.ignored("TN8GD"));
    fireside::IgnoreList back; back.parse(l.text() + "junk line\n");
    CHECK(back.text() == l.text());
    CHECK(back.remove_entity("CENTRAL AFRICAN REPUBLIC")); CHECK(!back.ignored("TL8ZZ")); CHECK(back.ignored("TL8GD"));
    CHECK(back.remove_call("tl8gd")); CHECK(!back.remove_call("TL8GD")); CHECK(!back.ignored("TL8GD"));
}
