#include "TransmitCard.h"
#include "fireside/bandplan.h"
#include "AppLog.h"
#include "fireside/eeprom.h"
#include "CwSidetone.h"
#include "PcAudioFeed.h"
#include "fireside/dxcc.h"
#include "fireside/siggen.h"
#include "fireside/preamp.h"
#include <QCheckBox>
#include <QDialog>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QSpinBox>
#include <QMessageBox>
#include <QProgressBar>
#include <QRegularExpression>
#include <QPushButton>
#include <QSettings>
#include <QTextStream>
#include <QStandardPaths>
#include <QTimer>
#include <QElapsedTimer>
#include <QTimeZone>
#include <QVBoxLayout>
#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>
#include "PowerMeter.h"
#include "AudioPanel.h"
#include <QApplication>
#include <QKeyEvent>
#include <QPlainTextEdit>
#include <QPointer>
#include <QAbstractSpinBox>
#include "RadioPanel.h"
#include "ReceiverPanel.h"
#include "Theme.h"
#include "fireside/fw_iso.h"
#include "fireside/logbook.h"
#include "fireside/session.h"
#include "fireside/tx_dsp.h"
#include "fireside/tx_render.h"
#include "fireside/tx_meter.h"

using namespace fireside;
namespace {
bool no_settings() { return qEnvironmentVariableIsSet("FIRESIDE_NO_SETTINGS"); }
QString cfg_dir() { return QDir::homePath() + "/.config/fireside"; }
QString mem_path() { return cfg_dir() + "/atu-memory.txt"; }
// The simulated radio has no FireWire stream: a playback device that takes everything (at about real time).
struct NullPcm : IPcmOut {                               // ... and tells the simulated PA the level on ch0 (QSE I)
    double r; std::atomic<double>* level; NullPcm(double rate, std::atomic<double>* l) : r(rate), level(l) {}
    int channels() const override { return 8; } double rate() const override { return r; } std::string describe() const override { return "simulated playback"; }
    size_t write(const int32_t* x, size_t n) override {
        if (level) { double pk = 0; for (size_t f = 0; f < n; ++f) pk = std::max(pk, std::fabs(double(x[f * 8]) / 2147483647.0)); level->store(pk); }
        std::this_thread::sleep_for(std::chrono::microseconds(int64_t(1e6 * double(n) / r))); return n;
    }
};
QString dice_card() {                                    // "MyProduct" from /proc/asound/cards ("2 [MyProduct ]: DICE - MyProduct")
    QFile f("/proc/asound/cards"); if (!f.open(QIODevice::ReadOnly)) return {};
    for (const QString& l : QString::fromUtf8(f.readAll()).split('\n')) if (l.contains("DICE") || l.contains("FLEX-5000")) {
        const int a = l.indexOf('['), b = l.indexOf(']'); if (a >= 0 && b > a) return l.mid(a + 1, b - a - 1).trimmed(); }
    return {};
}
QString fmt_w(double w) { return QString::number(w, 'f', w < 10 ? 2 : 1) + " W"; }
}  // namespace

