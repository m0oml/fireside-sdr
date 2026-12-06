// The guided calibration (firesidecal) with scripted answers and a fake radio: what it asks, what it refuses, what it writes, and that it writes nothing
// unless every YES was given.
#include <deque>
#include <string>
#include <vector>
#include "fireside/calwizard.h"
#include "test_util.h"
using namespace fireside;

namespace {
struct ScriptIo : cal::Io {
    std::deque<std::string> answers; std::string log;
    void say(const std::string& l) override { log += l + "\n"; }
    std::string ask(const std::string& p) override { log += p + "\n"; if (answers.empty()) return ""; auto a = answers.front(); answers.pop_front(); return a; }
};
struct FakeRadio : cal::Radio {
    std::string sn = "1234-5678"; double noise_pre = -125; bool smeter_ok = true; int keyed = 0, received = 0; bool rx_open = false, tx_open = false;
    bool stop_after_first_drive = false, fail_20w = false, unkey_fail = false; double raw_scale = 0.6;   // the uncorrected meter reads 60 % of real
    std::vector<std::string> calls;
    std::string serial() override { return sn; }
    bool begin_receive(int ant, std::string*) override { calls.push_back("rx ANT" + std::to_string(ant)); rx_open = true; return true; }
    cal::NoiseReading noise(int b, double) override { ++received; calls.push_back(std::string("noise ") + txm::band_name(b)); return {true, -118, noise_pre, ""}; }
    cal::GenReading smeter(int b, double) override { calls.push_back(std::string("smeter ") + txm::band_name(b)); if (!smeter_ok) return {false, NAN, NAN, "not seen"}; return {true, 2.9, -14.4, ""}; }
    void end_receive() override { rx_open = false; }
    bool begin_transmit(int ant, std::string*) override { calls.push_back("tx ANT" + std::to_string(ant)); tx_open = true; return true; }
    void use_band(int, const cal::Band&) override {}
    cal::DriveReading drive(int b, double, double w) override {
        ++keyed; calls.push_back(std::string("drive ") + txm::band_name(b) + " " + std::to_string(int(w)));
        if (unkey_fail) return {false, true, 0, 0, 0, "unkey failed"};
        if (fail_20w && w == 20) return {false, false, 0, 0, 0, "key-down time limit"};
        return {true, false, w, 14000 + 300 * w, 1.06, ""};
    }
    cal::CarrierReading carrier(int b, double, double w, double, bool bare) override {
        ++keyed; calls.push_back(std::string("carrier ") + txm::band_name(b) + " " + std::to_string(int(w)) + (bare ? " bare" : ""));
        const double scale = w > 10 ? raw_scale : raw_scale * 0.88;               // the uncorrected meter reads lower still at low power (as the real one)
        return {true, false, w, w * scale, 1.05, ""};
    }
    void end_transmit() override { tx_open = false; }
    bool stop_now = false;                                                        // Ctrl-C pressed at a question
    bool stop_requested() override { return stop_now || (stop_after_first_drive && keyed >= 1); }
};
cal::Calibration with_drive(int band) { cal::Calibration c; c.serial = "1234-5678"; c.bands[size_t(band)].drive = {{30, 25184}}; return c; }
}  // namespace

TEST(calwizard_full_run_measures_and_writes_only_after_yes) {
    ScriptIo io; FakeRadio r; io.answers = {"1", "40m 20m", "3", "YES", "150", "", "YES", "YES"};   // full, two bands, ANT3, load ok, 150 W load, max 50 (default), start, write
    const auto o = cal::run(io, r, cal::Calibration{}, "2026-11-29T20:00:00Z");
    CHECK(o.write); CHECK(!o.aborted);
    CHECK_EQ(r.calls.front(), std::string("rx ANT3"));                                            // receive checks first, on the load's jack
    const auto first_tx = std::find(r.calls.begin(), r.calls.end(), std::string("tx ANT3"));
    CHECK(first_tx != r.calls.end()); CHECK(std::find(first_tx, r.calls.end(), std::string("noise 40m")) == r.calls.end());   // nothing received after transmit began
    const auto& b = o.cal.bands[3];
    CHECK_EQ(b.drive.size(), size_t(3)); CHECK_NEAR(b.drive[0].w, 5, 1e-9); CHECK_NEAR(b.drive[2].w, 50, 1e-9); CHECK_NEAR(b.drive[1].k, 14000 + 300 * 20, 1e-9);
    CHECK_NEAR(b.load_swr, 1.06, 1e-9); CHECK_NEAR(b.smeter_db, 2.9, 1e-9); CHECK_NEAR(b.noise_pre_dbm, -125, 1e-9);
    CHECK_EQ(b.drive_utc, std::string("2026-11-29T20:00:00Z")); CHECK_EQ(o.cal.serial, std::string("1234-5678"));
    CHECK(!r.rx_open && !r.tx_open);
    CHECK(io.log.find("DUMMY LOAD") != std::string::npos); CHECK(io.log.find("old -> new") != std::string::npos);
}

