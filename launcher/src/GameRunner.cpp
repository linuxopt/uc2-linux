#include "GameRunner.h"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#include "GamePaths.h"
#include "LogTail.h"

GameRunner::Command GameRunner::command(const QString &isoPath, bool mangohud, const QVariantMap &online) {
    Command c;
    const GamePaths p = GamePaths::resolve();
    const QString &runtime = p.runtime;
    const QString &dataDir = p.dataDir;
    const QString &gameLib = p.gameLib;
    c.logPath = p.logPath;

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
    // Online: the runtime's network card goes through the lobby's relay
    // (runtime/src/net/relay.h). Cheats never reach an online game.
    if (!online.isEmpty())
        c.env = {"UC2_NET_SERVER=" + online.value("server").toString(), "UC2_NET_TOKEN=" + online.value("token").toString(),
                 "UC2_NET_VADDR=" + online.value("vaddr").toString()};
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

void GameRunner::setError(const QString &why, const QString &details) {
    if (why == m_error && details == m_errorDetails) return;
    m_error = why;
    m_errorDetails = details;
    emit errorChanged();
}

void GameRunner::clearError() { setError(QString(), QString()); }

bool GameRunner::play(const QString &isoPath, bool mangohud, const QVariantMap &online) {
    if (m_proc) return false;
    const Command c = command(isoPath, mangohud, online);
    if (!c.error.isEmpty()) {
        setStatus(QString());
        setError(c.error, QString());
        return false;
    }
    clearError();
    QDir().mkpath(QFileInfo(c.logPath).absolutePath());
    m_logPath = c.logPath;
    m_startFailed = false;

    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::ForwardedChannels);
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &kv : c.env) env.insert(kv.section('=', 0, 0), kv.section('=', 1));
    if (c.env.isEmpty())  // offline: no stale session from the launcher's own environment
        for (const char *k : {"UC2_NET_SERVER", "UC2_NET_TOKEN", "UC2_NET_VADDR"}) env.remove(k);
    m_proc->setProcessEnvironment(env);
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
    setStatus(QString());
    if (m_startFailed)
        setError(tr("The game couldn't start: %1").arg(m_proc->errorString()), QString());
    else if (st == QProcess::CrashExit)
        setError(tr("The game crashed."), logTail(m_logPath, 30));
    else if (crashed)
        setError(tr("The game stopped with an error (exit code %1).").arg(exitCode), logTail(m_logPath, 30));
    m_proc->disconnect(this);
    m_proc->deleteLater();
    m_proc = nullptr;
    emit runningChanged();
    emit finished(exitCode, crashed);
}
