#include "GameBuilder.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QThread>
#include <algorithm>
#include <cmath>

#include "LogTail.h"

namespace {

bool hashFile(QCryptographicHash &h, const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    h.addData(QFileInfo(path).fileName().toUtf8());
    h.addData(&f);
    return true;
}

QString readStamp(const QString &gameDir) {
    QFile f(gameDir + "/build-stamp");
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QString::fromLatin1(f.readAll()).trimmed();
}

// The profiles xrecomp uses: UC2_PROFILES, else next to it (AppImage:
// usr/share/uc2-native/profiles), else the source tree's.
QString profilesDir(const GamePaths &p) {
    const QString env = qEnvironmentVariable("UC2_PROFILES");
    if (!env.isEmpty()) return env;
    const QString bundled = QDir::cleanPath(QFileInfo(p.xrecomp).absolutePath() + "/../share/uc2-native/profiles");
    return bundled;
}

}  // namespace

// clang's own headers in the toolchain (lib/clang/<version>/include), or empty.
static QString resourceIncludeDir(const QString &toolchainDir) {
    const QDir clangLib(toolchainDir + "/lib/clang");
    for (const QString &v : clangLib.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const QString inc = clangLib.filePath(v) + "/include";
        if (QFileInfo::exists(inc + "/stddef.h")) return inc;
    }
    return {};
}

QString GameBuilder::bundledClang(const QString &toolchainDir) {
    if (toolchainDir.isEmpty()) return {};
    const QString clang = toolchainDir + "/bin/clang";
    if (!QFileInfo(clang).isExecutable() || !QFileInfo(toolchainDir + "/bin/ld.lld").isExecutable()) return {};
    if (resourceIncludeDir(toolchainDir).isEmpty()) return {};
    if (!QFileInfo::exists(toolchainDir + "/sysroot/lib/libc.so.6")) return {};
    if (!QFileInfo::exists(toolchainDir + "/sysroot/usr/include/string.h")) return {};
    return clang;
}

GameBuilder::Compiler GameBuilder::compilerFor(const QString &program, const QStringList &cflags,
                                               const QString &toolchainDir) {
    Compiler c;
    c.program = program;
    if (!toolchainDir.isEmpty()) {
        c.toolchain = toolchainDir;
        c.flags << "--target=x86_64-unknown-linux-gnu";
        c.compileFlags << "-nostdinc" << "-isystem" << resourceIncludeDir(toolchainDir) << "-isystem"
                       << toolchainDir + "/sysroot/usr/include";
        c.linkFlags << "-nostdlib" << "-fuse-ld=lld" << toolchainDir + "/sysroot/lib/libc.so.6";
    }
    const bool gcc = !QFileInfo(program).fileName().contains("clang");
    for (const QString &f : cflags) {
        if (f.isEmpty()) continue;
        if (f.startsWith("-O")) {
            c.flags << "-O2";  // as scripts/build-game.sh: about 8% less CPU in a match than -O1
        } else if (gcc && f == "-ffp-model=strict") {
            c.flags << "-ffp-contract=off" << "-frounding-math";
        } else {
            c.flags << f;
        }
    }
    return c;
}

GameBuilder::Compiler GameBuilder::findCompiler(const QStringList &cflags, const QString &toolchainDir) {
    QString program = qEnvironmentVariable("UC2_CC");
    if (!program.isEmpty() && !QFileInfo(program).isAbsolute()) program = QStandardPaths::findExecutable(program);
    if (program.isEmpty()) {
        program = bundledClang(toolchainDir);
        if (!program.isEmpty()) return compilerFor(program, cflags, toolchainDir);
    }
    if (program.isEmpty()) program = QStandardPaths::findExecutable("clang");
    if (program.isEmpty()) program = QStandardPaths::findExecutable("gcc");
    if (program.isEmpty()) return {};
    return compilerFor(program, cflags);
}

QString GameBuilder::stamp(const GamePaths &p) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    hashFile(h, p.xrecomp);
    QDir prof(profilesDir(p));
    for (const QString &f : prof.entryList({"*.toml"}, QDir::Files, QDir::Name)) hashFile(h, prof.filePath(f));
    hashFile(h, p.includeDir + "/uc2rt/guest.h");
    hashFile(h, p.hints);
    // The bundled toolchain's identity (clang version, LLVM source, headers):
    // a different one builds the game again.
    hashFile(h, p.toolchainDir + "/VERSION");
    return QString::fromLatin1(h.result().toHex());
}

