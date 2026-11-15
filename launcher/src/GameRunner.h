#pragma once
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>

// Starts the game (uc2-run) from the Play tab and reports when it ends.
//
// Where things are, each overridable by an environment variable:
//   runtime        UC2_RUN       else uc2-run next to the launcher
//   data folder    UC2_DATA_DIR  else $XDG_DATA_HOME/uc2-native
//   game library   UC2_GAME_LIB  else <data folder>/game/uc2_game.so
//   log            UC2_RUN_LOG   else <data folder>/logs/last-run.log
// With MangoHud on (and installed) the game runs as `mangohud uc2-run ...`.
class GameRunner : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
public:
    struct Command {
        QString program;
        QStringList args;
        QString error;  // why the game can't start; empty when it can
        QString logPath;
    };
    // The command that plays `isoPath`, or why it can't run.
    static Command command(const QString &isoPath, bool mangohud);

    explicit GameRunner(QObject *parent = nullptr);
    ~GameRunner() override;

    bool running() const { return m_proc != nullptr; }
    QString status() const { return m_status; }

    // Starts the game; false (and status says why) when it can't.
    Q_INVOKABLE bool play(const QString &isoPath, bool mangohud);

signals:
    void runningChanged();
    void statusChanged();
    void finished(int exitCode, bool crashed);

private:
    void setStatus(const QString &s);
    void onFinished(int exitCode, QProcess::ExitStatus st);

    QProcess *m_proc = nullptr;
    QString m_status;
    QString m_logPath;
    bool m_startFailed = false;
};