TEST(calwizard_writes_nothing_without_every_yes) {
    { ScriptIo io; FakeRadio r; io.answers = {"1", "40m", "3", "no"};                             // the load not confirmed
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK(o.aborted); CHECK_EQ(r.keyed, 0); CHECK_EQ(r.received, 0); }
    { ScriptIo io; FakeRadio r; io.answers = {"1", "40m", "3", "YES", "150", "", "nope"};         // the plan not accepted
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK_EQ(r.keyed, 0); }
    { ScriptIo io; FakeRadio r; io.answers = {"1", "40m", "3", "YES", "150", "", "YES", "no"};    // measured, but not written
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK(r.keyed > 0); }
    { ScriptIo io; FakeRadio r; io.answers = {"1", "40m", "q"};                                   // q at any question
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK(o.aborted); CHECK_EQ(r.keyed, 0); }
    { ScriptIo io; FakeRadio r; io.answers = {"1", "40m", "3", "yes", "yes", "Yes"};               // YES in capitals only: lower case asks again, then counts as no
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK(o.aborted); CHECK_EQ(r.keyed, 0); CHECK(io.log.find("in capitals") != std::string::npos); }
    { ScriptIo io; FakeRadio r; io.answers = {"1"};                                               // the input ends
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK(!o.write); CHECK_EQ(r.keyed, 0); }
}

TEST(calwizard_refuses_to_transmit_into_an_antenna_and_other_radios) {
    { ScriptIo io; FakeRadio r; r.noise_pre = -98; io.answers = {"1", "40m", "3", "YES", "150", "", "YES", "YES"};   // the jack hears an antenna
      const auto o = cal::run(io, r, cal::Calibration{}, "t");
      CHECK_EQ(r.keyed, 0); CHECK(io.log.find("that is an antenna") != std::string::npos); CHECK(o.cal.bands[3].drive.empty()); }
    { ScriptIo io; FakeRadio r; r.sn = "9999-0001"; io.answers = {"1"};                           // somebody else's calibration file
      const auto o = cal::run(io, r, with_drive(3), "t"); CHECK(o.aborted); CHECK(!o.write); CHECK_EQ(r.keyed, 0); }
}

TEST(calwizard_stops_cleanly_and_keeps_a_band_it_could_not_finish) {
    { ScriptIo io; FakeRadio r; r.stop_after_first_drive = true; io.answers = {"2", "40m", "3", "YES", "150", "", "YES", "YES"};   // Ctrl-C mid-run
      const auto o = cal::run(io, r, with_drive(3), "t"); CHECK(o.aborted); CHECK(!o.write); CHECK(!r.tx_open);
      CHECK_EQ(o.cal.bands[3].drive.size(), size_t(1)); CHECK_NEAR(o.cal.bands[3].drive[0].k, 25184, 1e-9); }
    { ScriptIo io; FakeRadio r; r.fail_20w = true; io.answers = {"2", "40m", "3", "YES", "150", "", "YES", "YES"};          // 20 W stopped: the band keeps its old drive
      const auto o = cal::run(io, r, with_drive(3), "t"); CHECK_NEAR(o.cal.bands[3].drive[0].k, 25184, 1e-9); CHECK_EQ(o.cal.bands[3].drive.size(), size_t(1)); }
    { ScriptIo io; FakeRadio r; r.unkey_fail = true; io.answers = {"2", "40m", "3", "YES", "150", "", "YES", "YES"};
      const auto o = cal::run(io, r, with_drive(3), "t"); CHECK(o.unkey_failed); CHECK(!o.write); CHECK(io.log.find("POWER IT OFF") != std::string::npos); }
}

