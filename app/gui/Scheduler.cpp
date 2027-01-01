#include "Scheduler.h"

#include <QCheckBox>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <cmath>

#include "ReceiverPanel.h"
#include "TransmitCard.h"
#include "fireside/logbook.h"
#include "fireside/rigctl.h"
#include "Theme.h"

namespace sch = fireside::schedule;

namespace {
const char* kTemplate =
    "# Fireside SDR band schedule. One rule per line; # starts a comment. Saved changes are read within a few seconds.\n"
    "#\n"
    "#   window [UTC]   modes     bands             hopping                    settings\n"
    "#   06:00-15:00    FT8,FT4   10m,12m,15m,30m   quiet=6/4m min=6m          hunt=1 hunt_band=1 seq=1 needed=1 cq=0 power=60\n"
    "#   18:00-22:00    FT8       40m               stay                       cq=1 attended=1 power=40\n"
    "#\n"
    "# window   local time, or add UTC; a window may run past midnight (22:00-06:00); the first matching line wins.\n"
    "# hopping  each band with each mode, in the order written. quiet=N/Mm: fewer than N different stations decoded in the last M minutes\n"
    "#          is quiet, and after at least min= on a band a quiet one gives way to the next. Every pair quiet: the busiest for 15 min.\n"
    "#          stay: no hopping.\n"
    "# settings 1 = on, 0 = off, left out = left as it is: seq (Auto sequence + log), needed (Call needed when idle), cq (Auto CQ),\n"
    "#          attended (Attended CQ), clear (Clear freq), atu (ATU restore on band change), hunt (Hunt needed DXCC),\n"
    "#          hunt_band (Hunt DXCC new band), power (FT8/FT4 watts). When a window ends, cq and needed are switched off.\n"
    "\n";
QString settingsDir() { return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + "/fireside"; }
}  // namespace

Scheduler::Scheduler(ReceiverPanel* rx, TransmitCard* tx, QWidget* parent) : QWidget(parent), rx_(rx), tx_(tx) {
    wall_ = [] { return QDateTime::currentDateTime(); };
    { auto et = std::make_shared<QElapsedTimer>(); et->start(); steady_ = [et] { return double(et->elapsed()) / 1000.0; }; }
    if (!qEnvironmentVariableIsSet("FIRESIDE_NO_SETTINGS")) path_ = settingsDir() + "/schedule.txt";

    on_ = new QCheckBox("Run the schedule");
    on_->setToolTip("Moves the radio between the bands and modes in the schedule file and sets the transmit options each rule names, "
                    "Auto CQ included. Every over still has the usual power, SWR and time limits, and Stop always stops it. Remembered.");
    pause_ = new QPushButton("Pause"); pause_->setToolTip("Stop hopping until Resume (the rule's settings stay). Changing band or mode by hand also pauses.");
    open_ = new QPushButton("Open the file"); open_->setToolTip("Opens schedule.txt in your text editor. Saved changes are read within a few seconds.");
    state_ = new QLabel; state_->setWordWrap(true); state_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    errs_ = new QLabel; errs_->setWordWrap(true); errs_->setStyleSheet("color:#ffb454;");
    view_ = new QPlainTextEdit; view_->setReadOnly(true); view_->setLineWrapMode(QPlainTextEdit::NoWrap);
    { QFont f("monospace"); f.setStyleHint(QFont::Monospace); view_->setFont(f); }
    auto* top = new QHBoxLayout; top->addWidget(on_); top->addWidget(pause_); top->addWidget(open_); top->addStretch(1);
    auto* box = new QVBoxLayout; box->addLayout(top); box->addWidget(state_); box->addWidget(errs_); box->addWidget(new QLabel("The file (read-only here; edit it with Open the file, or from another program):")); box->addWidget(view_, 1);
    auto* outer = new QVBoxLayout(this); outer->addWidget(theme::makeCard("Band schedule", box, true), 1);

    connect(on_, &QCheckBox::toggled, this, [this](bool v) {
        if (!qEnvironmentVariableIsSet("FIRESIDE_NO_SETTINGS")) QSettings("fireside", "schedule").setValue("on", v);
        if (v) { if (!path_.isEmpty() && !QFileInfo::exists(path_)) { QDir().mkpath(QFileInfo(path_).absolutePath()); QFile f(path_); if (f.open(QIODevice::WriteOnly | QIODevice::Text)) f.write(kTemplate); }
                 file_mtime_ = -2; reload(); say("Scheduler on: " + path_); tick(); }
        else { pl_.set_rules({}); say("Scheduler off: the radio and the options stay as they are."); }
        refresh();
    });
    connect(pause_, &QPushButton::clicked, this, [this] { if (pl_.paused()) resume(); else { pl_.pause(); say("Scheduler paused: no hopping until Resume."); refresh(); } });
    connect(open_, &QPushButton::clicked, this, [this] {
        if (path_.isEmpty()) return;
        if (!QFileInfo::exists(path_)) { QDir().mkpath(QFileInfo(path_).absolutePath()); QFile f(path_); if (f.open(QIODevice::WriteOnly | QIODevice::Text)) f.write(kTemplate); }
        QDesktopServices::openUrl(QUrl::fromLocalFile(path_));
    });
    connect(rx_, &ReceiverPanel::ftxLine, this, [this](const QString& line, double, const QString& mode) { noteDecode(line, mode); });

    timer_ = new QTimer(this); timer_->setInterval(5000); connect(timer_, &QTimer::timeout, this, [this] { if (isOn()) { reload(); tick(); } refresh(); }); timer_->start();
    { QSignalBlocker b(on_); on_->setChecked(!qEnvironmentVariableIsSet("FIRESIDE_NO_SETTINGS") && QSettings("fireside", "schedule").value("on", false).toBool()); }
    if (isOn()) QTimer::singleShot(8000, this, [this] { if (isOn()) { reload(); tick(); refresh(); } });   // after start-up has settled (the radio, the transmit card)
    reload(); refresh();
}
void Scheduler::setFile(const QString& path) { path_ = path; file_mtime_ = -2; reload(); refresh(); }
void Scheduler::setEnabledByUser(bool on) { on_->setChecked(on); }
bool Scheduler::isOn() const { return on_->isChecked(); }
void Scheduler::say(const QString& s) { status_ = s; emit message("Scheduler: " + s); }
QString Scheduler::errorsText() const { return errors_; }

