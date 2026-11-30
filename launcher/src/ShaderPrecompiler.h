#pragma once
#include <QObject>
#include <QProcess>
#include <QString>

// The Graphics tab's "Precompile shaders": runs `uc2-run
// --precompile-shaders`, which builds every shader and pipeline the game has
// used on this computer (translating them again after an update) so play
// does not stall on them. Progress comes from its "shaders DONE/TOTAL" lines.
class ShaderPrecompiler : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
public:
    explicit ShaderPrecompiler(QObject *parent = nullptr);
    ~ShaderPrecompiler() override;

    bool running() const { return m_proc != nullptr; }
    double progress() const { return m_progress; }
    QString status() const { return m_status; }

    // Starts it; false (and status says why) when it can't.
    Q_INVOKABLE bool start();
    Q_INVOKABLE void cancel();

    // One line of uc2-run's output: updates progress and status. Exposed for tests.
    void readLine(const QString &line);

signals:
    void runningChanged();
    void progressChanged();
    void statusChanged();
    void finished(bool ok);

private:
    void setStatus(const QString &s);
    void setProgress(double p);
    void onFinished(int exitCode, QProcess::ExitStatus st);

    QProcess *m_proc = nullptr;
    QByteArray m_buf;
    double m_progress = 0;
    QString m_status, m_result;
};