TEST(calwizard_limits_power_to_the_load_and_does_receive_only_checks_without_keying) {
    { ScriptIo io; FakeRadio r; io.answers = {"2", "20m", "3", "YES", "25", "", "YES", "YES"};    // a 25 W load: 5 and 20 W only
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK_EQ(o.cal.bands[5].drive.size(), size_t(2)); CHECK_NEAR(o.cal.bands[5].drive[1].w, 20, 1e-9); }
    { ScriptIo io; FakeRadio r; io.answers = {"3", "all", "3", "YES", "YES", "YES"};              // S-meter only: nothing transmitted, no power questions
      const auto o = cal::run(io, r, cal::Calibration{}, "t"); CHECK_EQ(r.keyed, 0); CHECK(o.write); CHECK_NEAR(o.cal.bands[0].smeter_db, 2.9, 1e-9); CHECK(o.cal.bands[0].drive.empty()); }
}

TEST(calwizard_fits_the_meter_to_voltmeter_readings) {
    ScriptIo io; FakeRadio r;
    // 40 m, ANT3, a 150 W attenuator; 20 dB, termination 51.9 ohm. Real 5 W -> 1.611 V (5 W in = 0.05 W at 51.9 ohm); 30 W -> 3.946 V.
    io.answers = {"5", "40m", "3", "YES", "150", "", "20", "51.9", "YES", "1.611", "3.946", "YES"};
    const auto o = cal::run(io, r, with_drive(3), "t");
    CHECK(o.write); const auto& m = o.cal.bands[3].meter;
    CHECK_EQ(o.cal.bands[3].meter_how, std::string("voltmeter"));
    CHECK_NEAR(txm::scale_for(m, 30 * 0.6) * 30 * 0.6, 30.0, 0.2);                                // reproduces the real power at both points
    CHECK_NEAR(txm::scale_for(m, 5 * 0.6 * 0.88) * 5 * 0.6 * 0.88, 5.0, 0.1);
    CHECK(m.slope > 0);
    ScriptIo io2; FakeRadio r2; io2.answers = {"5", "10m", "3"};                                  // above 25 MHz: left out, so nothing to do
    const auto o2 = cal::run(io2, r2, with_drive(9), "t"); CHECK(o2.aborted); CHECK_EQ(r2.keyed, 0);
}

TEST(calwizard_voltmeter_reading_can_rerun_the_carrier_or_skip_the_band) {   // 2026-12-04: a 0 V reading on 80 m left no way out
    {   // 0 is explained and asked again (no new carrier); r runs the carrier again; then the readings fit as usual
        ScriptIo io; FakeRadio r;
        io.answers = {"5", "40m", "3", "YES", "150", "", "20", "51.9", "YES", "0", "r", "1.611", "3.946", "YES"};
        const auto o = cal::run(io, r, with_drive(3), "t");
        CHECK(o.write); CHECK_EQ(o.cal.bands[3].meter_how, std::string("voltmeter"));
        CHECK_EQ(r.keyed, 3);                                                                     // 5 W twice (r), 30 W once
        CHECK(io.log.find("0 V: the voltmeter saw nothing") != std::string::npos);
    }
    {   // s leaves the band out: its meter is unchanged, the next band still runs
        ScriptIo io; FakeRadio r; cal::Calibration c = with_drive(3); c.bands[1].drive = {{30, 25184}};
        io.answers = {"5", "80m 40m", "3", "YES", "150", "", "20", "51.9", "YES", "s", "1.611", "3.946", "YES"};
        const auto o = cal::run(io, r, c, "t");
        CHECK(o.write); CHECK(o.cal.bands[1].meter_how.empty()); CHECK_EQ(o.cal.bands[3].meter_how, std::string("voltmeter"));
        CHECK(io.log.find("80m: left out") != std::string::npos);
    }
}

TEST(calwizard_ctrl_c_at_a_question_stops_and_writes_nothing) {
    struct StopIo : ScriptIo { FakeRadio* r = nullptr; int at = 0, n = 0;
        std::string ask(const std::string& p) override { if (++n == at) r->stop_now = true; return ScriptIo::ask(p); } };
    StopIo io; FakeRadio r; io.r = &r; io.at = 10;                                                 // Ctrl-C while the first voltmeter question waits
    io.answers = {"5", "40m", "3", "YES", "150", "", "20", "51.9", "YES", "1.611", "3.946", "YES"};
    const auto o = cal::run(io, r, with_drive(3), "t");
    CHECK(o.aborted); CHECK(!o.write); CHECK(!r.tx_open && !r.rx_open); CHECK_EQ(r.keyed, 1);
}
