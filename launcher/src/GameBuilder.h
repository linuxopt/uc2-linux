#pragma once
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTimer>

#include "GamePaths.h"

// Builds the game from the player's own disc image, on their machine:
//   1. xrecomp lifts the disc's program to C (<game folder>/gen),
//   2. a C compiler (the AppImage's own clang, else the system's clang or
//      gcc) compiles it in parallel,
//   3. it is linked against the runtime into <game folder>/uc2_game.so.
// Nothing derived from the disc leaves the data folder; the lifted C and the
// objects are deleted once the library is built (the log stays in
// <game folder>/build.log).
//
// A stamp (<game folder>/build-stamp) records what the library was built
// with: the recompiler, the game profiles, the runtime's guest header and the
// runtime's hints. When any of them changes (an update of this app, or the
// runtime found a new entry point while playing) the game needs building
// again.
//
// Progress (for the Play tab): `stage` is 1 (recompile), 2 (compile) or 3
// (link) of `stageCount`; `progress` is 0-1 over the whole build, weighted by
// where the time goes (compiling is nearly all of it, by bytes of C);
// `detail` says how far the current step is; `elapsed` and `remaining` are
// seconds (`remaining` is -1 until there's enough to estimate from).
// A failure sets `error` (one sentence) and `errorDetails` (the end of the
// build log); `status` is only for progress and cancelling.
class GameBuilder : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool building READ building NOTIFY buildingChanged)
    Q_PROPERTY(bool needed READ needed NOTIFY neededChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
    Q_PROPERTY(int stage READ stage NOTIFY progressChanged)
    Q_PROPERTY(int stageCount READ stageCount CONSTANT)
    Q_PROPERTY(QString detail READ detail NOTIFY progressChanged)
    Q_PROPERTY(int elapsed READ elapsed NOTIFY progressChanged)
    Q_PROPERTY(int remaining READ remaining NOTIFY progressChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QString errorDetails READ errorDetails NOTIFY errorChanged)
    Q_PROPERTY(QString logPath READ logPath NOTIFY errorChanged)
public:
    // Functions per C file xrecomp writes for the launcher's builds: small
    // files keep every CPU busy to the end and let the bar move steadily
    // (about 270 files for UC2; 40% quicker on 24 threads than 500).
    static constexpr int kShardSize = 50;

    // The compiler and its flags for the lifted C, from the recompiler's
    // flags (gen/cflags.txt). `program` is empty when no compiler was found.
    //
    // `flags` go to every compile and the link; `compileFlags` and
    // `linkFlags` only to those. The latter two are empty for a system
    // compiler. For the bundled toolchain (`toolchain` is its directory) they
    // keep it off the system's headers and C library: compiling uses only
    // clang's own headers and the toolchain's sysroot; linking uses lld and
    // the sysroot's stub libc.so.6 (what the game imports from libc is
    // resolved by the player's glibc when it runs).
    struct Compiler {
        QString program, toolchain;
        QStringList flags, compileFlags, linkFlags;
    };
    // UC2_CC names the compiler; else the bundled toolchain (GamePaths::
    // toolchainDir) when it is complete; else clang, else gcc from PATH.
    // Optimisation becomes -O2; gcc gets its equivalents of clang-only flags.
    static Compiler findCompiler(const QStringList &cflags, const QString &toolchainDir = QString());
    // `toolchainDir` non-empty: `program` is that toolchain's clang.
    static Compiler compilerFor(const QString &program, const QStringList &cflags,
                                const QString &toolchainDir = QString());
    // The toolchain's clang when `toolchainDir` holds a complete toolchain
    // (clang, ld.lld, clang's headers, the sysroot), else empty.
    static QString bundledClang(const QString &toolchainDir);

    // What the game library would be built with now (hex SHA-256).
    static QString stamp(const GamePaths &p);

    explicit GameBuilder(QObject *parent = nullptr);
    ~GameBuilder() override;

    bool building() const { return m_stage != Idle; }
    bool needed() const { return m_needed; }
    double progress() const { return m_progress; }
    QString status() const { return m_status; }
    int stage() const { return int(m_stage); }
    int stageCount() const { return 3; }
    QString detail() const { return m_detail; }
    int elapsed() const { return m_elapsed; }
    int remaining() const { return m_remaining; }
    QString error() const { return m_error; }
    QString errorDetails() const { return m_errorDetails; }
    QString logPath() const { return m_paths.gameDir + "/build.log"; }

    // Re-checks whether the game needs building (after an update, or after
    // the game ran and found new entry points).
    Q_INVOKABLE void refresh();
    // Starts building from `isoPath`; false (and status says why) when it can't.
    Q_INVOKABLE bool build(const QString &isoPath);
    Q_INVOKABLE void cancel();
    // Hides the error box.
    Q_INVOKABLE void clearError();

signals:
    void buildingChanged();
    void neededChanged();
    void progressChanged();
    void statusChanged();
    void errorChanged();
    void finished(bool ok);

private:
    enum Stage { Idle, Lift, Compile, Link };

    void setStatus(const QString &s);
    void setProgress(double p);
    void setError(const QString &why, const QString &details);
    void tick();  // every 250 ms while building: time, estimates, smooth steps
    void fail(const QString &why);
    void startProcess(QProcess *proc, const QString &program, const QStringList &args);
    void liftDone(int exitCode, QProcess::ExitStatus st);
    void startCompile();
    void compileNext();
    void compileDone(QProcess *proc, int exitCode, QProcess::ExitStatus st);
    void startLink();
    void linkDone(int exitCode, QProcess::ExitStatus st);
    void stopAll();
    void appendLog(const QByteArray &text);

    GamePaths m_paths;
    Stage m_stage = Idle;
    bool m_needed = true;
    double m_progress = 0;
    QString m_status;
    QString m_detail;
    QString m_error, m_errorDetails;
    int m_elapsed = 0, m_remaining = -1;
    QTimer m_ticker;
    QElapsedTimer m_clock, m_stageClock;
    qint64 m_totalBytes = 0, m_doneBytes = 0;
    QList<qint64> m_sizes;  // bytes of each source, in m_sources order
    QString m_stamp;
    Compiler m_cc;
    QStringList m_sources, m_objects;
    int m_nextSource = 0, m_compiled = 0;
    QProcess *m_single = nullptr;      // xrecomp or the linker
    QList<QProcess *> m_compiling;     // compiler jobs
};