TransmitCard::TransmitCard(RadioPanel* radio, ReceiverPanel* rx, bool simulated, QWidget* parent) : QFrame(parent), radio_(radio), rx_(rx), simulated_(simulated) {
    rx_->setTxIqTap(tx_tap_);
    auto* g = new QGridLayout; g->setHorizontalSpacing(10); g->setVerticalSpacing(6);
    arm_ = new QPushButton("Retry transmit check"); arm_->setCheckable(true); arm_->setVisible(false); auto_arm_ = !simulated_;
    arm_->setToolTip("Reads the radio's calibration EEPROM (read-only, ~16 s), compares it with your backup byte for byte, then sets the PA bias from it. Nothing transmits.");
    lamp_ = new QLabel("TX"); lamp_->setAlignment(Qt::AlignCenter); lamp_->setMinimumWidth(44);
    power_ = new QDoubleSpinBox; power_->setRange(1, 15); power_->setDecimals(0); power_->setValue(3); power_->setSuffix(" W"); power_->setToolTip("ATU tune power. 3 W (about 4 W into a match) tuned as well as 15 W on 2026-11-19.");
    thr_ = new QComboBox; for (double t : atu::kThresholds) thr_->addItem(QString("SWR %1").arg(t, 0, 'f', 1), t); thr_->setCurrentIndex(2);
    thr_->setToolTip("The tuner's good-tune threshold (sent right before every tune)");
    tune_ = new QPushButton("Tune ATU"); tune_->setToolTip("Transmits a carrier (up to 15 s) while the ATU searches. Asks first: listen to the frequency.");
    restore_ = new QPushButton("Restore ATU"); restore_->setToolTip("Puts this band's stored ATU relays back. No RF.");
    auto_restore_ = new QCheckBox("on band change"); auto_restore_->setChecked(true); auto_restore_->setToolTip("While armed: restore the stored ATU relays whenever the dial moves to another band (no RF)");
    stop_ = new QPushButton("Stop"); stop_->setObjectName("txstop"); stop_->setToolTip("Unkey now");
    test_ = new QPushButton("Test tone (8 s)"); test_->setToolTip("A steady tone exactly 1 kHz ABOVE the dial for 8 s at the power beside it, to find on another receiver: there = I/Q sign right; 1 kHz BELOW the dial = the mirror is wrong");
    test_w_ = new QDoubleSpinBox; test_w_->setRange(1, 15); test_w_->setDecimals(0); test_w_->setValue(2); test_w_->setSuffix(" W"); test_w_->setToolTip("Test tone power (ramped up to it; unkeys above 1.5 x, or at SWR > 3)");
    mirror_ = new QCheckBox("Mirror TX I/Q"); mirror_->setChecked(true);
    mirror_->setToolTip("The radio needs the transmit I/Q mirrored, like receive: verified on the air 2026-11-19 (test tone at dial + 1 kHz on a WebSDR). Untick only to re-test.");
    fwd_ = new QProgressBar; rev_ = new QProgressBar; for (auto* b : {fwd_, rev_}) { b->setRange(0, 300); b->setValue(0); b->setTextVisible(true); b->setMinimumWidth(160); }
    fwd_->setFormat("fwd 0 W"); rev_->setFormat("ref 0 W"); swr_ = new QLabel("SWR -"); swr_->setMinimumWidth(80);
    ft_mode_ = new QComboBox; ft_mode_->setObjectName("ftModeBox"); ft_mode_->addItems({"FT8", "FT4"});
    ft_msg_ = new QLineEdit; ft_msg_->setPlaceholderText("CQ YOURCALL GRID"); ft_msg_->setMinimumWidth(220); ft_msg_->setToolTip("The FT8 / FT4 message (standard forms: CQ CALL GRID, CALL CALL REPORT, RR73, 73 ...)");
    ft_hz_ = new QSpinBox; ft_hz_->setRange(200, 3000); ft_hz_->setValue(1500); ft_hz_->setSuffix(" Hz"); ft_hz_->setToolTip("Audio frequency above the dial (USB)");
    ft_par_ = new QComboBox; ft_par_->addItems({"Even (:00 :30)", "Odd (:15 :45)"}); ft_par_->setMinimumContentsLength(20); ft_par_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    ft_w_ = new QDoubleSpinBox; ft_w_->setRange(1, 100); ft_w_->setDecimals(0); ft_w_->setValue(20); ft_w_->setSuffix(" W"); ft_w_->setToolTip("Power. Held by the forward meter during the first 3 s of each over (closed loop)");
    cq_ = new QPushButton("CQ"); cq_->setToolTip("Call CQ (the text in the box beside it) in the chosen slot; with Auto sequence the first station answering is worked and logged. Stop ends it.");
    cq_text_ = new QLineEdit; cq_text_->setMinimumWidth(170); cq_text_->setPlaceholderText("CQ MYCALL GRID");
    cq_text_->setToolTip("What CQ sends. Prefilled with CQ, your call and locator; a directed CQ adds one word of up to 4 letters after CQ: CQ DX M0OML IO92, CQ ASIA ..., CQ EU ..., CQ POTA ... "
                         "Clear the box to go back to the plain CQ.");
    pm_ = new PowerMeter;
    send_ = new QPushButton("Send"); send_->setToolTip("Transmit the message in the next slot of the chosen parity (no question: Stop cancels a queued send). Receive pauses only for the over itself.");
    auto_seq_ = new QCheckBox("Auto sequence + log"); auto_seq_->setChecked(true);
    auto_seq_->setToolTip("Double-click a decoded CQ or caller to reply. Each answer moves the QSO on (report, R-report, RR73, 73), repeated up to 6 times; the finished QSO is logged to Wavelog. Send with a CQ message calls CQ the same way.");
    hunt_idle_ = new QCheckBox("Call needed when idle");
    hunt_idle_->setToolTip("With Auto sequence: while you are only listening (no QSO, no CQ), a needed-DXCC station heard calling CQ (the Log tab's hunt) is answered by itself, "
        "%1 tries; afterwards back to listening, no CQ. Calling CQ or Auto CQ works as before. Stop, unticking this or Auto sequence, or disarming ends it.");
    hunt_idle_->setToolTip(hunt_idle_->toolTip().arg(kNeededTries));
    ft_clear_ = new QCheckBox("Clear freq"); ft_clear_->setChecked(true);
    ft_clear_->setToolTip("CQ: if someone is on our transmit frequency (heard in the last 2 minutes), move to the middle of the widest clear gap (300-2700 Hz). A frequency that is already clear is kept.");
    ft_repeat_ = new QCheckBox("Attended CQ"); ft_repeat_->setToolTip("Keep calling while you are here, until Stop: CQ 6 times in one slot, listen for 4 slots, then CQ 6 times in the other slot, and so on. "
        "A message you typed is sent 6 times, then back to CQ. With Auto sequence, a QSO that ends (logged or given up) goes back to CQ, also one you started by double-clicking.");
    att_timer_ = new QTimer(this); att_timer_->setSingleShot(true);
    connect(att_timer_, &QTimer::timeout, this, [this] {                                     // the pause is over: CQ in the other slot (Clear freq looks again)
        if (!att_pause_) return; endAttPause();
        if (!ft_repeat_->isChecked() || !tx_ || !tx_->armed() || worker_running_ || ft_pending_ || rx_hold_ || (seq_ && seq_->active() && seq_->stage() != fireside::seq::Stage::Cq)) return;
        report(QString("Attended CQ: calling in the %1 slot now.").arg(ft_par_->currentIndex() ? "odd" : "even")); cq_->click(); });
    voice_mode_ = new QComboBox; voice_mode_->addItems({"Auto (as the receiver)", "USB", "LSB"}); voice_mode_->setToolTip("Voice mode: Auto = as the receiver: its USB / LSB (its Auto LSB / USB picks it per band), FM when the receiver is in FM (with its deviation, transmit tone and repeater shift), AM when it is in AM (the power box is then the carrier, at most 25 W). Else USB above 10 MHz");
    voice_w_ = new QDoubleSpinBox; voice_w_->setRange(1, 100); voice_w_->setDecimals(0); voice_w_->setValue(20); voice_w_->setSuffix(" W PEP"); voice_w_->setToolTip("Peak envelope power: speech peaks reach it (the processing drives them into the limiter)");
    ptt_ = new QPushButton("PTT (hold)"); ptt_->setToolTip("Hold to talk: an SSB over with the Audio tab's input and processing (time-out 3 min)");
    space_ptt_ = new QCheckBox("Space bar"); space_ptt_->setToolTip("Hold the space bar to talk (not while typing in a box)"); space_ptt_->setChecked(false);
    mic_ptt_ = new QCheckBox("Mic / RCA PTT"); mic_ptt_->setChecked(true); mic_ptt_->setToolTip("The mic's PTT (front socket) or the rear RCA PTT keys an over");
    key_ptt_ = new QCheckBox("Key jack"); key_ptt_->setChecked(false); key_ptt_->setToolTip("The CW key jack keys a voice over while it is closed (either contact: a straight key, a paddle or a foot switch). Voice modes only: in CW the key sends Morse as usual");
    ext_allow_ = new QCheckBox("Let other programs key (CAT)"); ext_allow_->setChecked(false);
    ext_allow_->setToolTip("WSJT-X, JS8Call, fldigi ... may key the radio over the CAT server (PTT: CAT), sending what they play into \"Fireside TX audio\". "
                           "Off in every new window. Needs the direct stream, a measured drive level for the band; at most 5 minutes per over (long enough for any SSTV picture); unkeys if the program goes quiet for 15 s.");
    ext_w_ = new QDoubleSpinBox; ext_w_->setRange(1, 100); ext_w_->setDecimals(0); ext_w_->setValue(20); ext_w_->setSuffix(" W");
    ext_w_->setToolTip("Power when the other program's audio is at full scale (less if it is quieter; never more)");
    ft_timer_ = new QTimer(this); ft_timer_->setSingleShot(true); ft_timer_->setTimerType(Qt::PreciseTimer);   // a coarse timer fires up to 5 % early: 0.6 s on a 15 s wait, before the slot was heard (2026-12-12)
    connect(ft_timer_, &QTimer::timeout, this, &TransmitCard::startSend);
    mem_ = new QLabel; mem_->setWordWrap(false); status_ = new QLabel("Transmit gets ready by itself once the radio is started (EEPROM check, about 16 s)."); status_->setWordWrap(true);
    auto row = [](std::initializer_list<QWidget*> ws, bool stretch = true) { auto* h = new QHBoxLayout; h->setSpacing(8); for (auto* w : ws) h->addWidget(w); if (stretch) h->addStretch(1); return h; };
    auto* tl = new QLabel("Tune at"); arm_->setMinimumWidth(130);
    const QString bar = "QProgressBar{background:#151b24;border:1px solid #2a3442;border-radius:4px;color:#d8dee8;text-align:center;min-height:18px}"
                        "QProgressBar::chunk{background:%1;border-radius:3px}";
    fwd_->setStyleSheet(bar.arg("#2e7d32")); rev_->setStyleSheet(bar.arg("#c77700")); fwd_->setMinimumWidth(150); rev_->setMinimumWidth(150);
    mem_->setWordWrap(true); status_->setWordWrap(true); ft_msg_->setMinimumWidth(160);
    fwd_->setVisible(false); rev_->setVisible(false); swr_->setVisible(false);       // the power meter lives at the top (powerMeter())
    auto part = [this](std::initializer_list<QLayout*> ls) { auto* w = new QWidget(this); auto* v = new QVBoxLayout(w); v->setContentsMargins(0, 0, 0, 0); v->setSpacing(6); for (auto* l : ls) v->addLayout(l); return w; };
    status_->setWordWrap(false); status_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed); status_->setMinimumWidth(0);          // one clipped line (the tooltip has all of it)
    auto_restore_->setText("on band change");
    stop2_ = new QPushButton("Stop"); stop2_->setObjectName("txstop"); stop2_->setToolTip("Unkey now (the same as the Stop button on the digital message card)"); connect(stop2_, &QPushButton::clicked, this, [this] { stop_->click(); });
    {   // the tuner settings: a window of their own, so the antenna card stays short
        tuner_dialog_ = new QDialog(this, Qt::Tool); tuner_dialog_->setWindowTitle("Tuner settings"); auto* dv = new QVBoxLayout(tuner_dialog_); dv->setSpacing(8);
        auto* cal = new QPushButton("Calibration  \u25B8"); cal->setCheckable(true); cal->setToolTip("The test tone, and this radio's calibration (made with firesidecal)");
        cal_state_ = new QLabel; cal_state_->setObjectName("muted"); cal_state_->setWordWrap(true);
        cal_state_->setToolTip("Drive levels, the meter correction, the load SWR and the S-meter checks come from the calibration file, written only by "
                               "firesidecal (command line, into a dummy load). Close the app, then run: build/firesidecal");
        cal_body_ = part({row({test_, test_w_, mirror_}), row({cal_state_})}); cal_body_->setVisible(false);
        connect(cal, &QPushButton::toggled, this, [this, cal](bool on) { cal_body_->setVisible(on); cal->setText(on ? QStringLiteral("Calibration  \u25BE") : QStringLiteral("Calibration  \u25B8")); tuner_dialog_->adjustSize(); });
        mem_->setWordWrap(true); mem_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
        tune2_ = new QPushButton("Tune ATU"); connect(tune2_, &QPushButton::clicked, this, [this] { tune_->click(); });   // the same Tune as on the card (it asks first)
        dv->addLayout(row({tl, power_, thr_, tune2_})); dv->addLayout(row({restore_, auto_restore_})); dv->addWidget(mem_); dv->addLayout(row({cal, stop2_})); dv->addWidget(cal_body_);
        { auto* close = new QPushButton("Close"); close->setDefault(true); connect(close, &QPushButton::clicked, tuner_dialog_, &QDialog::hide); auto* cr = new QHBoxLayout; cr->addStretch(1); cr->addWidget(close); dv->addLayout(cr); }
        tuner_btn_ = new QPushButton("Tuner settings..."); tuner_btn_->setToolTip("Tune power, the SWR limit, Restore ATU, the test tone and the calibration status");
        connect(tuner_btn_, &QPushButton::clicked, this, [this] { tuner_dialog_->show(); tuner_dialog_->raise(); tuner_dialog_->activateWindow(); });
        atu_part_ = part({row({tune_, tuner_btn_}, false)}); }
    ext_part_ = part({row({ext_allow_, ext_w_})});                                      // goes on the Audio tab
    auto_cq_ = new QPushButton("Auto CQ"); auto_cq_->setCheckable(true);
    auto_cq_->setToolTip("Keep calling CQ while you are here (pressed = on): CQ 6 times in one slot, listen for 4 slots, then 6 times in the other slot, and so on; "
                         "a station answering is worked (Auto sequence) and then back to CQ. Press again, or Stop, to end it. Stop, a safety stop, a band change or lost receive end it too.");
    ft_repeat_->setVisible(false);                                                       // its state is the Auto CQ button now (kept as the cycle's switch)
    auto* rowp = new QHBoxLayout; rowp->setSpacing(8); rowp->addWidget(ft_w_); rowp->addWidget(auto_cq_); rowp->addStretch(1); rowp->addWidget(ft_repeat_); rowp->addWidget(stop_);
    ft_box_ = part({row({ft_mode_, ft_hz_, ft_clear_}), row({ft_par_, auto_seq_, hunt_idle_}), row({cq_text_, cq_}, false), row({ft_msg_, send_}, false), rowp});
    digi_part_ = new QWidget(this); { auto* v = new QVBoxLayout(digi_part_); v->setContentsMargins(0, 0, 0, 0); v->setSpacing(6); v->addWidget(ft_box_); }   // FT8 / FT4, or the WSPR beacon (buildWspr)
    burst_ = new QPushButton("1750"); burst_->setToolTip("FM: hold to send the 1750 Hz tone burst while you transmit (older repeaters open on it). At most 1 s per press.");
    burst_->setVisible(false); connect(burst_, &QPushButton::pressed, this, [this] { burst_down_ = true; }); connect(burst_, &QPushButton::released, this, [this] { burst_down_ = false; });
    am_wide_ = new QCheckBox("Wide audio"); am_wide_->setToolTip("AM: wide audio, 100-4500 Hz (about 9 kHz on air), as some AM nets use. Off: 300-3000 Hz (about 6 kHz)."); am_wide_->setVisible(false); connect(am_wide_, &QCheckBox::toggled, this, [this] { saveState(); });
    voice_part_ = part({row({voice_mode_, voice_w_, ptt_, burst_, am_wide_, space_ptt_, mic_ptt_, key_ptt_})});
    { auto* vl = qobject_cast<QVBoxLayout*>(voice_part_->layout()); if (auto* hl = qobject_cast<QHBoxLayout*>(vl->itemAt(0)->layout())) hl->insertWidget(hl->count() - 1, stop3_ = new QPushButton("Stop")); stop3_->setToolTip("Unkey now"); connect(stop3_, &QPushButton::clicked, this, [this] { stop_->click(); }); }
    if (stop3_) stop3_->setObjectName("txstop");                                            // the transmit Stops: a muted red, easy to find
    buildCw();                                                                        // the CW part (TransmitCardCw.cpp)
    buildVox();                                                                       // VOX + monitor under the voice controls (TransmitCardVox.cpp)
    buildWspr();                                                                      // the WSPR beacon and upload, in the digital part (TransmitCardWspr.cpp)
    hide();                                                                           // this object only owns the parts: the window places them (Antenna, Transmit, decoder row, voice strip)
    timer_ = new QTimer(this); timer_->setInterval(100); connect(timer_, &QTimer::timeout, this, &TransmitCard::tick); timer_->start();
    loadCheckedCal();
    connect(arm_, &QPushButton::toggled, this, &TransmitCard::onArm);
    connect(tune_, &QPushButton::clicked, this, &TransmitCard::onTune);
    connect(restore_, &QPushButton::clicked, this, &TransmitCard::onRestore);
    connect(test_, &QPushButton::clicked, this, &TransmitCard::onTestTone);
    connect(mirror_, &QCheckBox::toggled, this, [this] { saveState(); });
    connect(stop_, &QPushButton::clicked, this, [this] { stopEverything("Stop pressed: unkeying, nothing queued."); });
    connect(send_, &QPushButton::clicked, this, &TransmitCard::onSend);
    connect(ext_allow_, &QCheckBox::toggled, this, [this](bool on) {
        ext_allowed_ = on; if (!on) extCancel();                                            // a running over sees it and unkeys
        report(on ? "Other programs may key the radio over CAT (this window only)." : "Other programs can no longer key the radio."); });
    connect(ptt_, &QPushButton::pressed, this, [this] { ptt_btn_ = true; onPttChanged(); });
    connect(ptt_, &QPushButton::released, this, [this] { ptt_btn_ = false; onPttChanged(); });
    qApp->installEventFilter(this);
    ptt_poll_ = new QTimer(this); ptt_poll_->setInterval(50);
    connect(ptt_poll_, &QTimer::timeout, this, [this] {
        const bool mic = mic_ptt_->isChecked(), jack = key_ptt_->isChecked() && rx_->modeGroup() == 0 && !cw_over_;   // the key jack: voice modes only (in CW it is the Morse key)
        std::optional<uint32_t> bits; if ((mic || jack) && tx_ && tx_->armed()) bits = radio_->session().read_ptt();   // read-only; one read for both
        const bool mic_down = mic && bits && (*bits & 0xC), jack_down = jack && bits && (*bits & 0x3);   // bit 3 mic PTT, bit 2 rear RCA PTT; bit 0 dot, bit 1 dash
        if (mic_down != ptt_mic_ || jack_down != ptt_jack_) { ptt_mic_ = mic_down; ptt_jack_ = jack_down; onPttChanged(); }
    });
    ptt_poll_->start();
    connect(cq_, &QPushButton::clicked, this, [this] {
        if (!haveStation()) return;
        pickClearCqHz();
        const QString cq = cqText(); if (cq.isEmpty()) return;
        ft_msg_->setText(cq); saveState(); onSend(); });
    connect(cq_text_, &QLineEdit::editingFinished, this, [this] { cq_text_->setText(cq_text_->text().simplified().toUpper()); saveState(); });
    connect(auto_cq_, &QPushButton::clicked, this, [this](bool on) {                       // Auto CQ = the Attended CQ cycle, started and ended from one button
        if (!on) {                                                                            // off: no more CQs, now or after the QSO in progress (user 2026-11-27)
            { QSignalBlocker b(ft_repeat_); ft_repeat_->setChecked(false); } endAttPause(); from_cq_ = false;   // from_cq_ would send a finished QSO back to CQ
            if (seq_ && seq_->stage() == fireside::seq::Stage::Cq) { seq_->stop(); ft_timer_->stop(); ft_pending_.reset(); }   // still calling: a queued CQ is cancelled
            report("Auto CQ off: the over on the air (if any) finishes; no more CQs, also not after the QSO in progress."); updateButtons(); return; }
        report("Auto CQ on: calling CQ, then answering whoever replies, until Auto CQ is turned off or Stop."); ft_repeat_->setChecked(true); cq_->click();
        if (!ft_pending_ && !worker_running_ && !att_pause_) { QSignalBlocker b(ft_repeat_); ft_repeat_->setChecked(false); QSignalBlocker c(auto_cq_); auto_cq_->setChecked(false); }   // not started (the reason is in the status line)
    });
    connect(ft_clear_, &QCheckBox::toggled, this, [this] { saveState(); });
    auto parity_labels = [this] { const bool ft4 = ft_mode_->currentIndex() == 1;
        ft_par_->setItemText(0, ft4 ? "Even (:00 :15 :30 :45)" : "Even (:00 :30)"); ft_par_->setItemText(1, ft4 ? "Odd (:07.5 :22.5 ...)" : "Odd (:15 :45)"); };
    connect(ft_mode_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this, parity_labels] { parity_labels(); saveState(); });
    connect(rx_, &ReceiverPanel::decoderSelected, this, [this](int i) { if ((i == 4 || i == 5) && ft_mode_->currentIndex() != i - 4) ft_mode_->setCurrentIndex(i - 4); });   // send what is being decoded
    connect(ft_msg_, &QLineEdit::editingFinished, this, [this] { saveState(); });
    connect(radio_, &RadioPanel::runningChanged, this, &TransmitCard::onRadioRunning);
    connect(rx_, &ReceiverPanel::dialChanged, this, &TransmitCard::onDial);
    { auto fm_controls = [this] { if (burst_) burst_->setVisible(rx_->modeIndex() == 4 && voice_mode_->currentIndex() == 0); if (am_wide_) am_wide_->setVisible(rx_->modeIndex() == 2 && voice_mode_->currentIndex() == 0); };
      connect(rx_, &ReceiverPanel::modeChanged, this, fm_controls); connect(voice_mode_, &QComboBox::currentIndexChanged, this, fm_controls); fm_controls(); }
    if (!no_settings()) { QSettings q("fireside", "transmit"); power_->setValue(q.value("tune_w", 3).toDouble()); thr_->setCurrentIndex(std::clamp(q.value("thr", 2).toInt(), 0, 6)); auto_restore_->setChecked(q.value("auto_restore", true).toBool()); if (am_wide_) am_wide_->setChecked(q.value("am_wide", false).toBool()); mirror_->setChecked(q.value("mirror_q", true).toBool());
                           ft_msg_->setText(q.value("ft_msg", ft_msg_->text()).toString()); cq_text_->setText(q.value("cq_text").toString()); ft_hz_->setValue(q.value("ft_hz", 1500).toInt()); ft_w_->setValue(q.value("ft_w", 5).toDouble());
                           ft_mode_->setCurrentIndex(q.value("ft_mode", 0).toInt()); ft_par_->setCurrentIndex(q.value("ft_par", 0).toInt()); auto_seq_->setChecked(q.value("auto_seq", true).toBool()); hunt_idle_->setChecked(q.value("hunt_idle", false).toBool()); ft_clear_->setChecked(q.value("ft_clear", true).toBool()); 
                           space_ptt_->setChecked(q.value("space_ptt", false).toBool()); mic_ptt_->setChecked(q.value("mic_ptt", true).toBool()); key_ptt_->setChecked(q.value("key_ptt", false).toBool()); }
    for (auto* c : {space_ptt_, mic_ptt_, key_ptt_}) connect(c, &QCheckBox::toggled, this, [this] { saveState(); });   // after loading: remembered
    connect(auto_seq_, &QCheckBox::toggled, this, [this](bool on) { if (!on && seq_) seq_->stop(); hunt_idle_->setEnabled(on); saveState(); });
    hunt_idle_->setEnabled(auto_seq_->isChecked());
    connect(hunt_idle_, &QCheckBox::toggled, this, [this](bool on) {                       // the hunt answers while only listening, then back to listening (user 2026-12-02)
        saveState(); if (on) auto_hold_ = false;                                            // ticking it is the operator's go-ahead (as CQ / Send)
        report(on ? "Call needed when idle: listening for needed-DXCC stations calling CQ; one is answered by itself, then back to listening (no CQ). Untick or Stop to end it."
                  : "Call needed when idle: off (needed stations are still queued; only CQ / Auto CQ calls them).");
        if (on) QTimer::singleShot(0, this, [this] { neededHeard(QString()); }); });   // one already waiting at the top: now
    connect(power_, qOverload<double>(&QDoubleSpinBox::valueChanged), this, [this] { saveState(); }); connect(thr_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this] { saveState(); });
    connect(auto_restore_, &QCheckBox::toggled, this, [this] { saveState(); });
    last_band_ = txm::band_of(rx_->dialHz());
    updateButtons(); updateMemoryLabel();
}
void TransmitCard::connectTrip() {
    if (!tx_) return;
    QPointer<TransmitCard> me(this);                                                         // the hook runs on the worker thread: hand the reason to the GUI thread
    tx_->set_trip_hook([me](const std::string& why) { if (me) { me->job_tripped_ = true; const QString q = QString::fromStdString(why); QMetaObject::invokeMethod(me.data(), [me, q] { if (me) emit me->safetyTrip(q); }, Qt::QueuedConnection); } });
}
TransmitCard::~TransmitCard() { if (cw_keys_) cw_keys_->stop(); extCancel(); ext_allowed_ = false; if (tx_) tx_->abort(); if (worker_.joinable()) worker_.join(); }