// Where the build's time goes, as shares of the bar: recompiling takes a few
// seconds, compiling nearly all of it, linking a few seconds.
constexpr double kLiftEnd = 0.05, kCompileEnd = 0.97;

GameBuilder::GameBuilder(QObject *parent) : QObject(parent) {
    m_ticker.setInterval(250);
    connect(&m_ticker, &QTimer::timeout, this, &GameBuilder::tick);
    refresh();
}

GameBuilder::~GameBuilder() { stopAll(); }

void GameBuilder::refresh() {
    if (building()) return;
    m_paths = GamePaths::resolve();
    bool needed;
    if (m_paths.gameLibOverridden)
        needed = !QFileInfo::exists(m_paths.gameLib);  // built elsewhere (development)
    else
        needed = !QFileInfo::exists(m_paths.gameLib) || readStamp(m_paths.gameDir) != stamp(m_paths);
    if (needed != m_needed) {
        m_needed = needed;
        emit neededChanged();
    }
}

void GameBuilder::setStatus(const QString &s) {
    if (s == m_status) return;
    m_status = s;
    emit statusChanged();
}

void GameBuilder::setProgress(double p) {
    if (p == m_progress) return;
    m_progress = p;
    emit progressChanged();
}

void GameBuilder::setError(const QString &why, const QString &details) {
    if (why == m_error && details == m_errorDetails) return;
    m_error = why;
    m_errorDetails = details;
    emit errorChanged();
}

void GameBuilder::clearError() { setError(QString(), QString()); }

void GameBuilder::tick() {
    if (!building()) return;
    m_elapsed = int(m_clock.elapsed() / 1000);
    const double t = m_stageClock.elapsed() / 1000.0;
    // The steps without countable parts creep forward on time alone, never
    // reaching their end, so the bar shows life without over-promising.
    if (m_stage == Lift)
        m_progress = kLiftEnd * (1 - std::exp(-t / 3.0));
    else if (m_stage == Link)
        m_progress = kCompileEnd + (0.995 - kCompileEnd) * (1 - std::exp(-t / 3.0));
    // Time left: from the compile rate so far, once a few seconds of it are in.
    if (m_stage == Compile && m_doneBytes > 0 && t >= 3) {
        const double rate = m_doneBytes / t;  // bytes per second
        m_remaining = int(std::ceil((m_totalBytes - m_doneBytes) / rate)) + 3;  // + linking
    } else if (m_stage == Link) {
        m_remaining = std::max(1, 3 - int(t));
    } else if (m_stage == Lift) {
        m_remaining = -1;
    }
    emit progressChanged();
}

void GameBuilder::appendLog(const QByteArray &text) {
    QFile f(m_paths.gameDir + "/build.log");
    if (f.open(QIODevice::Append)) f.write(text);
}

void GameBuilder::startProcess(QProcess *proc, const QString &program, const QStringList &args) {
    proc->setProcessChannelMode(QProcess::MergedChannels);
    appendLog("$ " + program.toUtf8() + " " + args.join(' ').toUtf8() + "\n");
    proc->start(program, args);
}

