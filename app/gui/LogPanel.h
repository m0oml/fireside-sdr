#pragma once
// The Log tab: this app keeps no logbook of its own. It hands QSOs to the user's Wavelog instance (REST API v2) and keeps a local ADIF safety copy.
// Receive-only helper: it reads the dial/mode from the receiver and never touches the radio or the transmitter.
#include <QHash>
#include <QJsonObject>
#include <QStringList>
#include <QDateTime>
#include <QWidget>
#include <functional>
#include <memory>
#include "fireside/award.h"
#include "fireside/logbook.h"
#include "fireside/qrz.h"
#include <QSet>
class QCheckBox; class QComboBox; class QLabel; class QLineEdit; class QNetworkAccessManager; class QNetworkReply; class QPlainTextEdit; class QPushButton; class QSpinBox; class QTimer;
class ReceiverPanel; class QrzClient;

class LogPanel : public QWidget {
    Q_OBJECT
public:
    explicit LogPanel(ReceiverPanel* rx, QWidget* parent = nullptr);
    void loadConfirmed();                                 // which DXCC entities are confirmed (LoTW or card): Wavelog's confirmation list (API v2), at start-up, then the new ones every 5 minutes
    int dxccNeedKind(const QString& call) const;          // 1: needed DXCC (hunt ticked, entity not confirmed); 2: DXCC new band (that tick, not confirmed on the dial's band); 0: neither, or confirmations not read
    void setHuntBand(bool on);
    QString confirmedStatus() const;
    QJsonObject entityStatus(const QString& entity) const;   // CAT \get_needed: the entity's confirmed and worked bands (null: not read yet)
    void setConfirmedForTests(const QStringList& calls);
    QCheckBox* huntBox() const { return hunt_; } QCheckBox* huntBandBox() const { return hunt_band_; }   // CAT / scheduler names "hunt", "hunt_band"
    void setHunt(bool on);                                // the "Hunt needed DXCC" tick
    // (tests) these calls' entities are confirmed, the hunt is on: setConfirmedForTests
    void setServer(const QString& url, const QString& token, int station);    // also what the connection fields show
    bool configured() const;
    void setLocalDir(const QString& dir);                                     // where log.adi / unsent.adi live (default ~/.local/share/fireside); tests redirect it
    QString localDir() const { return dir_; }
    void setCall(const QString& call);                                        // fills the form (e.g. from a decoded FT8 line) and runs the worked-before lookup
    bool fillFromDecode(const QString& decoderLine);                          // FT8/FT4 line -> callsign, grid, our report, their report; false when the line has no callsign
    QString callText() const;
    QString rstRcvdText() const;                                              // tests
    void refreshLastContacts();                                               // from the local ADIF copy at once, then from Wavelog when it answers (QSOs logged elsewhere show too)
    void refreshFromWavelog();                                               // last logged contacts, shown under the lookup result
    QWidget* takeLookupWidget();                                              // the small lookup box (callsign + Enter) for the Receiver tab
    QWidget* takeFormWidget();                                                // the large log form that takes over the Band and Mode cards while open
    void setCallText(const QString& call);                                    // typing a callsign without looking it up (tests)
    void enterPressed();                                                      // Enter in the callsign box: first press looks it up, the second opens the log form
    void openForm(); void closeForm(); bool formOpen() const { return form_open_; }
    void clearForm();
    void testConnection();
    void fetchStation();                                // the Wavelog station profile's callsign / grid square (read-only)
    void lookupNow();
    void logNow();                                                            // log the form's QSO now (UTC time of the click)
    void sendUnsent();
    void pushRadioIfChanged();                                                // sends dial, mode and power when one changed, or every 5 minutes so Wavelog never shows the radio as stale
    int unsentCount() const;
    QString status() const { return status_; }
    QString workedText() const;
    QSize lookupSizeHint() const;                       // the small box's preferred size
    void showLookupResult(const QString& html);         // the lookup result line(s) in the small box (tests use it to check the box never changes size)
    QString lastContactsText() const;
    uint64_t radioPushes() const { return radio_pushes_; }
    QString radioPushStatus() const;                                          // the line under the tick (tests)
    void setRadioPush(bool on);
    // A decoded FT8/FT4 line addressed to us (someone answering): fills the entry from it and looks the caller up, like a double-click, unless the entry already
    // holds another callsign (typed, or an earlier caller: the first one stays until logged or cleared) or a form is open, or the caller was logged in the last
    // 10 minutes (their RR73 / 73 after the QSO). The same caller again only updates the report they sent.
    void callerDecoded(const QString& line);
    void logAuto(const QString& call, const QString& grid, const QString& rstSent, const QString& rstRcvd, qint64 timeOnUtc = 0);   // a QSO the FT8 sequencer completed: logged now (Wavelog + the local copy)
    QString autoCall() const { return auto_call_; }
    void loadWorkedIndex();                                                   // the log from Wavelog (read-only) for the new DXCC / continent / zone / grid tags: all of it once, then only QSOs newer than the last one seen (every 10 minutes)
    QString highlightStatus() const;                                          // "Log read: 108 QSOs, 31 DXCC, 52 grids" (tests)
    const fireside::award::WorkedIndex& workedIndex() const { return index_; }
    bool workedIndexReady() const { return index_ready_; }
    void addQsoNotes(const QString& call, const QString& notes);   // the QSO just logged automatically: its messages both ways into NOTES (log.adi, unsent.adi, Wavelog)
    void checkWorked(const QString& call);                                    // FT8/FT4 decode: is this station new / new on this band or mode / already worked? (answered through workedKnown; read-only, cached, one request at a time)
    QrzClient* qrz() const { return qrz_; }                                    // QRZ.com callbook (its settings card is on this tab)
    void setQrzCredentials(const QString& user, const QString& password);   // what the QRZ fields show (tests)
    void qrzSaveAndLogin();                                                   // the card's button: saves qrz.env (0600), logs in
    QString qrzStatus() const;
    QString myGrid() const;
    void setMyGrid(const QString& g);
    void setTxPowerSource(std::function<double()> f) { tx_pwr_ = std::move(f); }   // our power for TX_PWR (0 = unknown)                                          // tools / tests (normally from the Wavelog station profile)
    void saveSettings();                                                      // station id, radio name; the token goes to a 0600 file, never to QSettings
signals:
    void statusChanged(const QString&);
    void callConfirmed(const QString& call, int conf);                        // the same lookup, Wavelog's own DXCC confirmation: -1 not said, 0 not confirmed, 1 confirmed on another band, 2 on this band (sent just before callWorked)
    void callWorked(const QString& call, int state);                          // the same lookup, never outranked by an award tag: 0 never worked, 1 worked on another band/mode, 2 on this one (the hunt skips worked stations)
    void workedKnown(const QString& call, int state);                         // 0 = new callsign, 1 = worked, but not on this band and mode, 2 = already worked on this band and mode; 3..9: fireside::award::Tag (new DXCC, grid...), which outranks 0..2
    void activeChanged(bool open);                                            // the large log form opened / closed
private:
    qint64 auto_time_on_ = 0;   // logAuto: the sequenced QSO's start, for formQso
    // The last QSO the sequencer logged: the same call, band and mode completed again within kRepeatS (they missed our RR73 and called again,
    // S57LU 2026-11-28) updates that entry instead of adding a second one (user's choice): reports, grid and end time; the start stays.
    static constexpr qint64 kRepeatS = 15 * 60;
    struct LastAuto { fireside::logbook::Qso q; std::string rec; qint64 at = 0; } last_auto_; bool auto_logging_ = false;
    void updateRepeat(const fireside::logbook::Qso& q);
    void patchWavelog(const fireside::logbook::Qso& u, const QJsonObject& body, const QString& what, const QString& line);
    void showLastRows(const QList<QStringList>& rows, const QString& source);
    QTimer* recent_timer_ = nullptr; bool wavelog_recent_ok_ = false;
    void pumpWorked();
    void emitWorked(const QString& call, int state, int conf = -1);    // the worked-before state, or the award tag when the log index has one
    struct IndexLoad { fireside::award::WorkedIndex idx; long long since = 0, max_id = 0; };
    void fetchIndexPage(int page, std::shared_ptr<IndexLoad> load);
    fireside::award::ConfirmedDxcc confirmed_; bool conf_ready_ = false, conf_busy_ = false; QCheckBox* hunt_ = nullptr; QCheckBox* hunt_band_ = nullptr; QLabel* conf_state_ = nullptr;
    struct ConfLoad { fireside::award::ConfirmedDxcc dxcc; QSet<qint64> ids; QString since; qint64 started = 0; };
    void fetchConfirmedPage(int page, std::shared_ptr<ConfLoad> load);
    QSet<qint64> conf_ids_; qint64 conf_read_s_ = 0, conf_full_s_ = 0;   // when the last read, and the last whole list, started
    fireside::award::WorkedIndex index_; long long index_max_id_ = 0; bool index_ready_ = false, index_busy_ = false; fireside::award::Options hl_; QLabel* hl_state_ = nullptr;
    QHash<QString, int> worked_cache_; /* state + 10 * (conf + 1) */ QStringList worked_queue_; bool worked_busy_ = false;
    QNetworkReply* post(const QString& path, const QByteArray& body);
    QNetworkReply* get(const QString& path);
    void setStatus(const QString& s);
    void loadFromFiles();
    void writeTokenFile();
    fireside::logbook::Qso formQso() const;
    QString currentMode() const;
    ReceiverPanel* rx_; QNetworkAccessManager* net_;
    QLineEdit *url_, *token_, *call_, *rst_sent_, *rst_rcvd_, *name_, *grid_, *comment_, *my_call_, *my_grid_, *radio_name_; QSpinBox* station_; QComboBox* station_box_;
    QLabel *worked_, *freq_mode_, *state_, *entry_status_; QWidget *lookup_w_, *form_w_; QLabel *form_title_, *form_info_, *form_status_; QPushButton* look_btn_; QString looked_up_; bool form_open_ = false; QCheckBox* push_; QPushButton *log_btn_, *unsent_btn_; QPlainTextEdit* recent_; QLabel *last_title_, *last_qsos_; QTimer* push_timer_;
    QrzClient* qrz_ = nullptr; QLineEdit *qrz_user_ = nullptr, *qrz_pass_ = nullptr; QCheckBox* qrz_every_ = nullptr; QLabel* qrz_state_ = nullptr;
    std::function<void()> rerender_; std::function<double()> tx_pwr_;                     // the current lookup's renderer (QRZ answers after Wavelog: draw again)
    QString auto_call_, last_logged_; QDateTime last_logged_at_;
    QString status_, dir_, last_looked_up_; double last_push_hz_ = -1; QString last_push_mode_; int last_push_w_ = -1; qint64 last_push_ms_ = 0, push_retry_ms_ = 0; QLabel* push_state_ = nullptr; uint64_t radio_pushes_ = 0; int lookup_serial_ = 0; bool loading_ = false;
};