// ---- keying by other programs over CAT --------------------------------------------------------------------------------------------------
struct TransmitCard::ExtPtt : rigctl::PttRequest {
    TransmitCard* c;
    explicit ExtPtt(TransmitCard* t) : c(t) {}
    bool request_ptt(int client, bool on) override { return c->requestExt(client, on); }
    void heartbeat(int client) override { c->extHeartbeat(client); }
};
// ---- the auto options over CAT (user 2026-12-07): exactly the clicks on this card, with their checks ----------------------------------
struct TransmitCard::CatAuto : rigctl::AutoControl {
    TransmitCard* c;
    explicit CatAuto(TransmitCard* t) : c(t) {}
    int get_auto(const std::string& n, bool& on) override {
        if (n == "stop") { on = false; return rigctl::kOk; }
        QAbstractButton* b = c->catAutoButton(n); if (!b) return rigctl::kEInval;
        on = b->isChecked(); return rigctl::kOk;
    }
    int set_auto(const std::string& n, bool on) override { return c->catSetAuto(n, on); }
    int get_power(const std::string& n, double& w) override { QDoubleSpinBox* b = c->catPowerBox(n); if (!b) return rigctl::kEInval; w = b->value(); return rigctl::kOk; }
    int set_power(const std::string& n, double w) override { return c->catSetPower(n, w); }
    int command(const std::string& n, const std::vector<std::string>& a, std::string& r) override { return c->cat_commands_ ? c->cat_commands_(n, a, r) : rigctl::kENavail; }
    int get_schedule(std::string& s) override { if (!c->schedule_status_) return rigctl::kENavail; s = c->schedule_status_().toStdString(); return rigctl::kOk; }
};
QDoubleSpinBox* TransmitCard::catPowerBox(const std::string& n) const {   // the CAT names of the card's power boxes (user 2026-12-11)
    if (n == "ft") return ft_w_; if (n == "voice") return voice_w_; if (n == "cw") return cw_w_; if (n == "wspr") return wspr_w_; if (n == "cat") return ext_w_;
    return nullptr;
}
int TransmitCard::catSetPower(const std::string& n, double w) {   // as typing it in the box: its range, its saved setting; the over's limits are unchanged
    QDoubleSpinBox* b = catPowerBox(n);
    if (!b) return rigctl::kEInval;
    if (w < b->minimum() || w > b->maximum()) { emit message(QString(auto_src_ + ": %1 power %2 W refused: the box takes %3-%4 W").arg(QString::fromStdString(n)).arg(w).arg(b->minimum()).arg(b->maximum())); return rigctl::kEInval; }
    if (worker_running_) { emit message(QString(auto_src_ + ": %1 power refused while transmitting").arg(QString::fromStdString(n))); return rigctl::kERejected; }
    b->setValue(w); emit message(QString(auto_src_ + ": %1 power %2 W").arg(QString::fromStdString(n)).arg(b->value()));
    return rigctl::kOk;
}
QAbstractButton* TransmitCard::catAutoButton(const std::string& n) const {   // the CAT names of the card's auto options. Not here on purpose:
    // "Let other programs key" (CAT must never grant itself keying), the PTT sources, VOX and the hardware options.
    if (n == "seq") return auto_seq_;            // Auto sequence + log (auto reply)
    if (n == "needed") return hunt_idle_;        // Call needed when idle
    if (n == "cq") return auto_cq_;              // Auto CQ
    if (n == "attended") return ft_repeat_;      // Attended CQ
    if (n == "clear") return ft_clear_;          // Clear freq
    if (n == "atu") return auto_restore_;        // restore the ATU on band change
    if (n == "wspr") return wspr_beacon_;        // WSPR beacon
    if (n == "wspr_upload") return wspr_upload_; // upload WSPR spots
    if (extra_auto_) return extra_auto_(n);      // the Log tab's hunt ticks: "hunt", "hunt_band" (user 2026-12-17)
    return nullptr;
}
rigctl::AutoControl* TransmitCard::autoControl() { if (!cat_auto_) cat_auto_ = std::make_unique<CatAuto>(this); return cat_auto_.get(); }
int TransmitCard::catSetAuto(const std::string& n, bool on) {
    if (n == "stop") { if (on) { emit message(auto_src_ + ": Stop"); stop_->click(); } return rigctl::kOk; }   // the Stop button: unkeys, cancels what is queued
    QAbstractButton* b = catAutoButton(n);
    if (!b) return rigctl::kEInval;
    if (b->isChecked() == on) return rigctl::kOk;
    if (!on && !b->isEnabled()) { b->setChecked(false); return rigctl::kOk; }               // e.g. "needed" greyed by Auto sequence off: off is never refused
    if (on && !b->isEnabled()) { emit message(QString(auto_src_ + ": auto option \"%1\" refused: not available now (as on the card)").arg(QString::fromStdString(n))); return rigctl::kERejected; }
    emit message(QString(auto_src_ + ": auto option \"%1\" %2").arg(QString::fromStdString(n), on ? "on" : "off"));
    b->click();                                                                              // the card's own handler: same checks, same messages
    return b->isChecked() == on ? rigctl::kOk : rigctl::kERejected;                          // Auto CQ unticks itself when it could not start (reason on the status line)
}
rigctl::PttRequest* TransmitCard::pttRequest() { if (!ext_) ext_ = std::make_unique<ExtPtt>(this); return ext_.get(); }
static qint64 now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void TransmitCard::extHeartbeat(int client) { if (client == ext_owner_) ext_beat_ms_ = now_ms(); }
bool TransmitCard::extActive() const {                                       // asked by the over's loop on the worker thread
    std::lock_guard<std::mutex> l(ext_m_);
    if (ext_closing_) return false;                                          // voice() unkeys on the first no: stay no until the over has ended
    const bool on = ext_ptt_ && ext_allowed_ && now_ms() - ext_beat_ms_ < ext_watchdog_ms_;
    if (!on) ext_closing_ = true;
    return on;
}
void TransmitCard::extCancel() { std::lock_guard<std::mutex> l(ext_m_); ext_ptt_ = false; ext_rekey_ = false; }
void TransmitCard::extOverEnded(bool may_restart) {
    int again = -1;
    {
        std::lock_guard<std::mutex> l(ext_m_);
        if (!ext_over_) return;                                              // not the program's over
        if (ext_rekey_ && may_restart) again = ext_owner_;
        ext_ptt_ = false; ext_owner_ = -1; ext_over_ = false; ext_closing_ = false; ext_rekey_ = false;   // the program's next T 1 starts a new over
    }
    if (again >= 0) requestExt(again, true);                                 // it re-keyed while its last over was unkeying: all the checks again
}
bool TransmitCard::requestExt(int client, bool on) {                         // GUI thread (the CAT sockets live here)
    if (!on) {                                                               // releasing is never refused; a running over sees it and unkeys
        std::lock_guard<std::mutex> l(ext_m_);
        if (client == ext_owner_) { ext_ptt_ = false; ext_rekey_ = false; }   // also drops a re-key held while the last over closes
        return true;
    }
    auto refuse = [&](const QString& why) { report("Transmit request from another program refused: " + why + "."); return false; };
    if (!ext_allow_->isChecked()) return refuse("\"Let other programs key\" is off");
    if (!tx_ || !tx_->armed()) return refuse("transmit is not ready");
    {
        std::lock_guard<std::mutex> l(ext_m_);
        if (ext_over_) {
            if (client != ext_owner_) return refuse("another program is transmitting");
            if (ext_closing_) ext_rekey_ = true;                             // the over is already unkeying: start a new one when it has ended (extOverEnded)
            else { ext_ptt_ = true; ext_beat_ms_ = now_ms(); }
            return true;
        }
    }
    if (worker_running_ || ft_pending_) return refuse("this app is transmitting or has an over queued");
    const double hz = rx_->dialHz(); const int band = txm::band_of(hz);
    if (band < 0) return refuse("the dial is outside the amateur bands");
    if (!(tx_->k_for(band) > 1000)) return refuse("this band is not calibrated for transmit: run firesidecal (into a dummy load)");
    if (!simulated_ && !fw_iso_duplex_running()) return refuse("it needs the direct FireWire stream (48 / 96 / 192 on the Radio screen) so receive keeps running");
    QString err; voice_in_ = audio_ ? audio_->openExternalInput(&err) : nullptr;
    if (!voice_in_) return refuse("cannot open \"Fireside TX audio\" (" + err + ")");
    txc::VoiceOptions v; v.o.rate = simulated_ ? 48000 : txRate(); v.o.mirror_q = mirror_->isChecked(); v.o.tx_ant = txAnt();
    v.peak_w = ext_w_->value(); v.max_key_s = kExtMaxKeyS; v.chain = tx::data_chain_defaults(); v.lsb = rx_->modeIndex() == 1;
    if (!(v.o.rate > 0)) { voice_in_.reset(); return refuse("no playback rate for transmit"); }
    const double mhz = hz / 1e6; auto* in = voice_in_.get();
    { std::lock_guard<std::mutex> l(ext_m_); ext_owner_ = client; ext_beat_ms_ = now_ms(); ext_ptt_ = true; ext_over_ = true; ext_closing_ = false; ext_rekey_ = false; }
    run(QString("Keyed by another program over CAT: %1 on %2 MHz, up to %3 W").arg(v.lsb ? "LSB" : "USB").arg(mhz, 0, 'f', 4).arg(v.peak_w, 0, 'f', 0), false,
        [this, mhz, v, in](txc::TxControl& t) {
            txc::VoiceResult r;
            try { r = t.voice(mhz, *in, [this] { return extActive(); }, v, [this](const txc::Progress& p) { std::lock_guard<std::mutex> l(m_); last_ = p; have_last_ = true; }); }
            catch (...) { std::lock_guard<std::mutex> l(ext_m_); ext_ptt_ = false; ext_rekey_ = false; throw; }   // a throw is a safety stop: no restart
            bool quiet;
            {
                std::lock_guard<std::mutex> l(ext_m_); ext_closing_ = true;                          // a T 1 from here on is held for extOverEnded
                quiet = ext_ptt_ && now_ms() - ext_beat_ms_ >= ext_watchdog_ms_;
                if (quiet || r.unkey_failed || !r.keyed) ext_rekey_ = false;                         // these never restart by themselves
                ext_ptt_ = false;
            }
            if (r.unkey_failed) { unkey_failed_ = true; return QString("UNKEY FAILED: ") + QString::fromStdString(r.stop); }
            if (!r.keyed) return QString("Other program: not keyed: ") + QString::fromStdString(r.why_not.empty() ? r.stop : r.why_not);
            QString stop = QString::fromStdString(r.stop); if (quiet) stop = "the program stopped talking to us for 15 s";
            if (quiet) QMetaObject::invokeMethod(this, [this] { emit safetyTrip("the other program stopped talking to us for 15 s"); }, Qt::QueuedConnection);
            return QString("Other program's over: %1, %2 s, peak %3 W (set %4 W)").arg(stop).arg(r.seconds, 0, 'f', 1).arg(r.max_fwd_w, 0, 'f', 1).arg(v.peak_w, 0, 'f', 0);
        });
    if (!worker_running_) { { std::lock_guard<std::mutex> l(ext_m_); ext_ptt_ = false; ext_owner_ = -1; ext_over_ = false; } voice_in_.reset(); return refuse("the transmit worker did not start"); }
    return true;
}

void TransmitCard::setSimulatedRadio(sim::RadioModel* m) {
    sim_radio_ = m; if (!m) return;
    const QString p = findBackup(); QFile f(p);
    if (!p.isEmpty() && f.open(QIODevice::ReadOnly)) {            // the simulated radio carries the same EEPROM as the backup, so Arm works in practice mode
        const QByteArray a = f.readAll(); m->eeprom.assign(a.begin(), a.end());
        const auto c = txs::from_image(m->eeprom); if (c.valid) { m->meter = c.meter; m->pa_from_level = true; }
    }
}
QString TransmitCard::findBackup() {
    if (!no_settings()) { QSettings q("fireside", "transmit"); const QString p = q.value("backup").toString(); if (!p.isEmpty() && QFileInfo::exists(p)) return p; }
    QDir d(backupDir()); const auto l = d.entryInfoList({"F5K_*_trx.bin"}, QDir::Files, QDir::Time);
    return l.isEmpty() ? QString() : l.first().absoluteFilePath();
}
QString TransmitCard::backupDir() {
    const QString e = qEnvironmentVariable("FIRESIDE_BACKUP_DIR"); if (!e.isEmpty()) return e;
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/fireside/backups";
}
double TransmitCard::playbackRate() {
    const QString card = dice_card(); if (card.isEmpty()) return 0;
    for (int n = 0; n < 16; ++n) {
        QFile c(QString("/proc/asound/card%1/id").arg(n)); if (!c.open(QIODevice::ReadOnly) || QString::fromUtf8(c.readAll()).trimmed() != card) continue;
        QFile f(QString("/proc/asound/card%1/firewire/formation").arg(n)); if (!f.open(QIODevice::ReadOnly)) return 0;
        for (const QString& l : QString::fromUtf8(f.readAll()).split('\n')) if (l.trimmed().startsWith("Rx 0:")) {
            const auto p = l.trimmed().mid(5).split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
            if (p.size() >= 3) { if (p[0].toInt() >= 8) return 48000; if (p[1].toInt() >= 8) return 96000; if (p[2].toInt() >= 8) return 192000; }
        }
    }
    return 0;
}
txc::PcmFactory TransmitCard::pcmFactory() const {
    if (simulated_) { std::atomic<double>* lv = sim_radio_ ? &sim_radio_->level : nullptr; return [lv](double rate) { return std::unique_ptr<IPcmOut>(new NullPcm(rate, lv)); }; }
    const std::string dev = "hw:CARD=" + dice_card().toStdString() + ",DEV=0";
    return [dev](double rate) -> std::unique_ptr<IPcmOut> {
        double r = 0; if (fw_iso_duplex_running(&r) && r == rate) return open_fw_iso_out();   // duplex: our own FireWire stream, receive keeps running
        return open_alsa_play(dev, rate, 8, 1024); };
}

