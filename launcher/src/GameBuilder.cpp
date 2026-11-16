#include "GameBuilder.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QThread>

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

GameBuilder::Compiler GameBuilder::compilerFor(const QString &program, const QStringList &cflags) {
    Compiler c;
    c.program = program;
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

GameBuilder::Compiler GameBuilder::findCompiler(const QStringList &cflags) {
    QString program = qEnvironmentVariable("UC2_CC");
    if (!program.isEmpty() && !QFileInfo(program).isAbsolute()) program = QStandardPaths::findExecutable(program);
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
    return QString::fromLatin1(h.result().toHex());
}

GameBuilder::GameBuilder(QObject *parent) : QObject(parent) { refresh(); }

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
        setStatus(tr("UC2_GAME_LIB is set: the game is built outside the launcher."));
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
        m_cc = findCompiler({});
        if (m_cc.program.isEmpty())
            why = tr("Building the game needs a C compiler. Install clang (or gcc) with your "
                     "distribution's package manager, then try again.");
    }
    if (!why.isEmpty()) {
        setStatus(why);
        return false;
    }

    m_stamp = stamp(m_paths);
    QDir(m_paths.gameDir + "/gen").removeRecursively();
    QDir(m_paths.gameDir + "/obj").removeRecursively();
    QDir().mkpath(m_paths.gameDir + "/obj");
    QFile::remove(m_paths.gameDir + "/build.log");
    appendLog("Building the game from " + isoPath.toUtf8() + "\n");

    m_stage = Lift;
    emit buildingChanged();
    setProgress(0.02);
    setStatus(tr("Recompiling the game's program…"));

    QStringList args{"lift", isoPath, "-o", m_paths.gameDir + "/gen", "--check-ret"};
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
    m_cc = compilerFor(m_cc.program, cflags);
    m_cc.flags << "-I" + m_paths.includeDir;

    QDir dir(gen);
    m_sources.clear();
    for (const QString &f : dir.entryList({"shard_*.c", "functions.c"}, QDir::Files, QDir::Name))
        m_sources << dir.filePath(f);
    if (m_sources.isEmpty()) {
        fail(tr("The recompiler wrote no code."));
        return;
    }
    m_objects.clear();
    m_nextSource = 0;
    m_compiled = 0;
    m_stage = Compile;
    setProgress(0.2);
    setStatus(tr("Compiling the game (%1)…").arg(QFileInfo(m_cc.program).fileName()));
    const int jobs = qMax(1, QThread::idealThreadCount());
    for (int i = 0; i < jobs && m_nextSource < m_sources.size(); i++) compileNext();
}

void GameBuilder::compileNext() {
    const QString src = m_sources.at(m_nextSource++);
    const QString obj = m_paths.gameDir + "/obj/" + QFileInfo(src).completeBaseName() + ".o";
    m_objects << obj;
    auto *proc = new QProcess(this);
    m_compiling << proc;
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) compileDone(proc, -1, QProcess::CrashExit);
    });
    connect(proc, &QProcess::finished, this,
            [this, proc](int code, QProcess::ExitStatus st) { compileDone(proc, code, st); });
    startProcess(proc, m_cc.program, QStringList(m_cc.flags) << "-c" << src << "-o" << obj);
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
    setProgress(0.2 + 0.75 * m_compiled / m_sources.size());
    if (m_nextSource < m_sources.size())
        compileNext();
    else if (m_compiling.isEmpty())
        startLink();
}

void GameBuilder::startLink() {
    m_stage = Link;
    setStatus(tr("Linking the game…"));
    const QString tmp = m_paths.gameDir + "/uc2_game.so.tmp";
    QStringList args = m_cc.flags;
    args << "-shared" << "-Wl,--no-undefined";
    args << m_objects;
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
    setProgress(0);
    setStatus(tr("%1 Details: %2").arg(why, m_paths.gameDir + "/build.log"));
    emit buildingChanged();
    refresh();
    emit finished(false);
}

void GameBuilder::cancel() {
    if (!building()) return;
    stopAll();
    QFile::remove(m_paths.gameDir + "/uc2_game.so.tmp");
    m_stage = Idle;
    setProgress(0);
    setStatus(tr("Building was cancelled."));
    emit buildingChanged();
    refresh();
    emit finished(false);
}
