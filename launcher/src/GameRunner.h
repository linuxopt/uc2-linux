#pragma once
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QVariantMap>

// Starts the game (uc2-run) from the Play tab and reports when it ends.
//
// Where things are: GamePaths. With MangoHud on (and installed) the game runs
// as `mangohud uc2-run ...`.
//
// When the game can't start or stops with an error, `error` says so in one
// sentence and `errorDetails` holds the end of its log, for the Play tab's
// error box; `status` only says the game is running.
class GameRunner : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString errorDetails READ errorDetails NOTIFY errorChanged)
    Q_PROPERTY(QString logPath READ logPath NOTIFY errorChanged)
public:
    struct Command {
        QString program;
        QStringList args;
        QString error;  // why the game can't start; empty when it can
        QString logPath;
        QStringList env;  // KEY=VALUE added to the game's environment
    };
    // The command that plays `isoPath`, or why it can't run. `online` is a
    // lobby session (LobbyClient::session()); empty plays offline.
    static Command command(const QString &isoPath, bool mangohud, const QVariantMap &online = {});

    explicit GameRunner(QObject *parent = nullptr);
    ~GameRunner() override;

    bool running() const { return m_proc != nullptr; }
    QString status() const { return m_status; }
    QString error() const { return m_error; }
    QString errorDetails() const { return m_errorDetails; }
    QString logPath() const { return m_logPath; }

    // Starts the game; false (and status says why) when it can't.
    Q_INVOKABLE bool play(const QString &isoPath, bool mangohud, const QVariantMap &online = {});
    // Hides the error box.
    Q_INVOKABLE void clearError();

signals:
    void runningChanged();
    void statusChanged();
    void errorChanged();
    void finished(int exitCode, bool crashed);

private:
    void setStatus(const QString &s);
    void setError(const QString &why, const QString &details);
    void onFinished(int exitCode, QProcess::ExitStatus st);

    QProcess *m_proc = nullptr;
    QString m_status;
    QString m_error, m_errorDetails;
    QString m_logPath;
    bool m_startFailed = false;
};