bool TransmitCard::ask(const QString& title, const QString& text) {
    if (auto_confirm_ >= 0) return auto_confirm_ == 1;
    return QMessageBox::question(this, title, text, QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}
void TransmitCard::report(const QString& m) { status_->setText(m); emit message("Transmit: " + m); }
QString TransmitCard::statusText() const { return status_->text(); }

void TransmitCard::run(const QString& what, bool pauses_receive, std::function<QString(txc::TxControl&)> job) {
    const bool atu_job = std::exchange(atu_job_, false);
    if (worker_running_ || !tx_) return;
    // 2026-12-05/06: a band change while another job ran (a restore, the arming) left the ATU on the old band's relays, and the next over keyed into
    // SWR 7.9 / 26 W reflected (the gate stopped both). Any job that may transmit now sets this band's stored relays first (no RF) if they differ.
    if (int band, ant; !atu_job && atuDue(band, ant)) {
        atu_band_ = band; atu_ant_ = ant;
        job = [this, band, ant, job](txc::TxControl& t) {
            std::string msg; t.restore_relays(band, ant, [&](const std::string& m) { msg = m; });
            const QString s = QString::fromStdString(msg); QMetaObject::invokeMethod(this, [this, s] { emit message("Transmit: before keying: " + s); }, Qt::QueuedConnection);   // the log only: the job's own result owns the status line
            return job(t);
        };
    }
    if (worker_.joinable()) worker_.join();
    worker_running_ = true; job_tripped_ = false; { std::lock_guard<std::mutex> l(m_); have_last_ = false; }
    if (pauses_receive) pauseReceive();                                                      // the ALSA playback and our receive stream cannot share the radio
    report(what + " ..."); updateButtons();
    auto tx = tx_;
    worker_ = std::thread([this, tx, job] {
        QString res; bool threw = false; try { res = job(*tx); } catch (const std::exception& e) { res = QString("failed: ") + e.what(); threw = true; }
        const bool tripped = job_tripped_.exchange(false) || threw;                             // the core's trip hook fired for this job (or it threw)
        job_end_utc_ = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();   // the playback is closed by now
        QMetaObject::invokeMethod(this, [this, res, tripped]() mutable {
            if (worker_.joinable()) worker_.join();
            worker_running_ = false;
            QTimer::singleShot(0, this, [this] { ensureAtu(); });                                    // a band change missed while this job ran: restore now (no RF)
            const QString rxnote = resumeReceive(); { QSignalBlocker b(arm_); arm_->setChecked(tx_ && tx_->armed()); }   // a refused arm springs back
            const bool sent_ok = res.endsWith(" #sent");
            // A safety stop ends the sequence and any repeat: nothing is retried by itself. Decided by the core's own trip signal (TxControl::set_trip_hook,
            // from the gate's stop reason) or an exception, never by reading the status text (an S-meter check or ATU restore message may say "failed").
            const bool safety = (!sent_ok && tripped) || rx_hold_;                                  // receive lost: ends like a safety stop (nothing resumes by itself)
            if (safety) {
                { QSignalBlocker b(ft_repeat_); ft_repeat_->setChecked(false); } ft_timer_->stop(); ft_pending_.reset();
                follow_pending_ = false; auto_tried_.clear(); from_cq_ = false; if (seq_) seq_->stop();
                res += rx_hold_ && !tripped ? "  Receive stopped: auto transmit stays off until you press CQ or Send, or double-click a station." : "  Stopped: nothing is retried after a safety stop.";
            }
            if (sent_ok) takeLog();                                                                  // the over that completed a QSO has gone out: log it
            noteSeqEnd(!safety);                                                                     // after a safety stop: announce the end, but never go on to the next caller
            bool resend = !safety && (sent_ok && ft_repeat_->isChecked() && !(seq_ && seq_->stage() != fireside::seq::Stage::Idle)) || (seq_ && seq_->active() && !res.startsWith("Not sent"));
            bool att_pause = false, att_cq = false;                                             // Attended CQ: 6 calls, then a pause (CQ) or back to CQ (a typed message)
            if (!safety && sent_ok && ft_repeat_->isChecked()) {
                const bool plain = !(seq_ && seq_->stage() != fireside::seq::Stage::Idle), seq_cq = seq_ && seq_->stage() == fireside::seq::Stage::Cq;
                if (seq_cq || (plain && last_sent_.startsWith("CQ "))) { if (++att_count_ >= att_calls_) { resend = false; att_pause = true; } }
                else if (plain && ++att_count_ >= att_calls_) { resend = false; att_cq = true; }
            }
            if (seq_ && seq_->active() && !seq_->describe().empty())   // an ended QSO ("gave up") is not repeated after later jobs
                res += "  " + QString::fromStdString(seq_->describe()) + ".";
            if (res.endsWith(" #sent")) res.chop(6);
            report(res + rxnote); saveState(); updateButtons(); updateMemoryLabel();
            if (resend) QTimer::singleShot(200, this, [this, g = stop_gen_] { if (g == stop_gen_) queueSend(); });   // Stop in between cancels it             // calling: the next slot of the same parity
            if (!resend && !safety) QTimer::singleShot(300, this, [this] { autoNext(); });               // an ended QSO waiting for this over to finish
            if (safety) needed_pending_ = false;
            else if (needed_pending_) QTimer::singleShot(250, this, [this, g = stop_gen_] { if (g == stop_gen_) callNeeded(); });   // a needed station heard during our CQ over: after the CQ's resend is queued
            if (att_pause) startAttPause();
            if (att_cq) QTimer::singleShot(300, this, [this, g = stop_gen_] {
                if (g != stop_gen_ || !ft_repeat_->isChecked() || worker_running_ || ft_pending_ || (seq_ && seq_->active())) return;
                report(QString("Attended CQ: \"%1\" was sent %2 times, back to CQ.").arg(last_sent_).arg(att_calls_)); cq_->click(); });
            voice_in_.reset(); vox_over_in_.reset();                                            // a voice over's input (a PC capture lives on this thread; the worker has been joined)
            if (after_arm_) { auto d = std::move(after_arm_); after_arm_ = nullptr; d(); }               // start-up: receiving starts once the check is done
            if (wspr_on_) {                                                                        // the beacon: on to its next slot, or stopped (a limit, a refusal)
                if (safety || (res.startsWith("Not sent") && !res.contains("missed its slot"))) wsprOff("WSPR beacon stopped: " + res);
                else QTimer::singleShot(200, this, [this, g = stop_gen_] { if (g == stop_gen_ && wspr_on_) scheduleWspr(); });
            }
            extOverEnded(!safety);                                                                  // a program re-keyed while its last over was unkeying
            if (unkey_failed_) { unkey_failed_ = false; if (auto_confirm_ < 0) QMessageBox::critical(this, "The radio may still be transmitting",
                "The unkey command did not get through (three tries, then 2 s of retries).\n\nPower the radio off now (front panel), then check the FireWire connection.\n\n" + res); }
            if (after_job_) { auto f = after_job_; f(res, safety); }                                  // the load calibration: its next step (or its end after a safety stop)
        }, Qt::QueuedConnection);
    });
}

double TransmitCard::txRate() { double r = 0; return fw_iso_duplex_running(&r) ? r : playbackRate(); }   // duplex: the stream's rate
void TransmitCard::pauseReceive() {
    if (simulated_ || paused_live_) return;
    if (fw_iso_duplex_running()) {                                                           // duplex: receive keeps running; just read the slot so far
        // Once per over (2026-12-10): startSend reads the slot, then run() called this again. On a busy band the first read ends after the slot
        // boundary, and the second then waited ~3 s for the full decode of that slot: the over started 3-5 s late or missed its slot.
        const qint64 now = QDateTime::currentMSecsSinceEpoch(); if (now - peeked_ms_ < 5000) return;
        peeked_ms_ = now; rx_->peekDecode(); return; }
    paused_rate_ = rx_->liveRate(); paused_live_ = rx_->closeLive();                        // closeLive decodes the slot heard so far first (an answer to us)
}
QString TransmitCard::resumeReceive() {
    QString rxnote;
    if (paused_live_ && !simulated_) {                                                       // receive back as it was, and say so
        auto utc = [] { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); };
        const double t_resume = utc();
        QElapsedTimer t; t.start(); const bool ok = paused_rate_ ? rx_->loadLiveDirect(paused_rate_) : rx_->openLiveAuto();
        const double now = utc(), slot = ft_mode_->currentIndex() == 1 ? 7.5 : 15.0;
        QString phases;
        if (unkeyed_utc_.load() > 0) {                                                        // where the time went (status + the message log)
            const double a = job_end_utc_.load() - unkeyed_utc_.load(), b = t_resume - job_end_utc_.load(), c = now - t_resume;
            phases = QString(" After the over: unkey to playback closed %1 s, to GUI %2 s, stream restart %3 s, total %4 s.").arg(a, 0, 'f', 2).arg(b, 0, 'f', 2).arg(c, 0, 'f', 2).arg(a + b + c, 0, 'f', 2);
            emit message("Transmit:" + phases);
            unkeyed_utc_ = 0;
        }
        const double into = std::fmod(now, slot), late = into < slot / 2 ? into : into - slot;   // seconds after (+) or before (-) a slot boundary
        const QString when = QString(" (stream restart %1 s, %2 s %3 the slot boundary%4)").arg(t.elapsed() / 1000.0, 0, 'f', 1).arg(std::fabs(late), 0, 'f', 1).arg(late < 0 ? "before" : "after")
                             .arg(late > 0.4 ? ": that slot is lost" : "");
        rxnote = ok ? (paused_rate_ ? QString(" Receive resumed (%1 kHz direct)").arg(paused_rate_ / 1000) + when + "." : QString(" Receive resumed") + when + ".")
                    : QString(" Receive did NOT resume: press 48 / 96 / 192 in the Source card.");
        rxnote += phases;
    }
    paused_rate_ = 0; paused_live_ = false; return rxnote;
}
QString TransmitCard::myGrid4() {
    QString grid = my_grid_ ? my_grid_() : QString();                                       // the Wavelog station profile's grid
    if (grid.size() < 4) { const QStringList w = ft_msg_->text().split(' ', Qt::SkipEmptyParts); if (w.size() >= 3 && w[0] == "CQ" && w.last().size() == 4) grid = w.last(); }   // else the grid in our CQ
    if (grid.size() < 4) return QString();                                                   // unknown: never a made-up locator
    return grid.left(4).toUpper();
}
bool TransmitCard::haveStation() {
    if (!rx_->myCall().isEmpty() && !myGrid4().isEmpty()) return true;
    report("Set your station first: your callsign in the Decoder card's My call box (or the Log tab), and your 4-character locator in the Log tab's station "
           "profile or by typing a CQ here once (CQ YOURCALL GRID). Nothing was sent.");
    return false;
}
fireside::seq::Sequencer& TransmitCard::sequencer() {
    const QString grid = myGrid4();
    const QString me = rx_->myCall();                                                       // callers have checked haveStation(): never another station's call
    if (!seq_ || QString::fromStdString(seq_->describe()).isEmpty()) {
        const auto keep = seq_ ? seq_->unfinished() : std::optional<fireside::seq::Unfinished>{};   // a QSO given up on stays finishable by its late RR73
        auto reported = seq_ ? seq_->reported() : std::set<std::string>{};                  // who has had a report from us
        seq_ = test_tries_ > 0 ? std::make_unique<fireside::seq::Sequencer>(me.toStdString(), grid.left(4).toUpper().toStdString(), test_tries_)
                               : std::make_unique<fireside::seq::Sequencer>(me.toStdString(), grid.left(4).toUpper().toStdString());
        seq_->remember(keep); seq_->remember_reported(std::move(reported));
    }
    return *seq_;
}
namespace {
// the slot parity a decoder line was heard in, from its HHMMSS label (S000-style labels of a file: index = number)
int line_parity(const QString& line, bool ft4) { return fireside::seq::line_parity(line.toStdString(), ft4); }
}  // namespace
void TransmitCard::pickClearCqHz() {
    if (!ft_clear_->isChecked()) return;
    const bool ft4 = ft_mode_->currentIndex() == 1; const int mine = ft_par_->currentIndex();
    std::vector<fireside::seq::HeardSignal> heard;
    for (const auto& h : rx_->recentFtx(ft4 ? 60000 : 120000)) heard.push_back({h.first, line_parity(h.second, ft4)});   // the last 8 slots
    const double hi = fireside::bandplan::ft_audio_ceiling_hz(rx_->dialHz());           // 80 m: the FT4 dial is 2 kHz above FT8's, so FT8 stays under 2000 Hz
    const int was = ft_hz_->value(); const int now = int(std::lround(std::min(fireside::seq::clear_tx_hz(heard, mine, was, ft4, 300, hi), hi - (ft4 ? 83.3 : 50.0))));
    if (now != was) { ft_hz_->setValue(now); emit message(QString("Transmit: CQ moved from %1 Hz to %2 Hz, clear of the %3 station(s) heard").arg(was).arg(now).arg(heard.size())); }
}
QString TransmitCard::qsoText() const { return seq_ ? QString::fromStdString(seq_->describe()) : QString(); }
QString TransmitCard::messageText() const { return ft_msg_->text(); }
double TransmitCard::recentTxPowerW() const { return QDateTime::currentSecsSinceEpoch() - last_tx_t_.load() < 600 ? last_tx_w_.load() : 0.0; }
void TransmitCard::replyTo(const QString& line) {
    if (!auto_seq_->isChecked()) return;
    if (!auto_reply_) { auto_tried_.clear(); from_cq_ = false; follow_pending_ = false; rx_hold_ = false; auto_hold_ = false; }   // the operator's own choice: a fresh start
    int snr = 0; const std::string text = fireside::logbook::ftx_line_text(line.toStdString(), &snr); const auto h = fireside::seq::parse(text, snr);
    if (!h.ok) { report("That line has nothing to answer."); return; }
    if (!auto_reply_ && !fireside::decode::callsign_prefix_known(h.from)) {                // the operator's double-click on a callsign no country uses: only on a second click
        const QString who = QString::fromStdString(h.from); const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (who != odd_call_ || now - odd_call_ms_ > 15000) { odd_call_ = who; odd_call_ms_ = now; report(QString("%1 has a prefix no country uses: most likely a false decode. Double-click it again to answer anyway.").arg(who)); return; }
        odd_call_.clear();
    }
    if (!haveStation()) return;
    if (const bool idle = !seq_ || !seq_->active(); (idle ? sequencer() : *seq_).unprompted_r(h)) {   // their R-report, but we never sent them a report
        const QString who = QString::fromStdString(h.from); const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (auto_reply_) { report(QString("Not answering %1 by itself: an R-report, but we never sent them a report (most likely a false decode)").arg(who)); return; }
        if (who != odd_call_ || now - odd_call_ms_ > 15000) { odd_call_ = who; odd_call_ms_ = now; report(QString("%1 sends an R-report, but we never sent them a report: most likely a false decode. Double-click it again to answer anyway.").arg(who)); return; }
        odd_call_.clear(); seq_->mark_reported(h.from);
    }
    if (seq_ && seq_->active() && seq_->stage() != fireside::seq::Stage::Cq && !QString::fromStdString(seq_->dx()).contains(QString::fromStdString(h.from))) {
        // answering someone else mid-QSO (a queue double-click): the old QSO ends properly first, so the pane closes it and a needed station rests 30 min
        // (bug 2026-11-30: 7Z1XX was replaced, never ended, and queued again two minutes later)
        const QString old = QString::fromStdString(seq_->dx()); seq_->cancel(false); noteSeqEnd(false); follow_pending_ = false;
        report(QString("QSO with %1 broken off: answering %2 instead.").arg(old, QString::fromStdString(h.from)));
    }
    if (seq_) seq_->stop();
    auto& sq = sequencer();
    if (!sq.reply_to(h)) { report("Nothing to answer in: " + QString::fromStdString(text)); return; }
    if (sq.resumed()) {                                                                     // the late RR73 / 73 of a QSO we gave up on
        if (!sq.active()) { report(QString("%1: their 73 came after we gave up: the QSO is logged with its reports.").arg(QString::fromStdString(sq.dx()))); ended_for_.clear(); logged_for_.clear(); takeLog(); updateButtons(); return; }
        if (QString::fromStdString(sq.dx()) == gave_up_call_ && gave_up_hz_ > 0) ft_hz_->setValue(gave_up_hz_);   // our 73 where they were listening for us
    }
    { QSignalBlocker b(ft_par_); ft_par_->setCurrentIndex(1 - line_parity(line, ft_mode_->currentIndex() == 1)); }   // our slots are the other parity
    att_count_ = 0; endAttPause();                                                          // Attended CQ stays ticked: when this QSO ends, back to CQ
    ft_msg_->setText(QString::fromStdString(sq.current())); saveState(); ended_for_.clear(); logged_for_.clear(); emit qsoPartner(QString::fromStdString(sq.dx()));
    ft_timer_->stop(); ft_pending_.reset();
    if (tx_ && tx_->armed() && !worker_running_) queueSend(); else report(QString("Reply ready: %1 (%2). Transmit is not ready yet.").arg(ft_msg_->text(), ft_par_->currentText()));
}
bool TransmitCard::catCall(const QString& call, int df, int their_parity, QString& why) {
    const bool ft4 = rx_->decoderIndex() == 5;
    const auto refuse = [&](const QString& r) { why = r; report(QString("CAT: call %1 refused: %2").arg(call, r)); return false; };
    if (rx_->decoderIndex() != 4 && !ft4) return refuse("FT8 or FT4 is not selected");
    if (rx_->isIgnored(call)) return refuse("it is on the ignore list");
    if (!transmitReady()) return refuse("transmit is not ready");
    if (wspr_on_) return refuse("the WSPR beacon is on");
    if (qsoActive()) return refuse("a QSO is running");
    const qint64 rest = cat_rest_.value(call, 0), now = QDateTime::currentMSecsSinceEpoch();
    if (rest > now) return refuse(QString("no answer last time: resting %1 min more").arg((rest - now + 59999) / 60000));
    if (!haveStation()) return refuse("no callsign and locator set");
    if (!auto_seq_->isChecked()) { report("CAT: Auto sequence on, for the call"); auto_seq_->click(); }
    const auto heard = rx_->lastHeard(call);
    int snr = -15; fireside::seq::Heard h;
    if (heard.ms) h = fireside::seq::parse(fireside::logbook::ftx_line_text(heard.line.toStdString(), &snr), snr);
    const bool fresh = heard.ms && now - heard.ms < 60000;
    const int theirs = fresh ? line_parity(heard.line, ft4) : their_parity >= 0 ? their_parity : heard.ms ? line_parity(heard.line, ft4) : 1 - ft_par_->currentIndex();
    QString line = heard.line;
    if (!fresh || !(h.ok && (h.cq || h.to == rx_->myCall().toStdString()))) {   // not just heard calling CQ or calling us: as if they had called CQ in their slot
        const double slot = ft4 ? 7.5 : 15.0; qint64 n = qint64(std::floor(now / 1000.0 / slot)); if (int(n % 2) != theirs) --n;
        line = QString("%1 %2  0.0 1500 ~  CQ %3 %4").arg(QDateTime::fromMSecsSinceEpoch(qint64(n * slot * 1000), Qt::UTC).toString("HHmmss")).arg(snr, 3).arg(call, rx_->heardGrid(call).left(4)).trimmed();
    }
    const int was_hz = ft_hz_->value();
    { QSignalBlocker b(ft_par_); ft_par_->setCurrentIndex(1 - theirs); }
    if (df > 0) ft_hz_->setValue(df); else pickClearCqHz();
    odd_call_ = call; odd_call_ms_ = now;                                  // named by the program: the "click again" guards are for a stray double-click
    replyTo(line);
    if (!seq_ || !seq_->active() || !QString::fromStdString(seq_->dx()).contains(call)) { ft_hz_->setValue(was_hz); return refuse("the sequencer would not take it (see the status)"); }
    cat_called_ = call; report(QString("CAT: calling %1: %2").arg(call, ft_msg_->text()));
    return true;
}
QString TransmitCard::qsoPartnerNow() const { return qsoActive() ? QString::fromStdString(seq_->dx()) : QString(); }
QString TransmitCard::qsoStageNow() const { return seq_ ? QString(fireside::seq::stage_name(seq_->stage())) : QString(); }
int TransmitCard::qsoTriesNow() const { return seq_ ? seq_->tries() : 0; }
bool TransmitCard::transmitReady() const { return tx_ && tx_->armed(); }
int TransmitCard::ourParity() const { return ft_par_->currentIndex(); }
int TransmitCard::txAudioHz() const { return ft_hz_->value(); }
double TransmitCard::ftPowerW() const { return ft_w_->value(); }
void TransmitCard::heardLine(const QString& line) {
    if (auto_seq_->isChecked() && !auto_hold_ && !rx_hold_ && !(seq_ && seq_->active()) && !worker_running_ && !ft_pending_ && tx_ && tx_->armed()) {   // idle and someone calls us: answer (the queue's top) by itself
        follow_pending_ = true; QTimer::singleShot(300, this, [this, g = stop_gen_] { if (g == stop_gen_) autoNext(); });   // after the line has joined the queue
    }
    if (!seq_ || !auto_seq_->isChecked()) return;
    int snr = 0; const std::string text = fireside::logbook::ftx_line_text(line.toStdString(), &snr); const auto h = fireside::seq::parse(text, snr);   // two statements: argument order is unspecified
    const bool was_cq = seq_->stage() == fireside::seq::Stage::Cq;
    if (seq_->heard(h)) {
        if (seq_->resumed()) { finishLate(line, was_cq); return; }
        if (was_cq && seq_->stage() != fireside::seq::Stage::Cq) {                             // someone answered our CQ: afterwards, back to CQ
            from_cq_ = true; ended_for_.clear(); logged_for_.clear();                           // a new QSO, even with a station we just gave up on or worked
            if (att_pause_) {                                                                   // answered during the Attended CQ pause: reply in the slot after theirs
                endAttPause(); { QSignalBlocker b(ft_par_); ft_par_->setCurrentIndex(1 - line_parity(line, ft_mode_->currentIndex() == 1)); } saveState();
                if (!seq_->current().empty()) ft_msg_->setText(QString::fromStdString(seq_->current()));
                if (!ft_pending_ && !worker_running_) queueSend();
            }
        }
        emit qsoPartner(QString::fromStdString(seq_->dx()));
        if (!seq_->current().empty()) ft_msg_->setText(QString::fromStdString(seq_->current()));
        report(QString::fromStdString(seq_->describe()) + (seq_->current().empty() ? QString() : QString(": next ") + QString::fromStdString(seq_->current())));
        if (!seq_->active()) { takeLog(); if (!ft_pending_ && !worker_running_) { ft_timer_->stop(); updateButtons(); } }
        else if (seq_->stage() == fireside::seq::Stage::SentRR73 && seq_->tries() == 0 && !ft_pending_ && !worker_running_ && auto_seq_->isChecked())
            queueSend();                                                                  // they repeated their R-report after we had stopped: RR73 once more
    }
}
void TransmitCard::finishLate(const QString& line, bool was_cq) {     // heard: the late RR73 / 73 of the QSO we gave up on (a CQ or nothing running)
    if (seq_->stage() != fireside::seq::Stage::Sent73 && seq_->stage() != fireside::seq::Stage::SentRR73) {   // their 73: logged now; a CQ running carries on
        if (auto l = seq_->take_log()) {
            const QString c = QString::fromStdString(l->call);
            emit logQso(c, QString::fromStdString(l->grid), QString::fromStdString(l->rst_sent), QString::fromStdString(l->rst_rcvd), l->start_utc);
            report(QString("QSO %1: their 73 came after we gave up: logged, sent %2, rcvd %3.").arg(c, QString::fromStdString(l->rst_sent), QString::fromStdString(l->rst_rcvd)));
            emit qsoEnded(c, true);
        }
        return;
    }
    if (was_cq) from_cq_ = true;                                                            // a CQ was running: back to it afterwards
    ended_for_.clear(); logged_for_.clear();
    if (att_pause_) endAttPause();
    { QSignalBlocker b(ft_par_); ft_par_->setCurrentIndex(1 - line_parity(line, ft_mode_->currentIndex() == 1)); }   // the slot after theirs
    if (QString::fromStdString(seq_->dx()) == gave_up_call_ && gave_up_hz_ > 0) ft_hz_->setValue(gave_up_hz_);   // where they were listening for us
    saveState(); ft_msg_->setText(QString::fromStdString(seq_->current())); emit qsoPartner(QString::fromStdString(seq_->dx()));
    report(QString::fromStdString(seq_->describe()) + QString(": their %1 came after we gave up: %2 on %3 Hz")
           .arg(seq_->stage() == fireside::seq::Stage::SentRR73 ? "R-report" : "RR73", seq_->stage() == fireside::seq::Stage::SentRR73 ? "RR73" : "73").arg(ft_hz_->value()));
    if (!worker_running_ && tx_ && tx_->armed()) { ft_timer_->stop(); ft_pending_.reset(); queueSend(); }   // replaces a queued CQ (it was rendered at the CQ's audio frequency)
}
void TransmitCard::takeLog() {
    if (!seq_) return;
    if (auto l = seq_->take_log()) {
        emit logQso(QString::fromStdString(l->call), QString::fromStdString(l->grid), QString::fromStdString(l->rst_sent), QString::fromStdString(l->rst_rcvd), l->start_utc);
        logged_for_ = QString::fromStdString(l->call);                                  // logged; "done" is said when the sequence really ends (RR73 repeats may follow)
    }
    noteSeqEnd();
}
void TransmitCard::noteSeqEnd(bool may_continue) {      // the sequence has ended: say so once in the QSO pane (done = it was logged; else only if it gave up)
    if (!seq_ || seq_->active()) return;
    const QString dx = QString::fromStdString(seq_->dx()); if (dx.isEmpty() || dx == ended_for_) return;
    const bool logged = dx == logged_for_;
    if (!logged && seq_->stage() != fireside::seq::Stage::GaveUp) return;                // stopped before anything was logged: nothing to announce
    if (!logged && seq_->unfinished()) { gave_up_call_ = dx; gave_up_hz_ = ft_hz_->value(); }   // for a late RR73: our 73 goes out where they listened
    ended_for_ = dx; if (!logged && dx == cat_called_) cat_rest_[dx] = QDateTime::currentMSecsSinceEpoch() + 30 * 60000;   // given up: rests 30 min, as a hunted station
    emit qsoEnded(dx, logged);
    if (may_continue) { follow_pending_ = true; QTimer::singleShot(300, this, [this] { autoNext(); }); }
}
void TransmitCard::cancelQso(const QString& call) {
    if (!seq_ || !seq_->active() || call.isEmpty() || !QString::fromStdString(seq_->dx()).contains(call)) return;
    ++stop_gen_; ft_timer_->stop(); ft_pending_.reset(); endAttPause();                      // nothing queued to them goes out
    if (!seq_->cancel()) return;
    gave_up_call_.clear(); gave_up_hz_ = 0;                                                  // ended by hand: a late reply from them does not bring it back
    const bool keyed = worker_running_; if (keyed && tx_) tx_->abort();                      // the over to them stops (as Stop); its end then goes on to the next
    report(QString("QSO with %1 cancelled by hand (not logged)%2.").arg(call, auto_seq_->isChecked() ? ": on to the next station waiting" : ""));
    noteSeqEnd(!keyed);
    if (keyed) follow_pending_ = true;                                                       // the aborted over's end runs autoNext: it needs this to go on (bug 2026-11-30: it stayed silent)
    updateButtons();
}
bool TransmitCard::huntIdle() const {                 // "Call needed when idle": nothing on the air, queued, or in progress (no QSO, no CQ, no beacon)
    return hunt_idle_ && hunt_idle_->isChecked() && !(seq_ && seq_->active()) && !att_pause_ && !worker_running_ && !ft_pending_ && !wspr_on_ && !follow_pending_;
}
void TransmitCard::neededHeard(const QString&) {     // while auto mode is calling CQ (user 2026-11-29), or idle with "Call needed when idle" (2026-12-02); never during a QSO
    const bool calling_cq = (seq_ && seq_->active() && seq_->stage() == fireside::seq::Stage::Cq) || att_pause_;
    if (!auto_seq_->isChecked() || auto_hold_ || rx_hold_ || !tx_ || !tx_->armed() || qsoActive() || !(calling_cq || huntIdle())) return;
    if (worker_running_) { needed_pending_ = true; return; }                                    // our CQ is on the air: right after it
    callNeeded();
}
void TransmitCard::callNeeded() {
    needed_pending_ = false;
    const bool calling_cq = (seq_ && seq_->active() && seq_->stage() == fireside::seq::Stage::Cq) || att_pause_;
    const bool idle = !calling_cq && huntIdle();
    if (!auto_seq_->isChecked() || auto_hold_ || rx_hold_ || !tx_ || !tx_->armed() || qsoActive() || !(calling_cq || idle) || worker_running_) return;
    const auto c = rx_->nextCaller(auto_tried_); if (c.first.isEmpty() || !rx_->isNeededCaller(c.first)) return;   // the top is the needed station (unless one was queued by hand)
    if (calling_cq) { ft_timer_->stop(); ft_pending_.reset(); endAttPause(); if (seq_) seq_->stop(); }   // the CQ waiting for its slot gives way; Attended CQ stays ticked
    if (idle) appLog("transmit", QString("%2: %1 heard while idle: answering (Call needed when idle)").arg(c.first, rx_->huntWhat(c.first)));
    from_cq_ = calling_cq; follow_pending_ = true; autoNext();                                   // autoNext answers the queue's top; afterwards back to CQ, or (idle) to listening
}
void TransmitCard::autoNext() {                         // auto mode, a QSO (or a 2-try call) has ended: answer the next station waiting in the callers area
    if (rx_hold_ || auto_hold_ || !follow_pending_ || !auto_seq_->isChecked() || !tx_ || !tx_->armed() || worker_running_ || ft_pending_ || (seq_ && seq_->active())) return;   // (an over still running: the run's end calls this again)
    follow_pending_ = false;
    for (;;) {                                                                               // the newest waiting caller that can be answered; a sign-off (73, RR73) is skipped
        const auto c = rx_->nextCaller(auto_tried_);
        if (c.first.isEmpty()) break;
        auto_tried_.insert(c.first);
        int snr = 0; const auto h = fireside::seq::parse(fireside::logbook::ftx_line_text(c.second.toStdString(), &snr), snr);
        if (!h.ok || h.seventy3 || h.rr73 || h.rrr) continue;
        if (!fireside::decode::callsign_prefix_known(h.from)) { report(QString("Not answering %1 by itself: no country uses that prefix (most likely a false decode)").arg(c.first)); continue; }
        const bool needed = rx_->isNeededCaller(c.first);                                 // asked before replying: the reply takes them off the queue
        auto_reply_ = true; replyTo(c.second); auto_reply_ = false;
        if (seq_ && seq_->active() && QString::fromStdString(seq_->dx()).contains(c.first)) {
            if (needed) { seq_->limit_tries(kNeededTries); report(QString("Calling %1: %4, calling CQ (%2 tries, then it rests 30 min): %3").arg(c.first).arg(kNeededTries).arg(ft_msg_->text()).arg(rx_->huntWhat(c.first))); return; }
            seq_->limit_tries(kCallerTries); report(QString("Answering %1, who called earlier (%2 tries, then the next one): %3").arg(c.first).arg(kCallerTries).arg(ft_msg_->text()));
            return;
        }
        if (seq_ && seq_->active()) return;                                                  // answering someone (the operator's or this one)
    }
    auto_tried_.clear();
    from_cq_ = false;
    if (ft_repeat_->isChecked()) { report("Auto CQ: no one else is waiting, calling CQ again."); cq_->click(); }   // only Auto CQ calls again by itself (user 2026-11-27)
}

