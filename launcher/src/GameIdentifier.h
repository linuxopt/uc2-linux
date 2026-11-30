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
    // A path the player typed or pasted, made local: file:// URLs, a leading
    // ~/, surrounding quotes and spaces. Empty stays empty.
    Q_INVOKABLE static QString normalizePath(const QString &typed);
    // The folder holding `path`, as a URL for a file dialog's start folder
    // (home when the path is empty or its folder is gone).
    Q_INVOKABLE QUrl folderUrlOf(const QString &path) const;
    // Whether the saved disc image (file or folder) is still there.
    Q_INVOKABLE bool exists(const QString &path) const;

    // A disc image that moved: the first file or folder with the same name
    // under `roots`, at most `depth` levels down (hidden folders skipped, at
    // most `maxDirs` folders looked at); empty when none.
    static QString findMoved(const QString &oldPath, const QStringList &roots, int depth = 3, int maxDirs = 20000);
    // The same over the likely places: the old folder and its two parents,
    // ~/Downloads, ~/Games, home, and mounted drives (/run/media/$USER,
    // /media/$USER, /mnt).
    Q_INVOKABLE QString findMoved(const QString &oldPath) const;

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
