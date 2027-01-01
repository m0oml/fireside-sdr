#pragma once
// The band scheduler's panel and its link to the radio (user 2026-12-17). The rules are in ~/.config/fireside/schedule.txt (see
// fireside/schedule.h for the format); the file is read again whenever it changes. Switching the scheduler on lets it move the radio and
// set the transmit card's options, Auto CQ included: each over still goes through the transmit card and its limits, and Stop still stops.
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QWidget>
#include <functional>

#include "fireside/schedule.h"

class QCheckBox; class QLabel; class QPlainTextEdit; class QPushButton; class QTimer;
class ReceiverPanel; class TransmitCard;

class Scheduler : public QWidget {
    Q_OBJECT
public:
    Scheduler(ReceiverPanel* rx, TransmitCard* tx, QWidget* parent = nullptr);
    void setFile(const QString& path);                       // tests: another file
    QString file() const { return path_; }
    void setClock(std::function<QDateTime()> wall, std::function<double()> steady) { wall_ = std::move(wall); steady_ = std::move(steady); }   // tests
    void setEnabledByUser(bool on);                          // the on/off tick (remembered)
    bool isOn() const;
    class QCheckBox* onBox() const { return on_; }           // CAT \\set_auto schedule
    QString statusText() const;
    QString errorsText() const;
    int stationsNow() const;                                  // different callsigns heard on this band/mode in the rule's window, since arriving
    const fireside::schedule::Planner& planner() const { return pl_; }
    void reload();                                            // read the file now
    void tick();                                              // one step (a timer calls it every 5 s)
    void noteDecode(const QString& line, const QString& mode); // an FT8 / FT4 line heard live
    void resume();
signals:
    void message(const QString& text);                        // for the app log
private:
    ReceiverPanel* rx_; TransmitCard* tx_;
    QString path_; qint64 file_mtime_ = -2; qint64 file_size_ = -1;
    fireside::schedule::Planner pl_; QString errors_, status_;
    QCheckBox* on_ = nullptr; QPushButton *pause_ = nullptr, *open_ = nullptr; QLabel *state_ = nullptr, *errs_ = nullptr; QPlainTextEdit* view_ = nullptr; QTimer* timer_ = nullptr;
    std::function<QDateTime()> wall_; std::function<double()> steady_;
    struct Heard { double t; QString call; }; QList<Heard> heard_; QString heard_key_;
    int onPair() const;                                       // the active rule's pair the radio is on, or -1
    bool goTo(int pair);                                      // tune to a pair (FT8/FT4 frequency of the band); false if it could not
    void applySettings(const fireside::schedule::Rule& r);
    void say(const QString& s);
    void refresh();
};
