#pragma once
// Fireside's station-calling commands over CAT (user 2026-01-01; app/CAT-GUIDE.md): what \get_state, \get_needed, \call, \skip, \ignore, \unignore,
// \get_ignored, \set_band and \set_mode FT8|FT4 do, and the JSON line of each decode for \subscribe. Each action goes through the same code as the click.
#include <QByteArray>
#include <QString>
#include <string>
#include <vector>
class LogPanel; class ReceiverPanel; class Scheduler; class TransmitCard;

class CatCommands {
public:
    CatCommands(ReceiverPanel* rx, TransmitCard* tx, LogPanel* log, Scheduler* sched) : rx_(rx), tx_(tx), log_(log), sched_(sched) {}
    int command(const std::string& name, const std::vector<std::string>& args, std::string& reply);   // a Hamlib return code
    QByteArray decodeJson(const QString& line) const;   // one line ending in a newline; empty if the decoder line has no message
private:
    QByteArray stateJson() const;
    ReceiverPanel* rx_; TransmitCard* tx_; LogPanel* log_; Scheduler* sched_;
};
