#include "GameIdentifier.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>

GameIdentifier::GameIdentifier(QObject *parent) : QObject(parent) {
    m_timer.setSingleShot(true);
    connect(&m_timer, &QTimer::timeout, this, [this] {
        if (!m_proc) return;
        m_timedOut = true;
        m_proc->kill();
    });
}

GameIdentifier::~GameIdentifier() { cleanup(); }

void GameIdentifier::cleanup() {
    m_timer.stop();
    if (m_proc) {
        m_proc->disconnect(this);
        if (m_proc->state() != QProcess::NotRunning) {
            m_proc->kill();
            m_proc->waitForFinished(1000);
        }
        m_proc->deleteLater();
        m_proc = nullptr;
    }
}

QString GameIdentifier::toLocalPath(const QUrl &url) const {
    return url.isLocalFile() ? url.toLocalFile() : url.toString();
}

void GameIdentifier::reportFailure(const QString &message) {
    cleanup();
    emit finished(QVariantMap{{"ok", false}, {"error", message}});
}

void GameIdentifier::identify(const QString &path) {
    cleanup();
    m_timedOut = false;

    QString program = qEnvironmentVariable("UC2_XRECOMP");
    if (program.isEmpty()) program = QCoreApplication::applicationDirPath() + "/xrecomp";

    m_proc = new QProcess(this);
    connect(m_proc, &QProcess::errorOccurred, this, [this, program](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            reportFailure(tr("Could not start %1: %2").arg(program, m_proc->errorString()));
    });
    connect(m_proc, &QProcess::finished, this, &GameIdentifier::onProcessFinished);

    // Direct argv, never a shell: the path may contain spaces, commas, parentheses.
    m_proc->start(program, QStringList{"identify", "--json", path});
    m_timer.start(m_timeoutMs);
}

void GameIdentifier::onProcessFinished(int exitCode, QProcess::ExitStatus status) {
    if (m_timedOut) {
        reportFailure(tr("Timed out identifying the disc (%1 s)").arg(m_timeoutMs / 1000));
        return;
    }
    const QByteArray out = m_proc->readAllStandardOutput();
    // Exit code 0/1/2 all carry JSON; clap usage errors exit 2 with none. Judge by stdout.
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(out, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        QString detail = QString::fromUtf8(m_proc->readAllStandardError()).trimmed();
        if (detail.isEmpty()) detail = QString::fromUtf8(out).trimmed().left(200);
        reportFailure(tr("xrecomp gave an unreadable response (exit %1%2)%3")
                          .arg(exitCode)
                          .arg(status == QProcess::CrashExit ? tr(", crashed") : QString())
                          .arg(detail.isEmpty() ? QString() : ": " + detail));
        return;
    }
    QVariantMap result = doc.object().toVariantMap();
    if (!result.contains("ok")) result["ok"] = false;
    cleanup();
    emit finished(result);
}
