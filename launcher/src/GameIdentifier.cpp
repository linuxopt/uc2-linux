#include "GameIdentifier.h"

#include <QSet>
#include <QFileInfo>
#include <QDir>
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

bool GameIdentifier::exists(const QString &path) const { return !path.isEmpty() && QFileInfo::exists(path); }

QString GameIdentifier::findMoved(const QString &oldPath, const QStringList &roots, int depth, int maxDirs) {
    const QString name = QFileInfo(oldPath).fileName();
    if (name.isEmpty()) return {};
    QSet<QString> seen;
    int visited = 0;
    for (const QString &root : roots) {
        // Breadth first, so a copy near the top of a root wins.
        QList<QPair<QString, int>> queue{{QDir::cleanPath(root), 0}};
        while (!queue.isEmpty() && visited < maxDirs) {
            const auto [dir, level] = queue.takeFirst();
            const QString canon = QFileInfo(dir).canonicalFilePath();
            if (canon.isEmpty() || seen.contains(canon)) continue;
            seen.insert(canon);
            visited++;
            const QString candidate = dir + "/" + name;
            if (QFileInfo::exists(candidate) && QDir::cleanPath(candidate) != QDir::cleanPath(oldPath)) return candidate;
            if (level >= depth) continue;
            const QStringList subdirs = QDir(dir).entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable, QDir::Name);
            for (const QString &d : subdirs) queue.append({dir + "/" + d, level + 1});
        }
    }
    return {};
}

QString GameIdentifier::findMoved(const QString &oldPath) const {
    const QString home = QDir::homePath();
    const QString user = qEnvironmentVariable("USER");
    QStringList roots;
    QDir up(QFileInfo(oldPath).absolutePath());
    for (int i = 0; i < 3; i++) {  // the old folder, then its parents
        if (up.exists()) roots << up.path();
        if (!up.cdUp()) break;
    }
    roots << home + "/Downloads" << home + "/Games";
    for (const QString &mounts : {"/run/media/" + user, "/media/" + user, QString("/mnt")})
        for (const QString &d : QDir(mounts).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) roots << mounts + "/" + d;
    roots << home;
    return findMoved(oldPath, roots);
}

QString GameIdentifier::normalizePath(const QString &typed) {
    QString p = typed.trimmed();
    if (p.size() >= 2 && ((p.startsWith('"') && p.endsWith('"')) || (p.startsWith('\'') && p.endsWith('\''))))
        p = p.mid(1, p.size() - 2).trimmed();
    if (p.startsWith("file:")) p = QUrl(p).toLocalFile();
    if (p == "~") p = QDir::homePath();
    else if (p.startsWith("~/")) p = QDir::homePath() + p.mid(1);
    return p.isEmpty() ? QString() : QDir::cleanPath(p);
}

QUrl GameIdentifier::folderUrlOf(const QString &path) const {
    const QString dir = path.isEmpty() ? QString() : QFileInfo(path).absolutePath();
    return QUrl::fromLocalFile(!dir.isEmpty() && QFileInfo(dir).isDir() ? dir : QDir::homePath());
}
