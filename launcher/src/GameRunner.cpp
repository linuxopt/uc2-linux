#include "GameRunner.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

namespace {

QString envOr(const char *name, const QString &fallback) {
    const QString v = qEnvironmentVariable(name);
    return v.isEmpty() ? fallback : v;
}

}  // namespace

GameRunner::Command GameRunner::command(const QString &isoPath, bool mangohud) {
    Command c;
    const QString runtime = envOr("UC2_RUN", QCoreApplication::applicationDirPath() + "/uc2-run");
    const QString dataDir = envOr(
        "UC2_DATA_DIR", QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + "/uc2-native");
    const QString gameLib = envOr("UC2_GAME_LIB", dataDir + "/game/uc2_game.so");
    c.logPath = envOr("UC2_RUN_LOG", dataDir + "/logs/last-run.log");

    if (isoPath.isEmpty() || !QFileInfo::exists(isoPath))
        c.error = QObject::tr("The game disc image isn't there any more: %1").arg(isoPath);
    else if (!QFileInfo(runtime).isExecutable())
        c.error = QObject::tr("The game runtime is missing: %1").arg(runtime);
    else if (!QFileInfo::exists(gameLib))
        c.error = QObject::tr("The game hasn't been recompiled from the disc yet (%1 is missing).").arg(gameLib);
    if (!c.error.isEmpty()) return c;

    // Direct argv, never a shell: the paths may contain spaces, commas, parentheses.
    c.program = runtime;
    c.args = {"--iso", isoPath, "--game", gameLib, "--data-dir", dataDir, "--log", c.logPath};
    if (mangohud) {
        const QString mh = QStandardPaths::findExecutable("mangohud");
        if (!mh.isEmpty()) {
            c.args.prepend(c.program);
            c.program = mh;
        }
    }
    return c;
}

GameRunner::GameRunner(QObject *parent) : QObject(parent) {}

GameRunner::~GameRunner() {
    if (m_proc) {
        // The game keeps running if the launcher is closed under it.
        m_proc->disconnect(this);
        m_proc->setParent(nullptr);
    }
}

void GameRunner::setStatus(const QString &s) {
    if (s == m_status) return;
    m_status = s;
    emit statusChanged();
}

bool GameRunner::play(const QString &isoPath, bool mangohud) {
    if (m_proc) return false;
    const Command c = command(isoPath, mangohud);
    if (!c.error.isEmpty()) {
        setStatus(c.error);
        return false;
    }
    QDir().mkpath(QFileInfo(c.logPath).absolutePath());
    m_logPath = c.logPath;
    m_startFailed = false;

    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::ForwardedChannels);
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            m_startFailed = true;
            onFinished(-1, QProcess::CrashExit);
        }
    });
    connect(m_proc, &QProcess::finished, this, &GameRunner::onFinished);
    m_proc->start(c.program, c.args);
    setStatus(tr("The game is running."));
    emit runningChanged();
    return true;
}

void GameRunner::onFinished(int exitCode, QProcess::ExitStatus st) {
    if (!m_proc) return;
    const bool crashed = st == QProcess::CrashExit || exitCode != 0;
    if (m_startFailed)
        setStatus(tr("The game couldn't start: %1").arg(m_proc->errorString()));
    else if (crashed)
        setStatus(tr("The game stopped with an error (exit %1). Its log: %2").arg(exitCode).arg(m_logPath));
    else
        setStatus(QString());
    m_proc->disconnect(this);
    m_proc->deleteLater();
    m_proc = nullptr;
    emit runningChanged();
    emit finished(exitCode, crashed);
}
