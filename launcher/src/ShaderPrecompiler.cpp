#include "ShaderPrecompiler.h"

#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>

#include "GamePaths.h"

ShaderPrecompiler::ShaderPrecompiler(QObject *parent) : QObject(parent) {}

ShaderPrecompiler::~ShaderPrecompiler() {
    if (m_proc) {
        m_proc->disconnect(this);
        m_proc->kill();
        m_proc->waitForFinished(2000);
    }
}

void ShaderPrecompiler::setStatus(const QString &s) {
    if (s == m_status) return;
    m_status = s;
    emit statusChanged();
}

void ShaderPrecompiler::setProgress(double p) {
    if (p == m_progress) return;
    m_progress = p;
    emit progressChanged();
}

bool ShaderPrecompiler::start() {
    if (m_proc) return false;
    const GamePaths p = GamePaths::resolve();
    if (!QFileInfo(p.runtime).isExecutable()) {
        setStatus(tr("The game runtime is missing: %1").arg(p.runtime));
        return false;
    }
    const QString log = p.dataDir + "/logs/precompile-shaders.log";
    QDir().mkpath(QFileInfo(log).absolutePath());
    m_buf.clear();
    m_result.clear();
    setProgress(0);
    setStatus(tr("Compiling shaders…"));
    m_proc = new QProcess(this);
    m_proc->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, [this] {
        m_buf += m_proc->readAllStandardOutput();
        int nl;
        while ((nl = m_buf.indexOf('\n')) >= 0) {
            readLine(QString::fromUtf8(m_buf.left(nl)));
            m_buf.remove(0, nl + 1);
        }
    });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) onFinished(-1, QProcess::CrashExit);
    });
    connect(m_proc, &QProcess::finished, this, &ShaderPrecompiler::onFinished);
    m_proc->start(p.runtime, {"--precompile-shaders", "--data-dir", p.dataDir, "--log", log});
    emit runningChanged();
    return true;
}

void ShaderPrecompiler::readLine(const QString &line) {
    static const QRegularExpression step(R"(^shaders (\d+)/(\d+)$)");
    const auto m = step.match(line.trimmed());
    if (m.hasMatch()) {
        const double done = m.captured(1).toDouble(), total = m.captured(2).toDouble();
        if (total > 0) {
            setProgress(done / total);
            setStatus(tr("Compiling shaders… %1 of %2 pipelines").arg(m.captured(1), m.captured(2)));
        } else {
            setProgress(1);
        }
        return;
    }
    if (line.startsWith("shaders ready:") || line.startsWith("shaders:")) m_result = line.section(':', 1).trimmed();
}

void ShaderPrecompiler::onFinished(int exitCode, QProcess::ExitStatus st) {
    if (!m_proc) return;
    const bool ok = st == QProcess::NormalExit && exitCode == 0;
    if (ok)
        setStatus(m_result.startsWith("0 pipelines")
                      ? tr("Nothing to compile yet: shaders are saved as the game uses them. Play a little, then "
                           "precompile after the next update.")
                      : tr("Shaders ready: %1").arg(m_result));
    else
        setStatus(m_result.isEmpty() ? tr("Precompiling shaders failed (exit %1).").arg(exitCode)
                                     : tr("Precompiling shaders failed: %1").arg(m_result));
    setProgress(ok ? 1 : 0);
    m_proc->disconnect(this);
    m_proc->deleteLater();
    m_proc = nullptr;
    emit runningChanged();
    emit finished(ok);
}

void ShaderPrecompiler::cancel() {
    if (!m_proc) return;
    m_proc->disconnect(this);
    m_proc->kill();
    m_proc->waitForFinished(2000);
    m_proc->deleteLater();
    m_proc = nullptr;
    setProgress(0);
    setStatus(tr("Cancelled."));
    emit runningChanged();
    emit finished(false);
}
