#include "CatCommands.h"
#include <QAbstractButton>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <cctype>
#include "LogPanel.h"
#include "ReceiverPanel.h"
#include "Scheduler.h"
#include "TransmitCard.h"
#include "fireside/dxcc.h"
#include "fireside/logbook.h"
#include "fireside/qrz.h"
#include "fireside/rigctl.h"

using namespace fireside;
namespace {
std::string upper(std::string s) { for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c))); return s; }
QByteArray line_of(const QJsonObject& o) { return QJsonDocument(o).toJson(QJsonDocument::Compact) + "\n"; }
QString need_name(int kind) { return kind == 1 ? "needed" : kind == 2 ? "new band" : ""; }
QString entity_of(const QString& call, const QString& grid) { const auto e = decode::dxcc_entity(call.toStdString(), grid.left(4).toStdString()); return e.ok ? QString::fromStdString(e.dxcc) : QString(); }
QJsonValue text_or_null(const QString& s) { return s.isEmpty() ? QJsonValue() : QJsonValue(s); }
}  // namespace

QByteArray CatCommands::decodeJson(const QString& line) const {
    const QStringList f = line.split(' ', Qt::SkipEmptyParts);
    int snr = 0; const std::string text = logbook::ftx_line_text(line.toStdString(), &snr); const auto m = logbook::parse_ftx_message(text);
    if (!m.ok || m.from.empty() || f.size() < 5) return {};
    const QString from = QString::fromStdString(m.from), base = QString::fromStdString(qrz::base_call(m.from));
    const QString grid = m.grid.empty() ? rx_->heardGrid(from) : QString::fromStdString(m.grid);
    const int tag = rx_->tagOf(base), worked = rx_->workedState(base);
    static const char* kTags[] = {"new DXCC", "new DXCC band", "new continent", "new CQ zone", "new ITU zone", "new grid", "new grid band"};
    QJsonObject o{{"type", "decode"}, {"utc", f[0]}, {"snr", snr}, {"dt", f[2].toDouble()}, {"df", f[3].toInt()},
                  {"mode", rx_->decoderIndex() == 5 ? "FT4" : "FT8"}, {"band", rx_->bandName() + "m"}, {"text", QString::fromStdString(text).section("  ", 0, 0).trimmed()},
                  {"from", from}, {"to", text_or_null(QString::fromStdString(m.to))}, {"cq", m.cq}, {"grid", text_or_null(grid)}, {"entity", text_or_null(entity_of(from, grid))},
                  {"need", text_or_null(need_name(rx_->huntKindNow(from)))}, {"tag", tag >= 3 && tag <= 9 ? QJsonValue(kTags[tag - 3]) : QJsonValue()},
                  {"worked", worked < 0 ? QJsonValue() : QJsonValue(worked)}, {"ignored", rx_->isIgnored(base)}};
    return line_of(o);
}

QByteArray CatCommands::stateJson() const {
    const int dec = rx_->decoderIndex();
    QJsonObject o{{"freq_hz", rx_->dialHz()}, {"band", rx_->bandName().isEmpty() ? QJsonValue() : QJsonValue(rx_->bandName() + "m")},
                  {"mode", dec == 5 ? QJsonValue("FT4") : dec == 4 ? QJsonValue("FT8") : QJsonValue()},
                  {"our_slot", tx_->ourParity() ? "odd" : "even"}, {"tx_hz", tx_->txAudioHz()}, {"tx", tx_->keyedNow()}, {"transmit_ready", tx_->transmitReady()},
                  {"power_w", tx_->ftPowerW()}, {"message", tx_->statusText()}};
    const QString dx = tx_->qsoPartnerNow();
    o["qso"] = dx.isEmpty() ? QJsonValue() : QJsonValue(QJsonObject{{"call", dx}, {"stage", tx_->qsoStageNow()}, {"try", tx_->qsoTriesNow()}, {"sending", tx_->messageText()}});
    QJsonArray q; for (const auto& c : rx_->queueNow()) q.append(QJsonObject{{"call", c.first}, {"needed", c.second}}); o["queue"] = q;
    QJsonObject autos; auto* a = tx_->autoControl();
    for (const char* n : {"seq", "needed", "cq", "attended", "clear", "atu", "wspr", "hunt", "hunt_band", "schedule"}) { bool on = false; if (a->get_auto(n, on) == rigctl::kOk) autos[n] = on; }
    o["auto"] = autos; o["schedule"] = sched_->statusText().section('\n', 0, 0);
    return line_of(o);
}

