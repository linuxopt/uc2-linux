#pragma once
#include <QList>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>

#include "GamePaths.h"

// Builds the game from the player's own disc image, on their machine:
//   1. xrecomp lifts the disc's program to C (<game folder>/gen),
//   2. the system C compiler (clang, else gcc) compiles it in parallel,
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
class GameBuilder : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool building READ building NOTIFY buildingChanged)
    Q_PROPERTY(bool needed READ needed NOTIFY neededChanged)
    Q_PROPERTY(double progress READ progress NOTIFY progressChanged)
    Q_PROPERTY(QString status READ status NOTIFY statusChanged)
public:
    // The compiler and its flags for the lifted C, from the recompiler's
    // flags (gen/cflags.txt). `program` is empty when no compiler was found.
    struct Compiler {
        QString program;
        QStringList flags;
    };
    // UC2_CC names the compiler; else clang, else gcc from PATH. Optimisation
    // becomes -O2; gcc gets its equivalents of clang-only flags.
    static Compiler findCompiler(const QStringList &cflags);
    static Compiler compilerFor(const QString &program, const QStringList &cflags);

    // What the game library would be built with now (hex SHA-256).
    static QString stamp(const GamePaths &p);

    explicit GameBuilder(QObject *parent = nullptr);
    ~GameBuilder() override;

    bool building() const { return m_stage != Idle; }
    bool needed() const { return m_needed; }
    double progress() const { return m_progress; }
    QString status() const { return m_status; }

    // Re-checks whether the game needs building (after an update, or after
    // the game ran and found new entry points).
    Q_INVOKABLE void refresh();
    // Starts building from `isoPath`; false (and status says why) when it can't.
    Q_INVOKABLE bool build(const QString &isoPath);
    Q_INVOKABLE void cancel();

signals:
    void buildingChanged();
    void neededChanged();
    void progressChanged();
    void statusChanged();
    void finished(bool ok);

private:
    enum Stage { Idle, Lift, Compile, Link };

    void setStatus(const QString &s);
    void setProgress(double p);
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
    QString m_stamp;
    Compiler m_cc;
    QStringList m_sources, m_objects;
    int m_nextSource = 0, m_compiled = 0;
    QProcess *m_single = nullptr;      // xrecomp or the linker
    QList<QProcess *> m_compiling;     // compiler jobs
};