void Scheduler::reload() {
    if (path_.isEmpty()) return;
    const QFileInfo fi(path_); const qint64 mt = fi.exists() ? fi.lastModified().toMSecsSinceEpoch() : -1, sz = fi.exists() ? fi.size() : -1;
    if (mt == file_mtime_ && sz == file_size_) return;
    file_mtime_ = mt; file_size_ = sz;
    QString text; { QFile f(path_); if (f.open(QIODevice::ReadOnly | QIODevice::Text)) text = QString::fromUtf8(f.readAll()); }
    view_->setPlainText(text);
    sch::Parsed p = sch::parse(text.toStdString());
    QStringList e; for (const auto& s : p.errors) e << QString::fromStdString(s);
    errors_ = e.join("\n");
    if (!e.isEmpty() && isOn()) emit message("Scheduler: schedule.txt: " + e.join("; "));
    if (isOn()) { const bool had = pl_.current(); pl_.set_rules(std::move(p)); if (had && !pl_.current()) say("schedule.txt changed: the rule starts again"); else if (!had) say(QString("schedule.txt read: %1 rule(s)").arg(pl_.rules().rules.size())); }
}

int Scheduler::onPair() const {
    const sch::Rule* r = pl_.current(); if (!r) return -1;
    const int d = rx_->decoderIndex(); if (d != 4 && d != 5) return -1;
    const std::string band = fireside::logbook::band_for_hz(rx_->dialHz()), mode = d == 5 ? "FT4" : "FT8";
    if (pl_.pair() >= 0 && pl_.pair() < int(r->pairs.size()) && r->pairs[size_t(pl_.pair())] == (sch::Pair{band, mode})) return pl_.pair();   // the planned one first (a rule may list a pair twice)
    for (size_t i = 0; i < r->pairs.size(); ++i) if (r->pairs[i] == (sch::Pair{band, mode})) return int(i);
    return -1;
}
bool Scheduler::goTo(int pair) {
    const sch::Rule* r = pl_.current(); if (!r || pair < 0 || pair >= int(r->pairs.size())) return false;
    const sch::Pair& p = r->pairs[size_t(pair)]; const double hz = sch::dial_hz(p); if (hz <= 0) return false;
    const bool cq_was = tx_ && tx_->autoControl() && [&] { bool on = false; return tx_->autoControl()->get_auto("cq", on) == fireside::rigctl::kOk && on; }();
    rx_->setDecoderIndex(p.mode == "FT4" ? 5 : 4); rx_->setDialHz(hz);
    heard_.clear(); heard_key_ = QString::fromStdString(p.band + " " + p.mode);
    if (std::fabs(rx_->dialHz() - hz) > 50 || onPair() != pair) return false;
    if (cq_was && tx_) { tx_->setAutoSource("Scheduler"); tx_->autoControl()->set_auto("cq", true); tx_->setAutoSource("CAT"); }   // Auto CQ stops on a band change: on again on the new band
    return true;
}
void Scheduler::applySettings(const sch::Rule& r) {
    if (!tx_ || !tx_->autoControl()) return;
    tx_->setAutoSource("Scheduler");
    if (r.power_w > 0) tx_->autoControl()->set_power("ft", r.power_w);
    for (const char* name : {"seq", "hunt", "hunt_band", "clear", "atu", "attended", "needed", "cq"})   // a fixed order: "needed" needs Auto sequence on; Auto CQ last, with the rest set
        for (const auto& a : r.autos) if (a.first == name) tx_->autoControl()->set_auto(a.first, a.second);
    tx_->setAutoSource("CAT");
}
void Scheduler::noteDecode(const QString& line, const QString& mode) {
    const int d = rx_->decoderIndex(); if ((d == 5 ? "FT4" : "FT8") != mode) return;
    const auto m = fireside::logbook::parse_ftx_message(fireside::logbook::ftx_line_text(line.toStdString()));
    if (!m.ok || m.from.empty() || m.from.find('<') != std::string::npos) return;
    const QString me = rx_->myCall().toUpper(), call = QString::fromStdString(m.from).toUpper(); if (call == me) return;
    const QString key = QString::fromStdString(fireside::logbook::band_for_hz(rx_->dialHz())) + " " + mode;
    if (key != heard_key_) { heard_.clear(); heard_key_ = key; }
    heard_.append({steady_(), call}); if (heard_.size() > 5000) heard_.erase(heard_.begin(), heard_.begin() + 1000);
}
int Scheduler::stationsNow() const {
    const sch::Rule* r = pl_.current(); const double win = r ? r->window_s : 240, now = steady_(), from = std::max(now - win, pl_.arrived_s());
    QSet<QString> s; for (const auto& h : heard_) if (h.t >= from) s.insert(h.call);
    return int(s.size());
}
void Scheduler::resume() {                                    // carry on from the band the hand chose if it is on the rule's list; otherwise back to the rule's band
    pl_.resume();
    if (pl_.current()) {
        const int here = onPair();
        if (here >= 0) { if (here != pl_.pair()) pl_.moved(steady_(), here); }
        else if (!tx_ || tx_->mayMoveBand()) { if (goTo(pl_.pair())) pl_.moved(steady_(), pl_.pair()); }
    }
    say("Scheduler resumed."); tick(); refresh();
}

