#pragma once
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QUrl>
#include <QVariantMap>

// Runs `xrecomp identify --json <path>` and reports the parsed result.
class GameIdentifier : public QObject {
    Q_OBJECT
public:
    explicit GameIdentifier(QObject *parent = nullptr);
    ~GameIdentifier() override;

    // Starts an identification (cancels any one in flight). Emits finished() once.
    Q_INVOKABLE void identify(const QString &path);
    // Convenience for QML: file:// URL -> local filesystem path.
    Q_INVOKABLE QString toLocalPath(const QUrl &url) const;

    void setTimeoutMs(int ms) { m_timeoutMs = ms; }

signals:
    // Keys mirror xrecomp's JSON; on failure {ok:false, error:"..."}.
    void finished(const QVariantMap &result);

private:
    void reportFailure(const QString &message);
    void onProcessFinished(int exitCode, QProcess::ExitStatus status);
    void cleanup();

    QProcess *m_proc = nullptr;
    QTimer m_timer;
    bool m_timedOut = false;
    int m_timeoutMs = 30000;
};
