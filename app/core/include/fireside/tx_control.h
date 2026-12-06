// Transmit control shared by the GUI and firesidekey: arm (EEPROM check + PA bias), a drive ramp that measures the band's drive calibration, an ATU tune, and
// putting saved ATU relays back without RF. Everything keys through a TxGate; samples go out only through txo::ToneSource / Stream (ch0/1, hard clamp).
// Proven on the radio 2026-11-19 (analysis/transmit-stage2.md section 8). Qt-free; one operation at a time; abort() makes a running one unkey at once.
// Lifetime: owned by RadioSession while the radio is started. disarm() aborts a running operation and WAITS for it, so the Flex is never used afterwards.
#pragma once
#include "fireside/calibration.h"
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "fireside/atu.h"
#include "fireside/atu_memory.h"
#include "fireside/playback.h"
#include "fireside/tx_dsp.h"
#include "fireside/tx_gate.h"
#include "fireside/tx_setup.h"
#include "fireside/txlines.h"

namespace fireside::txo { class IqTap; }
namespace fireside::txc {
using PcmFactory = std::function<std::unique_ptr<IPcmOut>(double rate)>;
// Gate limits for FT8/FT4, voice and other programs: forward > fwd_limit_w for 0.15 s, or > hard_fwd_limit_w at once, unkeys.
// 1.5 x / 3 x the set power, capped at 1.1 x / 1.3 x the PA rating (txs::kMaxWatts).
inline constexpr double kFwdCeilingW = 1.1 * txs::kMaxWatts, kHardFwdCeilingW = 1.3 * txs::kMaxWatts;
double fwd_limit_w(double power_w);
double hard_fwd_limit_w(double power_w);
struct Progress { double t = 0, drive = 0; txm::Reading rd; double adc_rev = 0; };   // adc_rev: the raw reflected count (bridge bursts only)
using ProgressFn = std::function<void(const Progress&)>;
// mirror_q: the radio needs the TX I/Q mirrored, as for receive (verified on the air 2026-11-19: with it the test tone was at dial + 1 kHz on a WebSDR,
// without it nothing on USB).
struct Options { double rate = 48000, tone_hz = 1000; bool mirror_q = true; int tx_ant = 1;
                 bool calibration = false; };   // calibration (firesidecal into a dummy load only): ramp() may go to kBridgeMaxW (50 W) instead of 15 W   // tx_ant: ANT1..ANT3 (only ANT1 goes through the ATU)

// Drive calibration (W per drive^2) per band belongs to ONE radio: there is no built-in default (a value measured on one FLEX-5000 is not trusted for
// another). Measure it with ramp(); keep it in a file per radio. Text: "band=20m k=11150" per line.
std::map<int, double> parse_drive_text(const std::string& text);
std::string drive_text(const std::map<int, double>& k);

struct MeterCompare { double t = 0; int adc_fwd = 0, adc_rev = 0; double fwd_w = 0, rev_w = 0, swr = 0; std::optional<double> atu_fwd_w, atu_rev_w, atu_swr; };
struct RampResult { bool reached = false, unkey_failed = false; std::string stop; double max_fwd_w = 0, k = 0, seconds = 0;
                    double hold_k = 0, hold_fwd_w = 0, hold_swr = 0;   // averaged over the steady hold at the target (the drive level AT that power)
                    std::vector<MeterCompare> compare; };   // while holding: our detector (raw counts, watts, SWR) beside the tuner's own meter, every ~0.5 s
struct TuneResult {
    std::optional<atu::Atu::TuneOutcome> outcome; std::string why_not, stop; double max_fwd_w = 0, last_fwd_w = 0; std::optional<double> last_swr;
    std::optional<atu::Setting> saved;                            // what a pass stored for the band
    bool unkey_failed = false;                                    // SET_MOX 0 never got through: the radio may still be keyed
    bool estimated_drive = false;                                 // no measured level on this band: the EEPROM table's drive was used
    std::string pass_rejected;                                    // the tuner said "pass" but it is not trusted (why): the outcome is shown as stopped, nothing saved
    bool checked_saved = false, from_saved = false;               // the band's saved setting was tried first; it was good (no search)
    std::optional<double> check_tuner_swr;                        // the tuner's SWR on the saved setting
    std::string check_why;                                        // why the saved setting was not taken (shown to the operator)
    int searches = 0;                                             // full searches run (at most kTuneSearches)
};
inline constexpr int kTuneSearches = 3;
// One carrier burst for the PA bridge null (FLEX-5000 BITE "Null Bridge": ~50 W into a dummy load, the reflected detector nulled with trimmer C45 on the
// PA board; < 10 mV good, > 50 mV a problem). The trimmer is turned between bursts with the carrier off (user 2026-11-28: no ceramic tool, radio in a cupboard).
struct BridgeBurst {
    bool ok = false;                     // the burst ran its full length
    std::string stop, why_not; bool unkey_failed = false;
    double seconds = 0, fwd_w = 0, rev_w = 0, swr = 0, rev_mv = 0; double adc_rev = 0; int samples = 0;   // averaged over the settled part of the burst
    double raw_fwd_w = 0;                // the same forward reading without the meter correction (PaCal::scale)
    double atu_fwd_w = 0, atu_rev_w = 0, atu_swr = 0; int atu_samples = 0;   // the tuner's own meter, averaged (poll_atu only)
};
inline constexpr double kBridgeMaxW = 50.0;            // the factory's null power; this command only (user OK 2026-11-28; every other test carrier stays at 30 W)
inline constexpr double kBridgeMaxS = 4.0;
inline constexpr double kNullHoldMaxS = 20.0;          // bridge-null --hold (user OK 2026-12-04): one steady carrier up to 20 s at up to 50 W into a load, C45 turned while keyed as the factory procedure does
inline constexpr double kTrimWarn = 0.15;          // an over that needs more than this power correction is reported (antenna or calibration)
inline constexpr double kHoldMaxW = 30.0, kHoldMaxS = 15.0;   // a longer steady carrier (meter checks against an external voltmeter, user 2026-11-29): 30 W at most, 15 s
inline double rev_millivolts(double adc) { return adc / 4096.0 * 2500.0; }   // PowerSDR ReadRefPowerVolts: count / 4096 * 2.5 V
inline constexpr double kLoadSwrMargin = 0.4;   // the saved-setting check: our SWR at most this above the band's reading on a good load

// Voice: 48 kHz mono audio in (the PC's capture, or the radio's mic input ch7 from the duplex stream).
class IAudioIn {
public:
    virtual ~IAudioIn() = default;
    virtual size_t read(float* x, size_t n, double timeout_s) = 0;   // up to n samples (48 kHz), 0 if none within the timeout; throws IoError when gone
    virtual std::string describe() const = 0;
};
struct VoiceOptions {
    Options o; bool lsb = false;                  // USB (the default above 10 MHz) or LSB
    double peak_w = 10;                           // peak envelope power (the processed audio's ceiling gives this), 1..100 W (txs::kMaxWatts)
    double max_key_s = 180;                       // the time-out timer
    tx::TxChainConfig chain = tx::voice_chain_defaults();   // the whole audio processing (EQ, expander, leveler, compressor, clipper, limiters, SSB filter)
    // Monitor: called on the producer thread with what a receiver would hear of the over (the processed, SSB-filtered audio, 48 kHz). Must not block.
    std::function<void(const float* audio, size_t n)> monitor;
    // FM (VoiceOptions::fm): a constant carrier at peak_w (1..100 W, the FLEX-5000A datasheet's "100 Watts continuous output ... continuous duty"),
    // on fm_tx_mhz (a repeater's input: the dial + its shift, or a split) or, when that is 0, on the dial (simplex). No band-plan or band-edge
    // checks (user 2026-11-28: the licence is the operator's job): only that the transmit frequency is in one of the radio's bands, whose measured
    // drive and meter calibration the over uses. Deviation 2500 or 5000 Hz, an optional CTCSS tone, and a 1750 Hz tone burst while burst() is
    // true (at most 1 s per press; polled on the producer thread).
    bool fm = false; double fm_deviation_hz = 2500, ctcss_hz = 0, fm_tx_mhz = 0;
    // AM (VoiceOptions::am): full carrier, peak_w is the CARRIER power, 1..kAmMaxCarrierW (the datasheet's "25 watts AM carrier"); peaks reach about
    // (1 + 0.95)^2 x the carrier at full modulation (95 W at 25 W). Regular audio 300-3000 Hz (~6 kHz on air) or wide 100-4500 Hz (~9 kHz).
    // PowerSDR's AM set-up: TX DSP mode 6, the TX filter +-3000 (+-4500 wide), the TX offset 11025 and the DDS 11.025 kHz below the dial, as FM.
    bool am = false, am_wide = false;
    std::function<bool()> burst;
};
struct VoiceResult { bool keyed = false, unkey_failed = false; std::string why_not, stop; double max_fwd_w = 0, seconds = 0, drive = 0, limited_to_w = 0; uint64_t underruns = 0;
                     int trims = 0; double drive_start = 0, iq_peak_db = -200;
                     double mean_fwd_w = 0, talk_fwd_w = 0; double fm_peak_dev_hz = 0, tx_mhz = 0, am_peak_mod = 0; };   // the PA meter's average over the whole over, and over the readings above 5 % of the set PEP (speech, not the pauses)   // diagnostics: ALC trims (10 % each), the starting drive, the processed I/Q peak vs the ceiling (0 dB = the set power)

// The radio set-up PowerSDR writes for FM: TX DSP mode 5, the TX DSP filter +-8 kHz at 5 kHz deviation (+-4 kHz at 2.5 kHz), the TX offset 11025
// (and the DDS 11.025 kHz below the dial, the signal generated 11.025 kHz above it: tx::kFmTxOffsetHz).
inline constexpr uint32_t kFmDspMode = 5, kAmDspMode = 6;
inline constexpr double kAmMaxCarrierW = 25.0, kAmDepth = 0.95;
inline int fm_tx_filter_hz(double deviation_hz) { return deviation_hz >= 5000 ? 8000 : 4000; }
// CW: a keyed carrier exactly ON the dial (where the receiver's CW mode listens; it makes the beat note itself). As PowerSDR does in CWU, the DDS
// sits below the dial for the over (kCwOffsetHz) and the keyed tone is generated that far above it, through the same live ToneSource (mirror,
// image correction, HARD clamp) as voice. Semi break-in: MOX goes on at the first key-down; the first element waits for it (it is delayed, never
// shortened) and MOX drops hang_s after the last key-up, when the carrier has long been at zero (no hot switching).
inline constexpr double kCwOffsetHz = 1000;
// The key input: bit 0 = dit paddle (or a straight key), bit 1 = dah paddle. paddles() returns the current state OR any press seen since the last
// call, so a tap shorter than the polling interval is not lost. Called from the over's generator thread about once a millisecond.
class ICwKeys {
public:
    virtual ~ICwKeys() = default;
    virtual uint8_t paddles() = 0;
};
struct CwOptions {
    Options o;
    double power_w = 20;                          // key-down power, 1..100 W
    tx::KeyerConfig keyer;                        // speed, weight, iambic A / B, reverse paddles (sample_rate is set from o.rate)
    bool straight = false;                        // a straight key (or an external keyer) on the key jack: either contact keys directly, no keyer
    double hang_s = 0.6;                          // break-in delay: MOX stays on this long after the last key-up (0.05..3 s)
    double edge_ms = 5;                           // rise / fall time of each element (1..20 ms): no key clicks
    double max_over_s = 600;                      // the time-out for one over
    double max_keydown_s = 15;                    // the key held down longer than this (a stuck key, a shorted lead) unkeys
    std::string text;                             // sent at the keyer's speed (A-Z 0-9 . , ? / = + - and spaces); touching the paddle stops it. Empty: the paddle only
    // Called on the generator thread with the key state of every block (one byte per sample at o.rate): the PC sidetone follows it. Must not block.
    std::function<void(const uint8_t* key, size_t n, double rate)> sidetone;
};
struct CwResult {
    bool keyed = false, unkey_failed = false, text_done = false, text_stopped = false;   // text_stopped: the paddle was touched while the text was sent
    std::string why_not, stop; double max_fwd_w = 0, seconds = 0, drive = 0, limited_to_w = 0;
    double key_delay_s = 0;                       // from the call to the first element (MOX on and settled): how late the first element starts
    double queue_ms = 0;                          // the generator's lead over the stream (excludes the stream's own latency)
    uint64_t underruns = 0;
    bool prep_written = true;                     // false: the last over's set-up was reused (nothing changed)
    double prep_ms = 0, stream_ms = 0, gate_ms = 0; // where the start went (from the call): radio set up for the over, I/Q stream running, MOX on
};

struct SendResult {
    double cal_error = 0;                // measured / calibrated drive level - 1 (+0.2: the band gave 20 % more than calibrated); warned past kTrimWarn
    bool sent = false, unkey_failed = false, estimated_drive = false; std::string why_not, stop; double limited_to_w = 0;   // > 0: sent at the band's drive ceiling (this many W), below the power asked
    double slot_utc = 0, late_s = 0, max_fwd_w = 0, mean_fwd_w = 0, drive = 0, k = 0; std::optional<double> swr;
    double unkeyed_utc = 0;              // when the gate dropped MOX (the system clock, for timing what follows)
};

class TxControl {
public:
    TxControl(Flex& fx, PcmFactory pcm, atu::Clock clock = atu::real_clock());
    ~TxControl();
    // The EEPROM image read now must equal the backup byte for byte; computes the calibration and writes the PA bias pots. Throws std::runtime_error
    // (with the reason) and stays disarmed on any refusal.
    void arm(const std::vector<uint8_t>& image_now, const std::vector<uint8_t>& backup, const LogFn& log = {});
    // The same, reading the EEPROM from the radio itself first (read-only, ~16 s).
    void arm_from_radio(const std::vector<uint8_t>& backup, const LogFn& log = {});
    // First-time set-up: reads the EEPROM TWICE (read-only), requires the two reads to be identical and a usable transmit calibration, and saves it as the
    // reference backup in `dir` (never overwriting). Nothing is written to the radio. Throws std::runtime_error with the reason (nothing is saved then).
    struct BackupSaved { std::vector<std::string> paths; std::vector<uint8_t> image; };
    BackupSaved backup_eeprom(const std::string& dir, const LogFn& log = {});
    void disarm();                                                // aborts and waits for a running operation; arm() again to transmit
    void retire();                                                // disarm for good (the session is going away): every call refuses from now on
    bool retired() const { return retired_.load(); }
    bool armed() const { return armed_.load(); }
    bool busy() const { return busy_.load(); }
    bool keyed() const { return keyed_.load(); }
    void abort() { abort_.store(true); }
    const txs::TxCal& cal() const { return cal_; }
    // Drive calibration (W per drive^2) per band: 0 until measured (ramp) or loaded (set_k / set_all_k).
    double k_for(int band) const;
    // For a TUNE on a band never measured: the measured level of the next band up or down (the larger k, i.e. the lower drive), else 0 (then the
    // EEPROM table). The table reads ~5-7 dB low on this radio, too little RF for the tuner on 12 m (2026-11-24/25: "carrier lost" at 0.2-3 W).
    // *from gets the band used (-1 if none). The measured level itself when there is one.
    double k_estimate(int band, int* from = nullptr) const;
    double test_cap(int band) const;                              // tunes, drive ramps and test tones: 30 W by the measured level (the table's 30 W without one)
    double drive_cap(int band) const;                             // the drive ceiling on this band (110 W by the measured level, else the table's 100 W; <= kAbsoluteMaxDrive)
    std::map<int, double> all_k() const;                  // the level at kRefW per calibrated band (old tx-drive.txt form)
    void set_all_k(const std::map<int, double>& k) { for (auto& [b, v] : k) set_k(b, v); }
    // The meter correction per band (txm::PaCal::scale; meter-scale.txt), kept across re-arming. Set it before transmitting, as the drive levels.
    void set_meter_scale(const txm::ScaleTable& s) { scale_ = s; cal_.meter.scale = s; }
    const txm::ScaleTable& meter_scale() const { return scale_; }
    void set_k(int band, double k);                       // one level (the old single figure): a single point at kRefW
    // Drive levels at several powers (the calibration file, cal::Band::drive): the drive for P watts uses the level interpolated at P.
    void set_drive(int band, const std::vector<cal::DrivePoint>& points);
    void set_calibration(const cal::Calibration& c);      // every band's drive points and meter correction
    double k_at(int band, double watts) const;            // 0 if the band is not calibrated
    static constexpr double kRefW = 30.0;                 // k_for(band) = the level at 30 W (what the old single figure was learned at)
    atu::Memory& memory() { return mem_; }