void Scheduler::tick() {
    if (!isOn()) return;
    const QDateTime now = wall_(); const QTime lt = now.toLocalTime().time(), ut = now.toUTC().time();
    sch::Tick t; t.now_s = steady_(); t.local_min = lt.hour() * 60 + lt.minute(); t.utc_min = ut.hour() * 60 + ut.minute();
    t.idle = !tx_ || tx_->mayMoveBand(); t.stations = stationsNow();
    const int was_rule = pl_.rule(); const bool was_paused = pl_.paused();
    // on_pair is about the rule being followed: for a new rule the planner asks where we are in its list, so look it up there
    { const int want = sch::active_rule(pl_.rules(), t.local_min, t.utc_min);
      if (want != was_rule && want >= 0) { const sch::Rule& r = pl_.rules().rules[size_t(want)]; const int d = rx_->decoderIndex(); const std::string band = fireside::logbook::band_for_hz(rx_->dialHz()), mode = d == 5 ? "FT4" : "FT8";
                                           t.on_pair = -1; if (d == 4 || d == 5) for (size_t i = 0; i < r.pairs.size(); ++i) if (r.pairs[i] == (sch::Pair{band, mode})) { t.on_pair = int(i); break; } }
      else t.on_pair = onPair(); }
    const sch::Action a = pl_.step(t);
    switch (a.kind) {
        case sch::Action::Start: {
            const sch::Rule& r = *pl_.current();
            say(QString::fromStdString(a.why + ": " + sch::describe(r)));
            int p = a.pair; bool ok = goTo(p);
            for (int k = 0; !ok && k < int(r.pairs.size()); ++k) { pl_.failed(p); say(QString("could not tune to %1 %2: left out").arg(QString::fromStdString(r.pairs[size_t(p)].band), QString::fromStdString(r.pairs[size_t(p)].mode))); p = (p + 1) % int(r.pairs.size()); ok = goTo(p); }
            pl_.moved(steady_(), p);
            applySettings(r);
            break; }
        case sch::Action::Move: {
            const sch::Rule& r = *pl_.current(); const sch::Pair& to = r.pairs[size_t(a.pair)];
            say(QString::fromStdString(a.why) + QString(" → %1 %2").arg(QString::fromStdString(to.band), QString::fromStdString(to.mode)));
            if (goTo(a.pair)) pl_.moved(steady_(), a.pair); else { pl_.failed(a.pair); say(QString("could not tune to %1 %2: left out").arg(QString::fromStdString(to.band), QString::fromStdString(to.mode))); }
            break; }
        case sch::Action::End:
            if (tx_ && tx_->autoControl()) { tx_->setAutoSource("Scheduler"); tx_->autoControl()->set_auto("cq", false); tx_->autoControl()->set_auto("needed", false); tx_->setAutoSource("CAT"); }
            say("the schedule window ended: Auto CQ and Call needed when idle are off; the radio stays where it is.");
            break;
        case sch::Action::None:
            if (!a.why.empty() && (pl_.paused() != was_paused || a.why.find("quiet") != std::string::npos)) say(QString::fromStdString(a.why));
            break;
    }
    refresh();
}