bool GameBuilder::build(const QString &isoPath) {
    if (building()) return false;
    m_paths = GamePaths::resolve();
    if (m_paths.gameLibOverridden) {
        setError(tr("UC2_GAME_LIB is set: the game is built outside the launcher."), QString());
        return false;
    }
    QString why;
    if (isoPath.isEmpty() || !QFileInfo::exists(isoPath))
        why = tr("The game disc image isn't there any more: %1").arg(isoPath);
    else if (!QFileInfo(m_paths.xrecomp).isExecutable())
        why = tr("The recompiler is missing: %1").arg(m_paths.xrecomp);
    else if (!QFileInfo::exists(m_paths.includeDir + "/uc2rt/guest.h"))
        why = tr("The runtime's headers are missing: %1").arg(m_paths.includeDir);
    else if (!QFileInfo::exists(m_paths.runtimeLib))
        why = tr("The game runtime is missing: %1").arg(m_paths.runtimeLib);
    if (why.isEmpty()) {
        m_cc = findCompiler({}, m_paths.toolchainDir);
        if (m_cc.program.isEmpty())
            why = tr("Building the game needs a C compiler, and this launcher has none bundled. "
                     "Install clang (or gcc) with your distribution's package manager, "
                     "then try again.");
    }
    if (!why.isEmpty()) {
        setStatus(QString());
        setError(why, QString());
        return false;
    }
    clearError();

    m_stamp = stamp(m_paths);
    QDir(m_paths.gameDir + "/gen").removeRecursively();
    QDir(m_paths.gameDir + "/obj").removeRecursively();
    QDir().mkpath(m_paths.gameDir + "/obj");
    QFile::remove(m_paths.gameDir + "/build.log");
    appendLog("Building the game from " + isoPath.toUtf8() + "\n");

    m_stage = Lift;
    m_detail = tr("Reading the disc and translating its program to C");
    m_elapsed = 0;
    m_remaining = -1;
    m_clock.start();
    m_stageClock.start();
    m_ticker.start();
    emit buildingChanged();
    m_progress = 0;
    emit progressChanged();  // stage 1 starts, whatever the bar showed
    setStatus(tr("Recompiling the game's program…"));

    QStringList args{"lift", isoPath, "-o", m_paths.gameDir + "/gen", "--check-ret",
                     "--shard", QString::number(kShardSize)};
    if (QFileInfo::exists(m_paths.hints)) args << "--hints" << m_paths.hints;
    m_single = new QProcess(this);
    connect(m_single, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) fail(tr("The recompiler couldn't start."));
    });
    connect(m_single, &QProcess::finished, this, &GameBuilder::liftDone);
    startProcess(m_single, m_paths.xrecomp, args);
    return true;
}

void GameBuilder::liftDone(int exitCode, QProcess::ExitStatus st) {
    if (!m_single) return;
    appendLog(m_single->readAll());
    m_single->deleteLater();
    m_single = nullptr;
    if (st != QProcess::NormalExit || exitCode != 0) {
        fail(tr("Recompiling the game's program failed (exit %1).").arg(exitCode));
        return;
    }
    startCompile();
}

void GameBuilder::startCompile() {
    const QString gen = m_paths.gameDir + "/gen";
    QFile cf(gen + "/cflags.txt");
    if (!cf.open(QIODevice::ReadOnly)) {
        fail(tr("The recompiler wrote no compiler flags."));
        return;
    }
    const QStringList cflags = QString::fromUtf8(cf.readAll()).split('\n', Qt::SkipEmptyParts);
    m_cc = compilerFor(m_cc.program, cflags, m_cc.toolchain);
    m_cc.flags << "-I" + m_paths.includeDir;

    // Largest first: the big files start early, so no CPU is left with a
    // long one at the end while the others wait.
    QDir dir(gen);
    m_sources.clear();
    m_sizes.clear();
    m_totalBytes = m_doneBytes = 0;
    for (const QFileInfo &fi : dir.entryInfoList({"shard_*.c", "functions.c"}, QDir::Files, QDir::Size)) {
        m_sources << fi.filePath();
        m_sizes << std::max<qint64>(1, fi.size());
        m_totalBytes += m_sizes.last();
    }
    if (m_sources.isEmpty()) {
        fail(tr("The recompiler wrote no code."));
        return;
    }
    m_objects.clear();
    m_nextSource = 0;
    m_compiled = 0;
    m_stage = Compile;
    m_stageClock.start();
    m_detail = tr("0 of %1 parts").arg(m_sources.size());
    setProgress(kLiftEnd);
    setStatus(tr("Compiling the game (%1)…").arg(QFileInfo(m_cc.program).fileName()));
    const int jobs = qMax(1, QThread::idealThreadCount());
    for (int i = 0; i < jobs && m_nextSource < m_sources.size(); i++) compileNext();
}

void GameBuilder::compileNext() {
    const int index = m_nextSource++;
    const QString src = m_sources.at(index);
    const QString obj = m_paths.gameDir + "/obj/" + QFileInfo(src).completeBaseName() + ".o";
    m_objects << obj;
    auto *proc = new QProcess(this);
    m_compiling << proc;
    proc->setProperty("bytes", m_sizes.at(index));
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) compileDone(proc, -1, QProcess::CrashExit);
    });
    connect(proc, &QProcess::finished, this,
            [this, proc](int code, QProcess::ExitStatus st) { compileDone(proc, code, st); });
    startProcess(proc, m_cc.program, QStringList(m_cc.flags + m_cc.compileFlags) << "-c" << src << "-o" << obj);
}