    // 2 W (<= 15) single-tone ramp: from 1/10 of the table's 1 W drive, +2 dB / 200 ms, settles, holds 0.5 s at the target; stops on: no power at the 1 W
    // drive point (< 5 mW), > 1.5 x target, SWR > 3, meter error, abort(), the key-down limit. Clamped at the table's 100 W drive. A good ramp stores the band's k.
    // Key-down limit: 6 s (10 s above 5 W) plus hold_s. hold_s: how long to hold the target (0.5 for a measurement; up to 10 s as a steady test tone, e.g. to find it on another receiver).
    RampResult ramp(double freq_mhz, double target_w, const Options& o, const ProgressFn& p = {}, const LogFn& log = {}, double hold_s = 0.5);
    // ATU full tune at `power_w` (1..15) from the band's k (or, not measured yet, the EEPROM table's drive, which errs low): tuner init, settle, relays read back (refuses without), CWU, key, carrier, threshold + full tune.
    // During the search: forward reading <= 30 W, reflected <= 20 W, 15 s (no SWR stop, as PowerSDR). A pass stores the relays in memory().
    TuneResult tune(double freq_mhz, double power_w, double threshold, const Options& o, const ProgressFn& p = {}, const LogFn& log = {});
    // One FT8 / FT4 transmission of `text` at audio_hz (200..3000) above the dial, USB, in the next slot of `parity` (or the current one if at most 2 s
    // late), at power_w (1..kMaxWatts = 100; above the band's drive ceiling it is sent at the ceiling). It starts 3 dB low (soft start). Closed-loop power: the first 3 s of the signal trim the drive from the forward meter (FT8 / FT4 are constant envelope),
    // and the band's drive level is updated afterwards. Gate: one slot long, forward <= fwd_limit_w (0.15 s grace) and <= hard_fwd_limit_w (at once), SWR <= 3, abort() unkeys. Blocks until the over ends.
    SendResult send_ft(double dial_mhz, const std::string& text, double audio_hz, bool ft4, tx::Parity parity, double power_w, const Options& o,
                       const ProgressFn& p = {}, const LogFn& log = {});
    // The same in two parts, so the signal can be rendered while still receiving and the radio part started just before the slot (the GUI).
    struct FtPrepared { std::vector<std::complex<float>> buf; double rate = 0; bool ft4 = false; std::string text; double audio_hz = 0; tx::DigiMode mode = tx::DigiMode::FT8; double only_slot_utc = 0; };   // only_slot_utc > 0: that slot or none
    static FtPrepared prepare_ft(const std::string& text, double audio_hz, bool ft4, double rate);   // throws std::runtime_error / invalid_argument
    SendResult send_prepared(double dial_mhz, const FtPrepared& f, tx::Parity parity, double power_w, const Options& o,
                             const ProgressFn& p = {}, const LogFn& log = {}, double min_lead_s = 1.5);
    // WSPR (wspr.h): one 110.6 s transmission of "call grid dBm" (the dBm from power_w, so the report matches the set power) at audio_hz (1400..1600) above
    // the dial, USB, in the next two-minute slot of `parity` (slots start on even minutes; never joined late: WSPR must start 1 s after the minute).
    // power_w 1..kWsprMaxWatts. Everything else as send_prepared: TxGate (key-down limit one slot), forward / reflected / SWR limits, the closed-loop
    // power trim in the first 3 s, the band's drive level learnt from a clean over, abort() unkeys. Rendered here, so no copy of the ~110 s signal is kept.
    static constexpr double kWsprMaxWatts = 20;
    static FtPrepared prepare_wspr(const std::string& call, const std::string& grid4, double power_w, double audio_hz, double rate);   // throws std::invalid_argument
    // only_slot_utc > 0 (the beacon): the over goes in the slot starting then, or it is refused ("missed its slot") rather than waiting for a later one.
    SendResult send_wspr(double dial_mhz, const std::string& call, const std::string& grid4, double audio_hz, tx::Parity parity, double power_w, const Options& o,
                         const ProgressFn& p = {}, const LogFn& log = {}, double min_lead_s = 1.5, double only_slot_utc = 0);
    void set_utc_source(std::function<double()> utc) { utc_ = std::move(utc); }   // tests; default: the system clock
    // Called with true right before every key-down and with false right after the unkey (the session moves the shared RX1/TX DDS onto
    // the dial for the over and back to the receive IF shift afterwards, as PowerSDR does). dds_below_dial_hz: where the DDS goes for the over
    // (0 = on the dial; a CW over: kCwOffsetHz below it). Must not throw.
    void set_key_hook(std::function<void(bool keyed, double dds_below_dial_hz)> h) { key_hook_ = std::move(h); }
    void set_iq_tap(std::shared_ptr<txo::IqTap> t) { std::lock_guard<std::mutex> l(tap_m_); tap_ = std::move(t); }   // every over's I/Q is copied to it (the transmit display); display only
    std::shared_ptr<txo::IqTap> iq_tap() const { std::lock_guard<std::mutex> l(tap_m_); return tap_; }
    // A safety stop is not a normal end of an over: a power / SWR / reflected limit, the key-down time limit, a meter, stream or audio failure, no power at the
    // 1 W point, the radio refusing the key, or an unkey that did not get through. The hook is called (on the worker thread) with the reason right after
    // any operation that ended that way, so the GUI can show it where it cannot be missed. Normal ends (finished, PTT released, Stop) never call it.
    static bool is_safety_stop(const std::string& reason);
    void set_trip_hook(std::function<void(const std::string& reason)> h) { trip_hook_ = std::move(h); }
    // Voice over: keyed while ptt() is true (and abort() not called), at most max_key_s. Audio from `in` -> TxChain -> SSB I/Q -> the live
    // ToneSource (mirror, image correction, HARD clamp) at the stream rate. Drive: the chain's I/Q ceiling gives peak_w by the band's
    // measured level (refused without one); it is only ever trimmed DOWN, when the forward meter reads peaks above 1.1 x peak_w.
    // Gate: forward <= fwd_limit_w(peak_w) (0.15 s grace), <= hard_fwd_limit_w at once, SWR <= 3, reflected <= 0.5 x peak_w (min 2 W), the time-out. The DDS key hook as for every over.
    VoiceResult voice(double dial_mhz, IAudioIn& in, const std::function<bool()>& ptt, const VoiceOptions& v, const ProgressFn& p = {}, const LogFn& log = {});
    // CW over (semi break-in): see CwOptions. Blocks until the over ends: hang_s after the last key-up (and the text sent), abort(), a limit, or the
    // time-out. Refused without a measured drive level on the band.
    CwResult cw(double dial_mhz, ICwKeys& keys, const CwOptions& c, const ProgressFn& p = {}, const LogFn& log = {});
    // No RF: put a band's stored relays back. false if nothing is stored or the tuner does not report them.
    bool restore_relays(int band, int ant = 1, const LogFn& log = {});
    bool set_atu_relays(int ind, int cap, bool hiz, const LogFn& log = {});
    // One bridge-null burst: a steady carrier of `power_w` (1..kBridgeMaxW) for `seconds` (1..kBridgeMaxS) on `mhz` into a load on o.tx_ant, from the band's
    // MEASURED drive (refused without one). The gate: forward <= 1.2 x power (1.4 x at once), reflected <= 0.4 x power, SWR <= max_swr (1.5..4.0).
    // poll_atu: also read the tuner's forward / reflected / SWR every 0.5 s (no RF of its own). Up to kHoldMaxS seconds when power_w <= kHoldMaxW.
    BridgeBurst bridge_burst(double mhz, double power_w, double seconds, double max_swr, const Options& o, const ProgressFn& p = {}, bool poll_atu = false, bool null_hold = false);   // null_hold: up to kNullHoldMaxS
    // Our PA meter's SWR on a good 50 ohm load, per band (Calibrate with a load; 0 = not measured). The saved-setting check then wants our reading
    // within kLoadSwrMargin of it: the tuner's own meter barely sees a moderate mismatch (60 m 2026-11-28: tuner 1.00..1.32 while ours read 2.86
    // against 1.44 on the load, and overs tripped at SWR 3.0).
    void set_load_swr(int band, double swr) { if (band >= 0 && band < txm::kBands) load_swr_[size_t(band)] = swr > 0.9 ? swr : 0; }   // no RF: the tuner's relays set directly (0 / 0 = straight through, for a 50 ohm load)   // the relays of that band's tune on that antenna (ANT1..ANT3)
    // Receive-level check with the radio's built-in signal generator (siggen.h; PowerSDR CalibrateLevel for the FLEX-5000). Holds the transmit lock for
    // the whole check, so nothing can key meanwhile; it never keys itself. The generator sits at dial + tone_hz (inside the receive passband).
    // read(): {in-passband dBFS, strongest spectrum peak's offset from the dial in Hz}, from the receiver. preamp(on): switches the receive preamp and
    // returns false if it could not (optional: then the preamp is measured too, as PowerSDR does). The preamp ends as preamp_was_on.
    // The generator is switched off again on every path (the error, if any, in restore_error: then ok is false).
    struct GenCheck { bool ok = false, preamp_measured = false; std::string why, restore_error; double off_dbfs = -200, on_dbfs = -200, preamp_dbfs = -200, peak_hz = 0; };
    GenCheck sig_gen_check(double dial_mhz, double tone_hz, const std::function<std::pair<double, double>()>& read, const std::function<bool(bool)>& preamp,
                           bool preamp_was_on, const LogFn& log = {});
    std::optional<atu::Status> atu_report();                      // no RF: the tuner's relays; nullopt while an over or tune runs
    // The rear TX lines used as band switches (txlines.h): before every key-down (tune, ramp, FT8/FT4, voice, CW) they are set for the over's frequency and
    // allowed to settle; if they cannot be, nothing keys and the reason is the refusal. Null (the default): not used.
    void set_lines(std::shared_ptr<TxLines> l) { std::lock_guard<std::mutex> g(lines_m_); lines_ = std::move(l); }

private:
    SendResult send_impl(double dial_mhz, FtPrepared&& f, tx::Parity parity, double power_w, const Options& o, const ProgressFn& p, const LogFn& log, double min_lead_s);
    std::optional<atu::Status> atu_report_locked();               // the same, for callers already holding op_
    std::array<double, txm::kBands> load_swr_{};
    Flex& fx_; PcmFactory pcm_; atu::Clock clk_; std::function<double()> utc_; txs::TxCal cal_; atu::Atu atu_; atu::Memory mem_; std::array<std::vector<cal::DrivePoint>, txm::kBands> drive_{}; txm::ScaleTable scale_{};
    std::atomic<bool> armed_{false}, busy_{false}, keyed_{false}, abort_{false}, retired_{false}; std::mutex op_; std::function<void(bool, double)> key_hook_; std::function<void(const std::string&)> trip_hook_; mutable std::mutex tap_m_; std::shared_ptr<txo::IqTap> tap_;
    void note_stop(const std::string& s) { if (trip_hook_ && is_safety_stop(s)) { try { trip_hook_(s); } catch (...) {} } }
    struct KeyHook { const std::function<void(bool, double)>& h; explicit KeyHook(const std::function<void(bool, double)>& f, double below_hz = 0) : h(f) { if (h) h(true, below_hz); } ~KeyHook() { if (h) try { h(false, 0); } catch (...) {} } };   // declared before the TxGate: its end runs after the unkey
    std::mutex lines_m_; std::shared_ptr<TxLines> lines_;
    std::string lines_ready(double freq_mhz);                     // "" or why nothing may key (the band lines could not be set)
    void prepare(double freq_mhz, uint32_t dsp_mode, int tx_ant, int filter_lo = 200, int filter_hi = 3100, int tx_offset = 0); // TX antenna (1..3, else std::invalid_argument before any write), mode, DDS, filter, offset, carrier null
    VoiceResult voice_fm(double dial_mhz, IAudioIn& in, const std::function<bool()>& ptt, const VoiceOptions& v, const ProgressFn& p, const LogFn& log);
    // CW overs come one after another (semi break-in): the set-up of the last one is reused when nothing changed (same frequency, mode, antenna,
    // within kPrepReuseS, no other operation since). Every other operation and arm / disarm forget it, so they always write the full set-up.
    bool prepare_cw(double freq_mhz, int tx_ant);                  // true = the set-up was written, false = reused
    struct PrepState { bool valid = false; double mhz = 0; uint32_t mode = 0; int ant = 0; double t = 0; } prep_;
    void forget_prep() { prep_.valid = false; }
    static constexpr double kPrepReuseS = 120;
    struct Busy { TxControl& c; explicit Busy(TxControl& x) : c(x) { c.busy_ = true; c.abort_ = false; } ~Busy() { c.busy_ = false; c.keyed_ = false; } };
};
}  // namespace fireside::txc