void TransmitCard::offerBackup() {
    auto& s = radio_->session();
    if (worker_running_ || (tx_ && tx_->armed()) || !findBackup().isEmpty()) return;
    if (s.state() != RadioSession::State::Started || !s.allow_write()) return;
    const QString dir = backupDir();
    if (!ask("Save this radio's calibration?",
             "Transmit needs a saved copy of this radio's calibration EEPROM. Each time the app starts it reads the radio's EEPROM again and compares it with this copy "
             "before setting the PA bias from it, so a corrupted EEPROM can never set the PA's bias.\n\n"
             "Read it now and save it to\n" + dir + "?\n\n"
             "It takes about half a minute (the EEPROM is read twice and both reads must match). It is read-only: nothing is written to the radio's EEPROM. Receive carries on.")) {
        report("No EEPROM backup was saved, so transmit stays off. Press Retry transmit check later to be asked again."); { QSignalBlocker b(arm_); arm_->setChecked(false); } return;
    }
    tx_ = s.transmit(pcmFactory()); connectTrip(); tx_->set_iq_tap(tx_tap_);
    if (!tx_) { report("The radio is not started."); return; }
    atu_job_ = true; run("Reading the EEPROM twice and saving a backup", false, [this, dir](txc::TxControl& t) {
        const auto log = [this](const std::string& m) { const QString q = QString::fromStdString(m); QMetaObject::invokeMethod(this, [this, q] { emit message("Transmit: " + q); }, Qt::QueuedConnection); };
        const auto b = t.backup_eeprom(dir.toStdString(), log);
        t.arm(b.image, b.image, log); eeprom_verified_ = true;                       // just read twice and identical: that is the reference for this run
        { const auto cal = rx_level_cal(decode_eeprom(b.image, "TRX")); QMetaObject::invokeMethod(this, [this, cal] { applyRxCal(cal); }, Qt::QueuedConnection); }   // the S-meter's factory table, from the image just verified
        loadState();
        return QString("EEPROM read twice (identical) and saved to %1. Transmit ready: PA bias set.").arg(b.paths.empty() ? dir : QString::fromStdString(b.paths.front()));
    });
}
void TransmitCard::applyRxCal(const RxLevelCal& c) {
    rx_cal_ = c;
    rx_->setRxLevelCal(c.valid, c.meter, c.preamp);
    emit message(c.valid ? QString("S-meter: using the radio's factory RX level table (20 m: meter %1 dB in PowerSDR units = %2 dB here, preamp %3 dB)").arg(c.meter[5], 0, 'f', 1).arg(c.meter[5] + ReceiverPanel::kTableToDbfsDb, 0, 'f', 1).arg(c.preamp[5], 0, 'f', 1)
                         : QString("S-meter: the RX level table is not usable (%1); the meter stays uncalibrated").arg(QString::fromStdString(c.problem)));
}
QString TransmitCard::calibrationPath() {                 // ~/.config/fireside/calibration/F5K_<serial>.txt (the serial from this radio's EEPROM backup)
    const QString b = findBackup(); if (b.isEmpty()) return {};
    QFile f(b); if (!f.open(QIODevice::ReadOnly)) return {};
    const QByteArray a = f.readAll(); const std::vector<uint8_t> v(a.begin(), a.end());
    const auto d = decode_eeprom(v, "TRX"); if (!d.header_valid || d.header.serial.empty()) return {};
    return cfg_dir() + "/calibration/" + QString::fromStdString(fireside::cal::file_name(d.header.serial));
}
fireside::cal::Calibration TransmitCard::readCalibration() {
    if (cal_test_) return cal_test_value_;
    if (no_settings()) return {};
    const QString p = calibrationPath(); if (p.isEmpty()) return {};
    QFile f(p); if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return fireside::cal::parse(f.readAll().toStdString());
}
QString TransmitCard::calibrationStatus() const { return cal_summary_; }
void TransmitCard::loadCheckedCal() {                     // the calibration file's S-meter checks (per band), used before the EEPROM table
    const auto c = readCalibration(); int ready = 0;
    for (int b = 0; b < txm::kBands; ++b) {
        const auto& B = c.bands[size_t(b)];
        if (std::isfinite(B.smeter_db)) rx_->setCheckedCal(b, B.smeter_db, B.preamp_db);
        if (fireside::cal::transmit_ready(B)) ++ready;
    }
    cal_summary_ = ready == 0 ? QString("No calibration for this radio: transmit is off. Close the app and run firesidecal (command line, with a dummy load).")
                              : QString("Calibration: %1 of %2 bands ready for transmit%3. Changed only with firesidecal.").arg(ready).arg(txm::kBands)
                                    .arg(c.written_utc.empty() ? QString() : " (written " + QString::fromStdString(c.written_utc).left(10) + ")");
    if (cal_state_) cal_state_->setText(cal_summary_);
}
void TransmitCard::onArm(bool on) {
    if (!on) { if (tx_) tx_->disarm(); report("Transmit disarmed."); updateButtons(); return; }
    auto& s = radio_->session();
    if (s.state() != RadioSession::State::Started || !s.allow_write()) { QSignalBlocker b(arm_); arm_->setChecked(false); report("Start the radio with Allow writes first."); return; }
    const QString bpath = findBackup();
    if (bpath.isEmpty()) {
        { QSignalBlocker b(arm_); arm_->setChecked(false); }
        report("No EEPROM backup yet (looked in " + backupDir() + "), so transmit is off. Receive works as normal.");
        if (auto_confirm_ < 0 || backup_offer_tests_) QTimer::singleShot(400, this, [this] { offerBackup(); });   // asked after receive has started, not before
        return;
    }
    QFile f(bpath); std::vector<uint8_t> backup; if (f.open(QIODevice::ReadOnly)) { const QByteArray a = f.readAll(); backup.assign(a.begin(), a.end()); }
    tx_ = s.transmit(pcmFactory()); connectTrip(); tx_->set_iq_tap(tx_tap_);
    if (!tx_) { QSignalBlocker b(arm_); arm_->setChecked(false); report("The radio is not started."); return; }
    const int band_now = txm::band_of(rx_->dialHz()), ant_now = txAnt(); const bool restore_now = band_now >= 0 && auto_restore_->isChecked();
    if (restore_now) { atu_band_ = band_now; atu_ant_ = ant_now; } atu_job_ = true;           // a band change during the arming is caught up when it ends (ensureAtu)
    run("Arming (reading the EEPROM)", false, [this, backup, band_now, ant_now, restore_now](txc::TxControl& t) {
        // once per app run: the EEPROM is read and compared at start-up only (later arms rely on that check)
        if (eeprom_verified_) t.arm(backup, backup);
        else { t.arm_from_radio(backup, [this](const std::string& m) { const QString s = QString::fromStdString(m); QMetaObject::invokeMethod(this, [this, s] { emit message("Transmit: " + s); }, Qt::QueuedConnection); }); eeprom_verified_ = true; }
        { const auto cal = rx_level_cal(decode_eeprom(backup, "TRX")); QMetaObject::invokeMethod(this, [this, cal] { applyRxCal(cal); }, Qt::QueuedConnection); }   // the S-meter's factory table, from the image just verified
        loadState();
        QString atu;                                                                       // this band's stored ATU relays (no RF): band changes restore them, so arming does too
        if (restore_now && t.memory().recall(band_now, ant_now)) { std::string msg; t.restore_relays(band_now, ant_now, [&](const std::string& m) { msg = m; }); atu = " " + QString::fromStdString(msg) + "."; }
        return QString("Transmit ready: the EEPROM matches the backup, PA bias set.") + atu;
    });
}

