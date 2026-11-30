// The per-radio calibration file (firesidecal writes it, the app reads it): format, drive interpolation by power, and the import of the old files.
#include "fireside/calibration.h"
#include "test_util.h"
using namespace fireside;

TEST(calibration_round_trips_and_drops_nonsense) {
    const std::string text =
        "# comment\nserial=1234-5678\nwritten=2026-11-29T16:00:00Z\n"
        "band=40m drive=20:23000,5:15104,50:22100 drive_utc=2026-11-29T15:00:00Z scale=1.5947 at=18.75 slope=0.0486 meter_how=voltmeter meter_utc=2026-11-29T13:40:00Z "
        "load_swr=1.06 swr_utc=2026-11-29T15:01:00Z smeter_db=2.90 preamp_db=-14.40 smeter_utc=2026-11-29T15:02:00Z noise=-109.0 noise_pre=-122.5\n"
        "band=20m drive=5:abc,20:500,0:20000,20:23258 scale=7 at=12\n"          // junk points, too-small k and a 0 W point dropped; scale out of range dropped (and its at)
        "band=99m drive=20:20000\nnot a line\n";
    const auto c = cal::parse(text);
    CHECK_EQ(c.serial, std::string("1234-5678")); CHECK_EQ(c.written_utc, std::string("2026-11-29T16:00:00Z"));
    const auto& b = c.bands[3];
    CHECK_EQ(b.drive.size(), size_t(3)); CHECK_NEAR(b.drive[0].w, 5, 1e-9); CHECK_NEAR(b.drive[2].w, 50, 1e-9);        // sorted by power
    CHECK_NEAR(b.meter.scale, 1.5947, 1e-9); CHECK_NEAR(b.meter.at_w, 18.75, 1e-9); CHECK_NEAR(b.meter.slope, 0.0486, 1e-9); CHECK_EQ(b.meter_how, std::string("voltmeter"));
    CHECK_NEAR(b.load_swr, 1.06, 1e-9); CHECK_NEAR(b.smeter_db, 2.9, 1e-9); CHECK_NEAR(b.preamp_db, -14.4, 1e-9); CHECK_NEAR(b.noise_dbm, -109.0, 1e-9);
    const auto& t = c.bands[5];
    CHECK_EQ(t.drive.size(), size_t(1)); CHECK_NEAR(t.drive[0].k, 23258, 1e-9); CHECK_EQ(t.meter.scale, 0.0); CHECK_EQ(t.meter.at_w, 0.0);
    CHECK(!cal::transmit_ready(c.bands[0])); CHECK(cal::transmit_ready(b));
    const auto again = cal::parse(cal::to_text(c));                                                  // what is written reads back the same
    CHECK_EQ(cal::to_text(again), cal::to_text(c));
    CHECK_EQ(again.bands[3].drive.size(), size_t(3)); CHECK_EQ(again.bands[3].smeter_utc, std::string("2026-11-29T15:02:00Z"));
    CHECK(cal::to_text(c).find("band=160m") == std::string::npos);                                  // nothing measured: no line
    CHECK_EQ(cal::file_name("1234-5678"), std::string("F5K_1234-5678.txt"));
}

TEST(drive_level_interpolates_by_power_and_never_extrapolates) {
    cal::Band b; b.drive = {{5, 15000}, {20, 23000}, {50, 22000}};
    CHECK_NEAR(cal::k_at(b, 5), 15000, 1e-9); CHECK_NEAR(cal::k_at(b, 20), 23000, 1e-9); CHECK_NEAR(cal::k_at(b, 50), 22000, 1e-9);
    CHECK_NEAR(cal::k_at(b, 10), 15000 + 0.5 * 8000, 1e-6);                                          // half way in log(power) between 5 and 20 W
    CHECK(cal::k_at(b, 30) < 23000 && cal::k_at(b, 30) > 22000);
    CHECK_NEAR(cal::k_at(b, 1), 15000, 1e-9);                                                         // below the lowest point: that point (gives LESS power: the PA's gain falls)
    CHECK_NEAR(cal::k_at(b, 100), 22000, 1e-9);                                                       // above the highest: that point, never extrapolated
    CHECK_NEAR(cal::k_at(b, 0), 15000, 1e-9);
    cal::Band one; one.drive = {{30, 25184}}; CHECK_NEAR(cal::k_at(one, 5), 25184, 1e-9); CHECK_NEAR(cal::k_at(one, 100), 25184, 1e-9);
    CHECK_EQ(cal::k_at(cal::Band{}, 20), 0.0);
}

TEST(calibration_imports_the_old_separate_files) {
    const std::string drive = "band=40m k=25184\nband=20m k=23258\nband=10m k=12\n";                  // 12: not a drive level
    const std::string scale = "band=40m scale=1.5947 at=18.750 slope=0.0486\nband=10m scale=1.4668 at=13.635 slope=0.0573\n";
    const std::string loadcal = "[40m]\ndrive_k=15103.5\nnoise_dbm=-109.00306\nnoise_preamp_dbm=-122.49\nswr_15w=1.06\nswr_5w=1.04\nutc=2026-11-29T13:47:46Z\n\n[10m]\nswr_15w=1.55\nswr_5w=1.55\n";
    const std::string smeter = "[40m]\ngenerator_dbfs=-26.9\nmeter_db=2.9\npreamp_db=-14.4\nutc=2026-11-29T13:46:34Z\n";
    const auto c = cal::import_legacy("1234-5678", drive, scale, loadcal, smeter);
    const auto& b = c.bands[3];
    CHECK_EQ(b.drive.size(), size_t(1)); CHECK_NEAR(b.drive[0].w, 30, 1e-9); CHECK_NEAR(b.drive[0].k, 25184, 1e-9); CHECK_EQ(b.drive_utc, std::string("imported"));
    CHECK_NEAR(b.meter.scale, 1.5947, 1e-9); CHECK_EQ(b.meter_how, std::string("imported"));
    CHECK_NEAR(b.load_swr, 1.06, 1e-9); CHECK_EQ(b.swr_utc, std::string("2026-11-29T13:47:46Z")); CHECK_NEAR(b.noise_dbm, -109.00306, 1e-9);
    CHECK_NEAR(b.smeter_db, 2.9, 1e-9); CHECK_NEAR(b.preamp_db, -14.4, 1e-9);
    CHECK(!cal::transmit_ready(c.bands[9])); CHECK_NEAR(c.bands[9].load_swr, 1.55, 1e-9); CHECK_NEAR(c.bands[9].meter.scale, 1.4668, 1e-9);   // 10 m: meter + SWR, no drive
    CHECK(cal::describe(b).find("drive 30 W 25184") != std::string::npos);
    CHECK(cal::describe(c.bands[0]).find("NOT CALIBRATED") != std::string::npos);
}