QString Scheduler::statusText() const {
    if (!isOn()) return "Off.";
    const sch::Rule* r = pl_.current();
    if (!r) {
        if (pl_.rules().rules.empty()) return "On, but the file has no rules yet.";
        const QDateTime now = wall_(); const QTime lt = now.toLocalTime().time(), ut = now.toUTC().time();
        const int want = sch::active_rule(pl_.rules(), lt.hour() * 60 + lt.minute(), ut.hour() * 60 + ut.minute());
        if (want >= 0) return QString("On: the rule from line %1 starts when the QSO or over in progress has finished.").arg(pl_.rules().rules[size_t(want)].line);
        return "On: no rule for this time of day; the radio is left alone.";
    }
    QString s = QString("Rule from line %1").arg(r->line);
    if (pl_.pair() >= 0 && pl_.pair() < int(r->pairs.size())) s += QString(" · %1 %2").arg(QString::fromStdString(r->pairs[size_t(pl_.pair())].band), QString::fromStdString(r->pairs[size_t(pl_.pair())].mode));
    s += QString(" · %1 stations / %2 min").arg(stationsNow()).arg(r->window_s / 60);
    if (pl_.paused()) s += " · PAUSED (Resume to hop again)";
    else if (r->stay || r->pairs.size() < 2) s += " · staying";
    else {
        const double now = steady_(); const double next = std::max(pl_.arrived_s() + r->min_s, pl_.hold_until_s());
        s += next > now ? QString(" · judged in %1 min").arg(int(std::ceil((next - now) / 60.0))) : QString(" · moves on when under %1").arg(r->quiet_n);
    }
    return s;
}
void Scheduler::refresh() {
    state_->setText(statusText() + (status_.isEmpty() ? QString() : "\nLast: " + status_));
    errs_->setText(errors_); errs_->setVisible(!errors_.isEmpty());
    pause_->setText(pl_.paused() ? "Resume" : "Pause"); pause_->setEnabled(isOn() && pl_.current());
}