void TransmitCard::onTune() {
    if (!tx_ || !tx_->armed()) return;
    const double mhz = rx_->dialHz() / 1e6, w = power_->value(), thr = thr_->currentData().toDouble(); const int band = txm::band_of(mhz * 1e6);
    if (band < 0) { report("The dial is outside the amateur bands."); return; }
    // no confirmation (user 2026-11-28: it had become tedious); the gate's limits, Stop and the 15 s per search are unchanged
    txc::Options o; o.rate = simulated_ ? 48000 : txRate(); o.mirror_q = mirror_->isChecked(); o.tx_ant = txAnt();
    if (!(o.rate > 0)) { report("The radio's ALSA playback offers no 8-channel rate (see /proc/asound/cardN/firewire/formation)."); return; }
    if (!worker_running_) { atu_band_ = band; atu_ant_ = o.tx_ant; atu_job_ = true; }        // the tune sets the relays for this band itself
    run(QString("Tuning on %1 MHz on ANT%3 at %2 W").arg(mhz, 0, 'f', 4).arg(w).arg(o.tx_ant), true, [this, mhz, w, thr, o](txc::TxControl& t) {
        auto r = t.tune(mhz, w, thr, o, [this](const txc::Progress& p) { std::lock_guard<std::mutex> l(m_); last_ = p; have_last_ = true; });
        if (r.unkey_failed) { unkey_failed_ = true; return QString("UNKEY FAILED: ") + QString::fromStdString(r.stop); }
        if (!r.outcome) return QString("Tune refused: ") + QString::fromStdString(r.why_not);
        const auto& s = r.outcome->status;
        QString res = r.outcome->result == atu::Atu::TuneResult::Pass ? "PASS" : r.outcome->result == atu::Atu::TuneResult::Fail ? QString("FAIL (%1)").arg(atu::fail_text(r.outcome->fail_reason)) : "stopped";
        const QString tries = r.searches > 1 ? QString(" %1 searches.").arg(r.searches) : QString();
        const QString chk = r.checked_saved && !r.from_saved ? QString(" The saved setting was tried first (not good enough: %1).").arg(r.check_why.empty() ? QString("see the log") : QString::fromStdString(r.check_why)) : QString();
        if (r.from_saved)
            return QString("Tune PASS after %1 s: the saved setting ind %2 cap %3 %4 is good, tuner SWR %5, our meter %6 SWR %7. No search needed.").arg(r.outcome->seconds, 0, 'f', 1)
                   .arg(s.ind ? *s.ind : -1).arg(s.cap ? *s.cap : -1).arg(s.hiz && *s.hiz ? "Hi-Z" : "Lo-Z").arg(r.check_tuner_swr ? QString::number(*r.check_tuner_swr, 'f', 2) : "?")
                   .arg(fmt_w(r.last_fwd_w)).arg(r.last_swr ? QString::number(*r.last_swr, 'f', 2) : "?");
        if (r.outcome->result != atu::Atu::TuneResult::Pass)   // the tuner's own report belongs to a pass only (its last status may be from an earlier tune)
            return QString("Tune %1 after %2 s (%3). Max %4.").arg(res).arg(r.outcome->seconds, 0, 'f', 1).arg(QString::fromStdString(r.stop)).arg(fmt_w(r.max_fwd_w))
                   + (r.pass_rejected.empty() ? QString() : " " + QString::fromStdString(r.pass_rejected) + ".") + tries + chk;
        res = QString("Tune %1 after %2 s (%3). Tuner: ind %4 cap %5 %6, %7, SWR %8. Max %9.").arg(res).arg(r.outcome->seconds, 0, 'f', 1).arg(QString::fromStdString(r.stop))
              .arg(s.ind ? *s.ind : -1).arg(s.cap ? *s.cap : -1).arg(s.hiz && *s.hiz ? "Hi-Z" : "Lo-Z").arg(s.fwd_w ? fmt_w(*s.fwd_w) : "?").arg(s.swr ? QString::number(*s.swr, 'f', 2) : "?").arg(fmt_w(r.max_fwd_w));
        if (r.last_fwd_w > 0.5 && r.last_swr) res += QString(" Our meter: %1, SWR %2.").arg(fmt_w(r.last_fwd_w)).arg(*r.last_swr, 0, 'f', 2);
        if (r.saved) res += " Saved for this band.";
        res += tries + chk;
        if (r.estimated_drive) res += " (This band has no drive calibration, so the tune power was estimated: run firesidecal.)";
        return res;
    });
}


void TransmitCard::onTestTone() {
    if (!tx_ || !tx_->armed()) return;
    const double mhz = rx_->dialHz() / 1e6;
    if (txm::band_of(mhz * 1e6) < 0) { report("The dial is outside the amateur bands."); return; }
    txc::Options o; o.rate = simulated_ ? 48000 : txRate(); o.mirror_q = mirror_->isChecked(); o.tx_ant = txAnt(); o.tone_hz = 1000;
    if (!(o.rate > 0)) { report("The radio's ALSA playback offers no 8-channel rate."); return; }
    const double w = test_w_->value();
    run(QString("Test tone at %1 MHz, %2 W").arg(mhz + 0.001, 0, 'f', 4).arg(w, 0, 'f', 0), true, [this, mhz, o, w](txc::TxControl& t) {
        auto r = t.ramp(mhz, w, o, [this](const txc::Progress& p) { std::lock_guard<std::mutex> l(m_); last_ = p; have_last_ = true; }, [this](const std::string& m) { if (m.rfind("ramp", 0) != 0) return; const QString q = QString::fromStdString(m); QMetaObject::invokeMethod(this, [this, q] { emit message("Transmit: " + q); }, Qt::QueuedConnection); }, 8.0);
        if (r.unkey_failed) { unkey_failed_ = true; return QString("UNKEY FAILED: ") + QString::fromStdString(r.stop); }
        QString cmp;                                                          // our detector beside the tuner's own meter (the SWR question, 2026-11-19)
        { double f = 0, rv = 0, sw = 0, af = 0, ar = 0, as = 0; int n = 0, na = 0; QStringList rows;
          for (const auto& c : r.compare) { f += c.fwd_w; rv += c.rev_w; sw += c.swr; ++n;
              if (c.atu_fwd_w && c.atu_rev_w && c.atu_swr) { af += *c.atu_fwd_w; ar += *c.atu_rev_w; as += *c.atu_swr; ++na; }
              rows << QString("  %1 s: ours adc %2 / %3 = %4 W / %5 W SWR %6 | tuner %7").arg(c.t, 0, 'f', 1).arg(c.adc_fwd).arg(c.adc_rev).arg(c.fwd_w, 0, 'f', 2).arg(c.rev_w, 0, 'f', 2).arg(c.swr, 0, 'f', 2)
                          .arg(c.atu_fwd_w && c.atu_rev_w && c.atu_swr ? QString("%1 W / %2 W SWR %3").arg(*c.atu_fwd_w, 0, 'f', 2).arg(*c.atu_rev_w, 0, 'f', 2).arg(*c.atu_swr, 0, 'f', 2) : QString("no report")); }
          if (n) cmp = QString(" Meter: ours %1 W fwd / %2 W ref, SWR %3; tuner %4.\n%5").arg(f / n, 0, 'f', 2).arg(rv / n, 0, 'f', 2).arg(sw / n, 0, 'f', 2)
                         .arg(na ? QString("%1 W / %2 W, SWR %3").arg(af / na, 0, 'f', 2).arg(ar / na, 0, 'f', 2).arg(as / na, 0, 'f', 2) : QString("gave no report")).arg(rows.join("\n")); }
        return r.reached ? QString("Test tone done (%1 for 8 s, meant to be at %2 MHz%3).%4").arg(fmt_w(r.max_fwd_w)).arg(mhz + 0.001, 0, 'f', 4).arg(o.mirror_q ? ", Q mirrored" : "").arg(cmp)
                         : QString("Test tone stopped: %1.%2").arg(QString::fromStdString(r.stop)).arg(cmp);
    });
}