int CatCommands::command(const std::string& name, const std::vector<std::string>& args, std::string& reply) {
    const auto json = [&](const QByteArray& b) { reply = b.trimmed().toStdString(); return rigctl::kOk; };
    if (name == "get_state") return json(stateJson());
    if (name == "get_ignored") {
        QJsonArray calls, entities; for (const auto& c : rx_->ignoreList().calls()) calls.append(QString::fromStdString(c)); for (const auto& e : rx_->ignoreList().entities()) entities.append(QString::fromStdString(e));
        return json(line_of({{"calls", calls}, {"entities", entities}}));
    }
    if (name == "ignore" || name == "unignore") {
        const bool add = name == "ignore"; if (args.empty()) return rigctl::kEInval;
        auto& l = rx_->ignoreList(); bool ok;
        if (args[0] == "entity") { std::string e; for (size_t i = 1; i < args.size(); ++i) e += (i > 1 ? " " : "") + args[i]; ok = add ? l.add_entity(e) : l.remove_entity(e); }
        else { const size_t i = args[0] == "call" ? 1 : 0; if (args.size() != i + 1) return rigctl::kEInval; ok = add ? l.add_call(args[i]) : l.remove_call(args[i]); }
        if (!ok) return rigctl::kEInval;
        std::string what; for (const auto& a : args) what += " " + a;
        tx_->note(QString("CAT: %1%2").arg(QString::fromStdString(name), QString::fromStdString(what)));
        rx_->ignoreListChanged();
        if (const QString dx = tx_->qsoPartnerNow(); add && !dx.isEmpty() && rx_->isIgnored(dx)) tx_->cancelQso(dx);
        return rigctl::kOk;
    }
    if (name == "set_band" || name == "set_mode") {
        QString band = rx_->bandName(), mode = rx_->decoderIndex() == 5 ? "FT4" : "FT8";
        if (name == "set_band") {
            if (args.empty() || args.size() > 2) return rigctl::kEInval;
            band = QString::fromStdString(args[0]); if (band.endsWith('m') || band.endsWith('M')) band.chop(1);
            if (args.size() == 2) mode = QString::fromStdString(upper(args[1]));
        } else { if (args.size() != 1) return rigctl::kEInval; mode = QString::fromStdString(upper(args[0])); }
        if (mode != "FT8" && mode != "FT4") return rigctl::kEInval;
        if (band.isEmpty()) band = "20";
        if (!tx_->mayMoveBand()) { tx_->note(QString("CAT: %1 refused: an over, a QSO or a send is in progress").arg(QString::fromStdString(name))); return rigctl::kERejected; }
        if (!rx_->selectFtOn(band, mode == "FT4")) return rigctl::kEInval;
        tx_->note(QString("CAT: %1 m %2").arg(band, mode));
        return rigctl::kOk;
    }
    // the rest name a station
    if (args.empty()) return rigctl::kEInval;
    const std::string call = upper(args[0]); if (!logbook::valid_call(call)) return rigctl::kEInval;
    const QString qcall = QString::fromStdString(call), base = QString::fromStdString(qrz::base_call(call));
    if (name == "get_needed") {
        if (args.size() != 1) return rigctl::kEInval;
        QJsonObject o = log_->entityStatus(entity_of(qcall, rx_->heardGrid(qcall)));
        o["call"] = qcall; o["need"] = text_or_null(need_name(rx_->huntKindNow(qcall))); o["ignored"] = rx_->isIgnored(base);
        return json(line_of(o));
    }
    if (name == "skip") {
        int minutes = 10; if (args.size() > 2) return rigctl::kEInval;
        if (args.size() == 2) { bool ok = false; minutes = QString::fromStdString(args[1]).toInt(&ok); if (!ok || minutes < 1 || minutes > 24 * 60) return rigctl::kEInval; }
        tx_->note(QString("CAT: skip %1 for %2 min").arg(base).arg(minutes));
        rx_->skipCall(base, minutes);
        if (const QString dx = tx_->qsoPartnerNow(); !dx.isEmpty() && QString::fromStdString(qrz::base_call(dx.toStdString())) == base) tx_->cancelQso(dx);
        return rigctl::kOk;
    }
    if (name == "call") {
        int df = 0, parity = -1;
        for (size_t i = 1; i < args.size(); ++i) {
            const std::string a = upper(args[i]); bool ok = false; const int v = QString::fromStdString(a).toInt(&ok);
            if (a == "EVEN") parity = 0; else if (a == "ODD") parity = 1; else if (ok && v >= 200 && v <= 2900) df = v; else return rigctl::kEInval;
        }
        QString why; return tx_->catCall(qcall, df, parity, why) ? rigctl::kOk : rigctl::kERejected;
    }
    return rigctl::kENavail;
}