void GameBuilder::compileDone(QProcess *proc, int exitCode, QProcess::ExitStatus st) {
    if (!m_compiling.removeOne(proc)) return;
    appendLog(proc->readAll());
    proc->disconnect(this);
    proc->deleteLater();
    if (st != QProcess::NormalExit || exitCode != 0) {
        fail(tr("Compiling the game failed (exit %1).").arg(exitCode));
        return;
    }
    m_compiled++;
    m_doneBytes += proc->property("bytes").toLongLong();
    m_detail = tr("%1 of %2 parts").arg(m_compiled).arg(m_sources.size());
    setProgress(kLiftEnd + (kCompileEnd - kLiftEnd) * double(m_doneBytes) / double(m_totalBytes));
    if (m_nextSource < m_sources.size())
        compileNext();
    else if (m_compiling.isEmpty())
        startLink();
}

void GameBuilder::startLink() {
    m_stage = Link;
    m_stageClock.start();
    m_detail = tr("Joining the parts into the game library");
    setProgress(kCompileEnd);
    emit progressChanged();  // the stage changed even when the bar is already there
    setStatus(tr("Linking the game…"));
    const QString tmp = m_paths.gameDir + "/uc2_game.so.tmp";
    QStringList args = m_cc.flags;
    args << "-shared" << "-Wl,--no-undefined";
    args << m_objects << m_cc.linkFlags;
    args << "-L" + QFileInfo(m_paths.runtimeLib).absolutePath() << "-luc2rt" << "-Wl,-rpath,$ORIGIN" << "-o" << tmp;
    m_single = new QProcess(this);
    connect(m_single, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) fail(tr("The linker couldn't start."));
    });
    connect(m_single, &QProcess::finished, this, &GameBuilder::linkDone);
    startProcess(m_single, m_cc.program, args);
}

void GameBuilder::linkDone(int exitCode, QProcess::ExitStatus st) {
    if (!m_single) return;
    appendLog(m_single->readAll());
    m_single->deleteLater();
    m_single = nullptr;
    const QString tmp = m_paths.gameDir + "/uc2_game.so.tmp";
    if (st != QProcess::NormalExit || exitCode != 0 || !QFileInfo::exists(tmp)) {
        fail(tr("Linking the game failed (exit %1).").arg(exitCode));
        return;
    }
    QFile::remove(m_paths.gameLib);
    if (!QFile::rename(tmp, m_paths.gameLib)) {
        fail(tr("Couldn't write %1.").arg(m_paths.gameLib));
        return;
    }
    QFile sf(m_paths.gameDir + "/build-stamp");
    if (sf.open(QIODevice::WriteOnly)) sf.write(m_stamp.toLatin1() + "\n");
    sf.close();
    // The lifted C and objects come from the disc and are large; only the
    // library is needed to play.
    QDir(m_paths.gameDir + "/gen").removeRecursively();
    QDir(m_paths.gameDir + "/obj").removeRecursively();
    appendLog("Built " + m_paths.gameLib.toUtf8() + "\n");

    m_stage = Idle;
    m_ticker.stop();
    m_detail.clear();
    m_remaining = -1;
    setProgress(1);
    setStatus(QString());
    emit buildingChanged();
    refresh();
    emit finished(true);
}

void GameBuilder::stopAll() {
    QList<QProcess *> procs = m_compiling;
    if (m_single) procs << m_single;
    m_compiling.clear();
    m_single = nullptr;
    for (QProcess *p : procs) {
        p->disconnect(this);
        p->kill();
        p->waitForFinished(2000);
        p->deleteLater();
    }
}

void GameBuilder::fail(const QString &why) {
    if (m_stage == Idle) return;
    stopAll();
    QFile::remove(m_paths.gameDir + "/uc2_game.so.tmp");
    m_stage = Idle;
    m_ticker.stop();
    m_detail.clear();
    m_remaining = -1;
    setProgress(0);
    setStatus(QString());
    setError(why, logTail(logPath(), 30, /*skipCommands=*/true));
    emit buildingChanged();
    refresh();
    emit finished(false);
}

void GameBuilder::cancel() {
    if (!building()) return;
    stopAll();
    QFile::remove(m_paths.gameDir + "/uc2_game.so.tmp");
    m_stage = Idle;
    m_ticker.stop();
    m_detail.clear();
    m_remaining = -1;
    setProgress(0);
    setStatus(tr("Building was cancelled."));
    emit buildingChanged();
    refresh();
    emit finished(false);
}