QString TransmitCard::cqText() {
    const QString me = rx_->myCall(), grid = myGrid4(), plain = "CQ " + me + " " + grid;
    QString t = cq_text_->text().simplified().toUpper();
    if (t.isEmpty() || t == cq_auto_) { t = plain; cq_auto_ = plain; cq_text_->setText(t); }  // empty or still the automatic text: the plain CQ as the station is NOW (a changed locator)
    const QStringList w = t.split(' ');
    const bool shape = w.size() >= 2 && w.size() <= 4 && w[0] == "CQ" && (w.size() < 4 || QRegularExpression("^([A-Z]{1,4}|[0-9]{3})$").match(w[1]).hasMatch());
    if (!shape || !w.contains(me) || !fireside::tx::ft_message_ok(t.toStdString())) {
        report(QString("Cannot call \"%1\": a CQ is CQ, optionally one word of up to 4 letters (DX, ASIA, EU, POTA ...), your call %2 and locator %3, e.g. CQ DX %2 %3. Nothing was sent.").arg(t, me, grid));
        return QString();
    }
    return t;
}
void TransmitCard::onSend() {
    rx_hold_ = false; auto_hold_ = false; att_count_ = 0; endAttPause();                     // the operator's Send / CQ (or the end of an Attended CQ pause)
    if (seq_) seq_->stop();
    if (auto_seq_->isChecked() && ft_msg_->text().trimmed().toUpper().startsWith("CQ ")) { if (!haveStation()) return; sequencer().call_cq(ft_msg_->text().simplified().toUpper().toStdString()); ft_msg_->setText(QString::fromStdString(seq_->current())); }   // CQ: answers are worked automatically
    queueSend();
}
void TransmitCard::startAttPause() {          // after the 6th call in slot N: silent for at least kAttPauseSlots slots, then CQ in the other parity
    const bool ft4 = ft_mode_->currentIndex() == 1; const double slot = ft4 ? 7.5 : 15.0;
    const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    double n = last_slot_utc_.load(); if (!(n > 0) || n > now + slot) n = std::floor(now / slot) * slot;
    int k = kAttPauseSlots + 1; if (k % 2 == 0) ++k;                                         // an odd number of slots on: the other parity (3 -> slot N+5, 4 silent)
    const double resume = n + k * slot;
    const int was = ft_par_->currentIndex(); { QSignalBlocker b(ft_par_); ft_par_->setCurrentIndex(1 - was); } saveState();
    att_pause_ = true; att_count_ = 0;
    const int ms = att_pause_ms_for_tests_ >= 0 ? att_pause_ms_for_tests_ : int(std::max(0.0, resume - 3.5 - now) * 1000);   // queued 3.5 s ahead, like a resend
    att_timer_->start(ms);
    report(QString("Attended CQ: %1 calls in the %2 slot, now listening for %3 slots; CQ in the %4 slot at %5 UTC (an answer is worked straight away; Stop ends it).")
           .arg(att_calls_).arg(was ? "odd" : "even").arg(k - 1).arg(was ? "even" : "odd")
           .arg(QDateTime::fromMSecsSinceEpoch(qint64(resume * 1000), Qt::UTC).toString("HH:mm:ss")));
    updateButtons();
}
void TransmitCard::endAttPause() { if (att_timer_) att_timer_->stop(); if (att_pause_) { att_pause_ = false; updateButtons(); } }
void TransmitCard::queueSend() {
    if (!tx_ || !tx_->armed() || worker_running_) return;
    const double mhz = rx_->dialHz() / 1e6; const bool ft4 = ft_mode_->currentIndex() == 1; const QString text = ft_msg_->text().trimmed().toUpper();
    if (txm::band_of(mhz * 1e6) < 0) { report("The dial is outside the amateur bands."); return; }
    const double rate = simulated_ ? 48000 : txRate();
    if (!(rate > 0)) { report("The radio's ALSA playback offers no 8-channel rate."); return; }
    if (text.isEmpty() || !tx::ft_message_ok(text.toStdString())) { report(QString("Cannot send \"%1\": not a message FT8/FT4 can carry").arg(text)); return; }   // cheap check now; the audio is rendered by the transmit worker, never on the window's thread (it froze the waterfall)
    auto prep = std::make_shared<txc::TxControl::FtPrepared>(); prep->text = text.toStdString(); prep->audio_hz = ft_hz_->value(); prep->ft4 = ft4; prep->rate = rate;
    const tx::DigiMode mode = ft4 ? tx::DigiMode::FT4 : tx::DigiMode::FT8; const tx::Parity par = ft_par_->currentIndex() ? tx::Parity::Odd : tx::Parity::Even;
    const double now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    tx::TxPlan plan; try { plan = tx::plan_tx(now, mode, par, tx::default_start_offset_s(mode), 2.0, 1.0); } catch (const std::exception& e) { report(e.what()); return; }
    const QString when = QDateTime::fromMSecsSinceEpoch(qint64(plan.slot.start_utc * 1000), Qt::UTC).toString("HH:mm:ss");
    ft_pending_ = prep;
    const double start_in = plan.skip_s > 0 ? 0.0 : std::max(0.0, plan.slot.start_utc - 1.2 - now);   // receive pauses ~1.2 s before the slot: the full decode gets ~0.7 s before keying (2026-12-11, was 0.8)
    ft_timer_->start(int(start_in * 1000)); report(QString("%1 \"%2\" queued for %3 UTC, %4 slot, %5 Hz, %6 W%7 (Stop cancels).").arg(ft4 ? "FT4" : "FT8", text, when).arg(par == tx::Parity::Even ? "even" : "odd")
           .arg(ft_hz_->value()).arg(ft_w_->value()).arg(ft_repeat_->isChecked() ? ", attended CQ" : "")); updateButtons();
}
void TransmitCard::startSend() {
    if (!ft_pending_ || !tx_ || !tx_->armed() || worker_running_) { ft_pending_.reset(); updateButtons(); return; }
    auto prep = ft_pending_; ft_pending_.reset();
    if (seq_ && seq_->stage() != fireside::seq::Stage::Idle && seq_->wait_before_giving_up()) {   // all tries sent: listen to this slot for a late answer before giving up
        report(QString::fromStdString(seq_->describe()) + ": no answer yet; listening to this slot for a late reply before giving up.");
        QTimer::singleShot(3500, this, [this, g = stop_gen_] { if (g == stop_gen_ && seq_ && seq_->active() && !ft_pending_ && !worker_running_) queueSend(); });   // past this slot: the next of our parity
        updateButtons(); return;
    }
    if (seq_ && seq_->stage() != fireside::seq::Stage::Idle) {                                  // sequencing: the answer from the slot just heard decides what we send
        pauseReceive();                                                                      // (decodes that slot; heardLine moves the QSO on)
        const std::string next = seq_->next_message();
        if (next.empty()) { takeLog(); report(QString::fromStdString(seq_->describe()) + "." + resumeReceive()); updateButtons(); return; }
        if (next != prep->text) { auto p2 = std::make_shared<txc::TxControl::FtPrepared>(*prep); p2->text = next; p2->buf.clear(); prep = p2; }   // rendered by the worker below
        ft_msg_->setText(QString::fromStdString(next));
    }
    last_sent_ = QString::fromStdString(prep->text);
    const double mhz = rx_->dialHz() / 1e6, w = ft_w_->value(); const tx::Parity par = ft_par_->currentIndex() ? tx::Parity::Odd : tx::Parity::Even;
    txc::Options o; o.rate = prep->rate; o.mirror_q = mirror_->isChecked(); o.tx_ant = txAnt();
    {   // the QSO pane: what we send, labelled with the slot it goes out in
        const double slot = prep->ft4 ? 7.5 : 15.0, now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        const double start = std::floor((now + 2.0) / slot) * slot;                         // the slot about to start (or just started: joining late)
        emit txSent(QDateTime::fromMSecsSinceEpoch(qint64(start * 1000), QTimeZone::UTC).toString("HHmmss"), int(std::lround(prep->audio_hz)), QString::fromStdString(prep->text));
    }
    run(QString("Sending %1 \"%2\"").arg(prep->ft4 ? "FT4" : "FT8", QString::fromStdString(prep->text)), true, [this, prep, mhz, w, par, o](txc::TxControl& t) {
        if (prep->buf.empty()) { const auto f = txc::TxControl::prepare_ft(prep->text, prep->audio_hz, prep->ft4, prep->rate); prep->buf = f.buf; }   // here, on the worker thread (throws -> "failed: ...")
        auto r = t.send_prepared(mhz, *prep, par, w, o, [this](const txc::Progress& p) { std::lock_guard<std::mutex> l(m_); last_ = p; have_last_ = true; }, {}, 0.3);
        if (r.unkey_failed) { unkey_failed_ = true; return QString("UNKEY FAILED: ") + QString::fromStdString(r.stop); }
        if (!r.sent && !r.why_not.empty()) return QString("Not sent: ") + QString::fromStdString(r.why_not);
        const QString when = QDateTime::fromMSecsSinceEpoch(qint64(r.slot_utc * 1000), Qt::UTC).toString("HH:mm:ss");
        QString res = QString("%1 %2 at %3 UTC: %4, %5 W (set %6 W)%7.").arg(prep->ft4 ? "FT4" : "FT8", r.sent ? "sent" : "stopped", when, QString::fromStdString(r.stop))
                      .arg(r.mean_fwd_w, 0, 'f', 1).arg(w, 0, 'f', 0).arg(r.late_s > 0 ? ", joined late" : "");
        if (r.limited_to_w > 0) res += QString(" This band's limit is %1 W: set the power to %1 W or less.").arg(r.limited_to_w, 0, 'f', 0);
        unkeyed_utc_ = r.unkeyed_utc; last_slot_utc_ = r.slot_utc;
        if (r.sent && r.mean_fwd_w > 0.1) { last_tx_w_ = r.mean_fwd_w; last_tx_t_ = QDateTime::currentSecsSinceEpoch(); }   // for the log's TX_PWR
        if (r.sent) res += " #sent";
        return res;
    });
}

bool TransmitCard::atuDue(int& band, int& ant) const {       // this band's stored relays are not the ones last set
    band = txm::band_of(rx_->dialHz()); ant = txAnt();
    if (band < 0 || !auto_restore_->isChecked() || !tx_ || !tx_->armed() || (band == atu_band_ && ant == atu_ant_)) return false;
    return bool(tx_->memory().recall(band, ant));
}
void TransmitCard::ensureAtu() { int band, ant; if (!worker_running_ && atuDue(band, ant)) onRestore(); }
void TransmitCard::onRestore() {
    if (!tx_ || !tx_->armed() || worker_running_) return;
    const int band = txm::band_of(rx_->dialHz()), ant = txAnt();
    atu_band_ = band; atu_ant_ = ant; atu_job_ = true;
    run("Restoring the ATU (no RF)", false, [band, ant](txc::TxControl& t) {
        std::string msg; const bool ok = t.restore_relays(band, ant, [&](const std::string& m) { msg = m; });
        return QString::fromStdString(msg.empty() ? (ok ? "ATU restored" : "ATU not restored") : msg);
    });
}

void TransmitCard::onRadioRunning(bool on) {
    if (!on) { atu_band_ = -1; extCancel(); tx_.reset(); QSignalBlocker b(arm_); arm_->setChecked(false); arm_tried_ = false; report("Radio stopped: transmit disarmed."); }
    else if (auto_arm_) QTimer::singleShot(300, this, [this] { autoArm(); });               // the EEPROM check runs as soon as the radio is up
    updateButtons();
}
void TransmitCard::armThen(std::function<void()> done) {
    if (!auto_arm_ || (tx_ && tx_->armed())) { if (done) done(); return; }
    after_arm_ = std::move(done); autoArm();
    if (!worker_running_ && after_arm_) { auto d = std::move(after_arm_); after_arm_ = nullptr; d(); }   // the check could not start (no backup ...): receive anyway
}
bool TransmitCard::eventFilter(QObject* o, QEvent* e) {
    const auto t = e->type();
    if ((t == QEvent::KeyPress || t == QEvent::KeyRelease || t == QEvent::ShortcutOverride) && space_ptt_ && space_ptt_->isChecked()) {
        auto* k = static_cast<QKeyEvent*>(e);
        QWidget* f = QApplication::focusWidget();
        const bool typing = f && (qobject_cast<QLineEdit*>(f) || qobject_cast<QAbstractSpinBox*>(f) || qobject_cast<QPlainTextEdit*>(f));
        // A window shortcut on Space (the receiver's play/pause) would take the key before any KeyPress: claim it in the override, so it
        // arrives here as a key press (2026-11-25: Space paused the waterfall and never keyed).
        if (t == QEvent::ShortcutOverride) { if (k->key() == Qt::Key_Space && k->modifiers() == Qt::NoModifier && !typing && window()->isActiveWindow()) { e->accept(); return true; } return QFrame::eventFilter(o, e); }
        if (k->key() == Qt::Key_Space && !k->isAutoRepeat() && !typing && window()->isActiveWindow()) {
            const bool down = e->type() == QEvent::KeyPress; if (down != ptt_key_) { ptt_key_ = down; onPttChanged(); }
            return true;
        }
    }
    return QFrame::eventFilter(o, e);
}
void TransmitCard::onPttChanged() {
    ptt_->setDown(pttActive());
    if (pttActive() && !worker_running_ && tx_ && tx_->armed() && !ft_pending_) startVoice();   // released: the over's loop sees it and unkeys
}
void TransmitCard::startVoice() {
    if (!audio_) { report("No Audio tab."); return; }
    const double mhz = rx_->dialHz() / 1e6; if (txm::band_of(mhz * 1e6) < 0) { report("The dial is outside the amateur bands."); return; }
    std::shared_ptr<vox::VoxInput> vin = vox_in_;                                         // VOX listening: the over reads its input (with the pre-roll); else the input opened now
    txc::IAudioIn* in = nullptr;
    if (vin) { vin->set_reading(true); in = vin.get(); vox_over_in_ = vin; }                  // the card holds it: released on this thread after the over (a PC capture must close here)
    else {
        if (audio_->testInputOpen()) { report("Voice: the Audio tab's input test is running: stop it first."); return; }
        QString err; voice_in_ = audio_->openInput(&err);
        if (!voice_in_) { report("Voice: cannot open the input (" + err + ")"); return; }
        in = voice_in_.get();
    }
    txc::VoiceOptions v; v.o.rate = simulated_ ? 48000 : txRate(); v.o.mirror_q = mirror_->isChecked(); v.o.tx_ant = txAnt(); v.peak_w = voice_w_->value(); v.chain = audio_->chainConfig(); v.max_key_s = voice_timeout_s_;
    if (monitor_ && monitor_->isChecked()) { if (!mon_feed_) mon_feed_ = new PcAudioFeed(pc_audio_, this); PcAudioFeed* f = mon_feed_; v.monitor = [f](const float* a, size_t n) { f->push(a, n); }; }
    v.lsb = voice_mode_->currentIndex() == 2 || (voice_mode_->currentIndex() == 0 && (rx_->modeIndex() == 1 || (rx_->modeIndex() != 0 && mhz < 10.0 && !(mhz > 5.2 && mhz < 5.5))));   // Auto: as the receiver
    v.fm = voice_mode_->currentIndex() == 0 && rx_->modeIndex() == 4;                    // Auto in FM: an FM over (simplex on the dial, or on a repeater's input)
    v.am = voice_mode_->currentIndex() == 0 && rx_->modeIndex() == 2;                    // Auto in AM: an AM over (before 2026-11-28 this sent SSB)
    if (v.am) { v.lsb = false; v.am_wide = am_wide_ && am_wide_->isChecked();
                if (v.peak_w > txc::kAmMaxCarrierW) { report(QString("AM: %1 W is above the 25 W carrier limit (FLEX-5000A datasheet): set the power to 25 W or less. The power box is the carrier in AM.").arg(v.peak_w, 0, 'f', 0));
                                                      voice_in_.reset(); vox_over_in_.reset(); if (vin) vin->set_reading(false); return; } }
    fm_over_ = v.fm || v.am; fm_below_hz_ = tx::kFmTxOffsetHz;   // AM too: PowerSDR's AM set-up has the same 11.025 kHz offset                                     // the DDS sits 11.025 kHz below the transmit frequency for it (picture and receive follow)
    if (v.fm) {
        // A repeater: the dial is its output, the shift takes us to its input (stage 3, 2026-11-28). Reverse: listening on the input, so simplex there.
        const double shift = rx_->repeaterShiftHz(); const bool rev = rx_->reverseButton() && rx_->reverseButton()->isChecked();
        if (shift != 0 && !rev) { v.fm_tx_mhz = mhz + shift / 1e6; fm_below_hz_ = -shift + tx::kFmTxOffsetHz; }
        v.lsb = false; v.fm_deviation_hz = rx_->fmDeviationBox() && rx_->fmDeviationBox()->currentIndex() == 0 ? 2500 : 5000; v.ctcss_hz = rx_->txToneHz(); burst_down_ = burst_ && burst_->isDown();
        v.burst = [this] { return burst_down_.load(); };
    }
    if (!(v.o.rate > 0)) { report("No playback rate for transmit."); voice_in_.reset(); vox_over_in_.reset(); if (vin) vin->set_reading(false); return; }
    const QString vmode = v.am ? QString("AM, %1 W carrier, %2 audio").arg(v.peak_w, 0, 'f', 0).arg(v.am_wide ? "wide" : "regular") : v.fm ? QString("FM %1 kHz%2%3").arg(v.fm_deviation_hz / 1000, 0, 'f', 1).arg(v.ctcss_hz > 0 ? QString(", tone %1 Hz").arg(v.ctcss_hz, 0, 'f', 1) : QString())
                                     .arg(v.fm_tx_mhz > 0 ? QString(", TX %1 MHz (%2%3 kHz shift)").arg(v.fm_tx_mhz, 0, 'f', 4).arg((v.fm_tx_mhz - mhz) >= 0 ? "+" : "").arg((v.fm_tx_mhz - mhz) * 1000.0, 0, 'f', 0) : QString())
                               : QString(v.lsb ? "LSB" : "USB");
    run(QString("Voice %1 on %2 MHz, %3 W PEP (%4%5)").arg(vmode).arg(mhz, 0, 'f', 4).arg(v.peak_w, 0, 'f', 0).arg(audio_->inputName()).arg(vin ? ", VOX" : ""), !fw_iso_duplex_running(),
        [this, mhz, v, in, vin = vin.get()](txc::TxControl& t) {
            auto r = t.voice(mhz, *in, [this, vin] { return pttActive() || (vin && vox_cur_.load() == vin && vin->on()); }, v, [this](const txc::Progress& p) { std::lock_guard<std::mutex> l(m_); last_ = p; have_last_ = true; });   // unticking VOX unkeys (vox_cur_)
            if (vin) {
                vin->set_reading(false);
                if (txc::TxControl::is_safety_stop(r.stop) || vin->failed() || !r.why_not.empty()) {   // (a blip too short to key is not a refusal)     // VOX never keys again by itself after a time-out (noise holding it on?), a safety stop or a refusal
                    std::lock_guard<std::mutex> l(vox_m_); vox_kill_why_ = vin->failed() ? "the input stopped" : !r.why_not.empty() ? r.why_not : r.stop; vox_kill_ = true;
                }
            }
            if (r.unkey_failed) { unkey_failed_ = true; return QString("UNKEY FAILED: ") + QString::fromStdString(r.stop); }
            if (!r.keyed) return QString("Voice not keyed: ") + QString::fromStdString(r.why_not.empty() ? r.stop : r.why_not);
            if (r.max_fwd_w > 0.1) { last_tx_w_ = r.max_fwd_w; last_tx_t_ = QDateTime::currentSecsSinceEpoch(); }
            if (v.am) return QString("AM over: %1, %2 s, mean %3 W, peak %4 W (carrier %5 W), peak modulation %6 %").arg(QString::fromStdString(r.stop)).arg(r.seconds, 0, 'f', 1).arg(r.mean_fwd_w, 0, 'f', 1)
                                 .arg(r.max_fwd_w, 0, 'f', 1).arg(v.peak_w, 0, 'f', 0).arg(100 * r.am_peak_mod, 0, 'f', 0);
            if (v.fm) return QString("FM over: %1, %2 s, %3 W (set %4 W), peak %5 W, deviation peak %6 Hz%7%8").arg(QString::fromStdString(r.stop)).arg(r.seconds, 0, 'f', 1).arg(r.mean_fwd_w, 0, 'f', 1).arg(v.peak_w, 0, 'f', 0)
                                 .arg(r.max_fwd_w, 0, 'f', 1).arg(r.fm_peak_dev_hz, 0, 'f', 0).arg(r.underruns > 4800 ? QString(", audio gaps %1").arg(r.underruns) : QString())
                                 .arg(v.fm_tx_mhz > 0 ? QString(", sent on %1 MHz").arg(r.tx_mhz, 0, 'f', 4) : QString());
            return QString("Voice over: %1, %2 s, peak %3 W (set %4 W PEP), average %6 W (%7 W while talking)%5").arg(QString::fromStdString(r.stop)).arg(r.seconds, 0, 'f', 1).arg(r.max_fwd_w, 0, 'f', 1).arg(v.peak_w, 0, 'f', 0)
                   .arg(r.underruns > 4800 ? QString(", audio gaps %1").arg(r.underruns) : QString()).arg(r.mean_fwd_w, 0, 'f', 1).arg(r.talk_fwd_w, 0, 'f', 1)
                   + QString(". Audio peak %1 dB (0 = set power), power trims %2%3").arg(r.iq_peak_db, 0, 'f', 1).arg(r.trims)
                       .arg(r.trims ? QString(" (drive %1 % of start)").arg(r.drive_start > 0 ? 100.0 * r.drive / r.drive_start : 0.0, 0, 'f', 0) : QString());
        });
}
int TransmitCard::txAnt() const { const int a = tx_ant_ ? tx_ant_(rx_->dialHz()) : 1; return a >= 1 && a <= 3 ? a : 1; }
void TransmitCard::autoArm() {
    if (worker_running_ || (tx_ && tx_->armed())) return;
    arm_tried_ = true; { QSignalBlocker b(arm_); arm_->setChecked(true); } onArm(true);
}
void TransmitCard::stopEverything(const QString& why) {
    // after Stop nothing answers by itself until the operator sends, calls or double-clicks (auto_hold_)
    ++stop_gen_; auto_hold_ = true; ft_timer_->stop(); ft_pending_.reset(); endAttPause(); if (wspr_on_) wsprOff(""); { QSignalBlocker b(ft_repeat_); ft_repeat_->setChecked(false); } follow_pending_ = false; auto_tried_.clear(); from_cq_ = false; if (hunt_idle_ && hunt_idle_->isChecked()) { QSignalBlocker b(hunt_idle_); hunt_idle_->setChecked(false); saveState(); }   // Stop also ends "Call needed when idle"
    if (seq_) { seq_->stop(); noteSeqEnd(false); }                                           // a logged QSO stopped during its RR73 repeats is still done
    extCancel(); if (tx_) tx_->abort(); report(why); updateButtons();
}
void TransmitCard::onDial(double hz) {
    const int band = txm::band_of(hz); if (band == last_band_) return;
    if (wspr_on_) stopEverything("Band changed: the WSPR beacon is stopped.");
    const bool qso_running = ft_pending_ || att_pause_ || ft_repeat_->isChecked() || follow_pending_ || from_cq_ || (seq_ && seq_->active()) || (worker_running_ && !ext_over_);
    last_band_ = band; updateMemoryLabel(); updateButtons();
    if (qso_running) {                                                                        // a QSO or CQ belongs to its band: never carried to another one
        stopEverything("Band changed: the QSO / CQ is stopped and nothing is queued (the callers waiting on the old band are cleared).");
        rx_->clearCallers();
    }
    if (band >= 0 && auto_restore_->isChecked() && tx_ && tx_->armed() && !worker_running_ && tx_->memory().recall(band, txAnt())) onRestore();
    last_ant_ = txAnt();
}
void TransmitCard::antennaChanged() {                    // the Antennas tab changed: this band may now transmit on another jack (the ATU feeds all three)
    const int band = txm::band_of(rx_->dialHz()), ant = txAnt(); const bool changed = ant != last_ant_; last_ant_ = ant;
    updateMemoryLabel(); updateButtons();
    if (!changed || band < 0 || !tx_ || !tx_->armed()) return;
    if (worker_running_) { report(QString("Transmit antenna now ANT%1: the ATU keeps its relays until this job ends; press Restore ATU or Tune then.").arg(ant)); return; }
    if (auto_restore_->isChecked() && tx_->memory().recall(band, ant)) onRestore();
    else report(QString("Transmit antenna now ANT%1: no ATU setting stored for %2 on ANT%1, the tuner still holds the last one. Tune before transmitting.").arg(ant).arg(txm::band_name(band)));
}

void TransmitCard::onReceiveLost(const QString& why) {
    const bool automatic = ft_pending_ || att_pause_ || ft_repeat_->isChecked() || follow_pending_ || from_cq_ || (seq_ && seq_->active()) || extActive() || wspr_on_;
    if (!automatic) return;
    rx_hold_ = true;
    stopEverything(QString("Receive stopped (%1): auto transmit stopped, nothing queued. It does not start again by itself: check the receive, then press CQ or double-click a station.").arg(why));
    emit safetyTrip("receive stopped, so auto transmit stopped");
}
bool TransmitCard::keyedNow() const { return tx_ && tx_->keyed(); }
void TransmitCard::tick() {
    if (auto_cq_ && auto_cq_->isChecked() != ft_repeat_->isChecked()) { QSignalBlocker b(auto_cq_); auto_cq_->setChecked(ft_repeat_->isChecked()); }   // ended by Stop, a safety stop, a band change ...
    const bool keyed = tx_ && tx_->keyed();
    rx_->setMeterTx(keyed);
    stop2_->setEnabled(stop_->isEnabled()); stop3_->setEnabled(stop_->isEnabled());
    if (status_->toolTip() != status_->text()) status_->setToolTip(status_->text());    // the line is clipped: the tooltip has all of it
    if (fm_over_ && !worker_running_) fm_over_ = false;
    const double below = cw_over_ ? txc::kCwOffsetHz : fm_over_ ? fm_below_hz_ : 0.0;    // where the TX DDS sits below the dial (2026-11-28: FM was drawn 11 kHz high)
    if (!simulated_) rx_->setTransmitting(keyed && fw_iso_duplex_running() && std::fabs(below) <= 20000, below);   // a repeater shift: far outside the receive picture (receive is muted anyway)
    { const int b = txm::band_of(rx_->dialHz()); rx_->setTxView(keyed, below, keyed && tx_ && b >= 0 ? tx_->k_for(b) : 0.0); }   // the transmit picture: what is sent, in dBm   // a CW over: the DDS 1 kHz below the dial
    rx_->setTxMute(keyed || cw_over_);                                                  // receive audio off while keyed (our own signal; it would also feed back into the mic)           // duplex: receive follows the DDS onto the dial for the over
    lamp_->setStyleSheet(keyed ? "background:#c62828;color:white;font-weight:bold;border-radius:4px;padding:2px" : "background:#3a3a3a;color:#888;border-radius:4px;padding:2px");
    txc::Progress p; bool have; { std::lock_guard<std::mutex> l(m_); p = last_; have = have_last_; }
    if (have) { const int b = txm::band_of(rx_->dialHz());                                         // shown with the bridge's own leak taken off (the gate judges the raw reading)
                const auto rd = b >= 0 ? txm::less_leak(p.rd, leak_swr_[size_t(b)]) : p.rd;
                pm_->setReading(rd.fwd_w, rd.rev_w, rd.swr ? *rd.swr : 0.0, keyed); }
    else pm_->setReading(0, 0, 0, false);
    stop_->setEnabled(worker_running_ || ft_pending_ != nullptr || att_pause_ || wspr_on_);
}

void TransmitCard::updateButtons() {
    if (cq_text_ && !cq_text_->hasFocus() && (cq_text_->text().isEmpty() || cq_text_->text() == cq_auto_)) {   // the plain CQ, from the station profile (Wavelog); the operator's own text is left alone
        const QString me = rx_->myCall(), grid = my_grid_ ? my_grid_().left(4).toUpper() : QString();
        if (!me.isEmpty() && grid.size() == 4 && cq_text_->text() != "CQ " + me + " " + grid) { cq_auto_ = "CQ " + me + " " + grid; cq_text_->setText(cq_auto_); }
    }
    auto& s = radio_->session(); const bool started = s.state() == RadioSession::State::Started && s.allow_write();
    const bool armed = tx_ && tx_->armed(), idle = !worker_running_; const int band = txm::band_of(rx_->dialHz());
    arm_->setEnabled(started && idle); arm_->setVisible(started && idle && arm_tried_ && !(tx_ && tx_->armed()));   // only to retry a failed check
    tune_->setEnabled(armed && idle && band >= 0);
    tune_->setToolTip(band >= 0 && armed && !(tx_->k_for(band) > 0) ? "No measured drive on this band yet: Tune borrows the next band's measured level (or the EEPROM table, which errs low). Press Measure drive after a good tune."
                                                                    : "Transmits a carrier (up to 15 s) while the ATU searches. Asks first: listen to the frequency.");
    test_->setEnabled(armed && idle && band >= 0); test_w_->setEnabled(idle); mirror_->setEnabled(idle);
    send_->setEnabled(armed && idle && band >= 0 && !ft_pending_ && !wspr_on_); cq_->setEnabled(send_->isEnabled());
    if (auto_cq_) auto_cq_->setEnabled(auto_cq_->isChecked() || (armed && band >= 0 && !wspr_on_));
    if (wspr_beacon_) wspr_beacon_->setEnabled(wspr_on_ || (armed && idle && band >= 0 && !ft_pending_)); ptt_->setEnabled(armed && band >= 0 && audio_ && !ft_pending_); if (burst_) burst_->setVisible(rx_->modeIndex() == 4 && voice_mode_->currentIndex() == 0);
    restore_->setEnabled(armed && idle && band >= 0 && tx_->memory().recall(band, txAnt()).has_value());
    if (tune2_) { tune2_->setEnabled(tune_->isEnabled()); tune2_->setToolTip(tune_->toolTip()); }
    power_->setEnabled(idle); thr_->setEnabled(idle); stop_->setEnabled(worker_running_ || ft_pending_ != nullptr || att_pause_ || wspr_on_);
    ext_allow_->setEnabled(armed || ext_allow_->isChecked());                      // can always be unticked
}
void TransmitCard::updateMemoryLabel() {
    const int band = txm::band_of(rx_->dialHz());
    if (band < 0) { mem_->setText("ATU memory: (outside the amateur bands)"); return; }
    std::optional<atu::Setting> st;
    const int ant = txAnt();
    if (tx_) st = tx_->memory().recall(band, ant);
    else if (!no_settings()) { std::ifstream in(mem_path().toStdString()); std::stringstream ss; ss << in.rdbuf(); st = atu::Memory::from_text(ss.str()).recall(band, ant); }
    mem_->setText(st ? QString("ATU %1 ANT%7: ind %2 cap %3 %4, SWR %5 (%6)").arg(txm::band_name(band)).arg(st->ind).arg(st->cap).arg(st->hiz ? "Hi-Z" : "Lo-Z").arg(st->swr, 0, 'f', 2).arg(QString::fromStdString(st->utc)).arg(ant)
                     : QString("ATU %1 ANT%2: nothing stored").arg(txm::band_name(band)).arg(ant));
}
void TransmitCard::loadState() {                         // worker thread, right after arming: the per-band ATU memory and drive calibrations
    if (!tx_) return;
    if (!no_settings()) { std::ifstream in(mem_path().toStdString()); std::stringstream ss; ss << in.rdbuf(); tx_->memory() = atu::Memory::from_text(ss.str()); }
    const auto c = readCalibration();                                                          // (tests: the calibration they set; no settings: none, so no transmit)                                                          // the calibration file (firesidecal writes it; never this app)
    tx_->set_calibration(c);
    for (int b = 0; b < txm::kBands; ++b) tx_->set_load_swr(b, c.bands[size_t(b)].load_swr);   // the saved-setting tune check: our meter on a good load
    std::array<double, txm::kBands> leak{}; for (int b = 0; b < txm::kBands; ++b) leak[size_t(b)] = c.bands[size_t(b)].load_swr;
    QMetaObject::invokeMethod(this, [this, leak] { leak_swr_ = leak; loadCheckedCal(); updateButtons(); }, Qt::QueuedConnection);
}
void TransmitCard::saveState() {
    if (no_settings()) return;
    QSettings q("fireside", "transmit"); q.setValue("tune_w", power_->value()); q.setValue("thr", thr_->currentIndex()); q.setValue("auto_restore", auto_restore_->isChecked()); if (am_wide_) q.setValue("am_wide", am_wide_->isChecked()); q.setValue("mirror_q", mirror_->isChecked());
    q.setValue("auto_seq", auto_seq_->isChecked()); q.setValue("hunt_idle", hunt_idle_->isChecked()); q.setValue("ft_msg", ft_msg_->text()); q.setValue("cq_text", cq_text_->text()); q.setValue("ft_hz", ft_hz_->value()); q.setValue("ft_clear", ft_clear_->isChecked()); q.setValue("ft_w", ft_w_->value()); q.setValue("ft_mode", ft_mode_->currentIndex()); q.setValue("ft_par", ft_par_->currentIndex()); q.setValue("space_ptt", space_ptt_->isChecked()); q.setValue("mic_ptt", mic_ptt_->isChecked()); q.setValue("key_ptt", key_ptt_->isChecked());
    if (!tx_ || worker_running_) return;
    QDir().mkpath(cfg_dir());
    std::ofstream(mem_path().toStdString()) << tx_->memory().to_text();
    // drive levels are calibration: written only by firesidecal (user 2026-11-29)
}
