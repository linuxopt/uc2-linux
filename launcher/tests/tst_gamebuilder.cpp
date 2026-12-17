#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "GameBuilder.h"
#include "LogTail.h"

// Stand-ins for the tools. The fake xrecomp writes a tiny lift (flags and
// three sources) and records its arguments; the fake compiler records each
// call and creates the file after -o. Exit codes come from FAKE_LIFT_EXIT and
// FAKE_CC_EXIT.
static void writeExe(const QString &path, const QByteArray &body) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("#!/bin/sh\n" + body);
    f.close();
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

static const QByteArray kFakeXrecomp =
    "printf '%s\\n' \"$@\" > \"$FAKE_ARGS_OUT\"\n"
    "out=\"$4\"\n"
    "mkdir -p \"$out\"\n"
    "printf -- '-std=c11\\n-O1\\n-fPIC\\n-ffp-model=strict\\n' > \"$out/cflags.txt\"\n"
    "for s in shard_0000 shard_0001 functions; do echo 'int x;' > \"$out/$s.c\"; done\n"
    "echo 'int y;' >> \"$out/shard_0001.c\"\n"
    "echo 'lift: something went wrong'\n"
    "exit ${FAKE_LIFT_EXIT:-0}\n";

static const QByteArray kFakeCc =
    "echo \"$*\" >> \"$FAKE_CC_LOG\"\n"
    "out=\n"
    "while [ $# -gt 0 ]; do [ \"$1\" = -o ] && out=\"$2\"; shift; done\n"
    "[ -n \"$out\" ] && : > \"$out\"\n"
    "exit ${FAKE_CC_EXIT:-0}\n";

class TstGameBuilder : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QString iso, data, bin, inc, lib, args, cclog;
    QByteArray oldPath;

    QString readAll(const QString &p) {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    }

private slots:
    void initTestCase() {
        oldPath = qgetenv("PATH");
        iso = dir.filePath("a b, (c).iso");
        data = dir.filePath("data dir");
        bin = dir.filePath("bin");
        inc = dir.filePath("include");
        lib = dir.filePath("lib/libuc2rt.so");
        args = dir.filePath("args.txt");
        cclog = dir.filePath("cc.txt");
        QVERIFY(QFile(iso).open(QIODevice::WriteOnly));
        QDir().mkpath(bin);
        QDir().mkpath(inc + "/uc2rt");
        QDir().mkpath(dir.filePath("lib"));
        QVERIFY(QFile(inc + "/uc2rt/guest.h").open(QIODevice::WriteOnly));
        QVERIFY(QFile(lib).open(QIODevice::WriteOnly));
        writeExe(bin + "/xrecomp", kFakeXrecomp);
        writeExe(bin + "/fake-cc", kFakeCc);
    }
    void init() {
        QDir(data).removeRecursively();
        QFile::remove(cclog);
        qputenv("PATH", oldPath);
        qputenv("UC2_XRECOMP", (bin + "/xrecomp").toUtf8());
        qputenv("UC2_INCLUDE", inc.toUtf8());
        qputenv("UC2_RUNTIME_LIB", lib.toUtf8());
        qputenv("UC2_DATA_DIR", data.toUtf8());
        qputenv("UC2_CC", (bin + "/fake-cc").toUtf8());
        qputenv("UC2_PROFILES", dir.filePath("profiles").toUtf8());
        qunsetenv("UC2_GAME_LIB");
        qunsetenv("UC2_TOOLCHAIN");
        qputenv("FAKE_ARGS_OUT", args.toUtf8());
        qputenv("FAKE_CC_LOG", cclog.toUtf8());
        qunsetenv("FAKE_LIFT_EXIT");
        qunsetenv("FAKE_CC_EXIT");
    }

    void gccGetsItsOwnFloatingPointFlags() {
        const QStringList cflags{"-std=c11", "-O1", "-fPIC", "-ffp-model=strict", ""};
        const auto gcc = GameBuilder::compilerFor("/usr/bin/gcc", cflags);
        QCOMPARE(gcc.flags, (QStringList{"-std=c11", "-O2", "-fPIC", "-ffp-contract=off", "-frounding-math"}));
        const auto clang = GameBuilder::compilerFor("/usr/bin/clang-19", cflags);
        QCOMPARE(clang.flags, (QStringList{"-std=c11", "-O2", "-fPIC", "-ffp-model=strict"}));
    }

    // A toolchain directory as packaging/build-toolchain.sh lays it out, with
    // the fake compiler as its clang.
    QString makeToolchain(const QString &name, bool complete = true) {
        const QString tc = dir.filePath(name);
        QDir().mkpath(tc + "/bin");
        QDir().mkpath(tc + "/lib/clang/18/include");
        QDir().mkpath(tc + "/sysroot/lib");
        QDir().mkpath(tc + "/sysroot/usr/include");
        writeExe(tc + "/bin/clang", kFakeCc);
        writeExe(tc + "/bin/ld.lld", "exit 0\n");
        for (const char *f : {"/lib/clang/18/include/stddef.h", "/sysroot/lib/libc.so.6", "/sysroot/usr/include/string.h",
                              "/VERSION"})
            QFile(tc + f).open(QIODevice::WriteOnly);
        if (!complete) QFile::remove(tc + "/sysroot/lib/libc.so.6");
        return tc;
    }

    void bundledToolchainIsUsedBeforeAnythingOnPath() {
        const QString tc = makeToolchain("tc");
        qunsetenv("UC2_CC");
        qputenv("UC2_TOOLCHAIN", tc.toUtf8());
        GameBuilder b;
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        QVERIFY2(b.error().isEmpty(), qPrintable(b.error()));
        const QStringList calls = readAll(cclog).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(calls.size(), 4);
        // Compiles see only clang's headers and the sysroot, at the flags of the lift.
        const QString inc = " -isystem " + tc + "/lib/clang/18/include -isystem " + tc + "/sysroot/usr/include";
        for (int i = 0; i < 3; i++) {
            QVERIFY2(calls[i].contains("-nostdinc" + inc), qPrintable(calls[i]));
            QVERIFY(calls[i].contains("--target=x86_64-unknown-linux-gnu"));
            QVERIFY(calls[i].contains("-ffp-model=strict"));  // clang's, as for a system clang
        }
        // The link uses lld, no system libc, and the stub library.
        QVERIFY2(calls[3].contains("-nostdlib -fuse-ld=lld " + tc + "/sysroot/lib/libc.so.6"), qPrintable(calls[3]));
        QVERIFY(!calls[3].contains("-nostdinc"));
        QVERIFY(QFileInfo::exists(data + "/game/uc2_game.so"));
    }

    void explicitCompilerBeatsTheBundledOne() {
        qunsetenv("UC2_CC");
        qputenv("UC2_TOOLCHAIN", makeToolchain("tc").toUtf8());
        const auto cc = GameBuilder::findCompiler({}, qEnvironmentVariable("UC2_TOOLCHAIN"));
        QCOMPARE(cc.program, qEnvironmentVariable("UC2_TOOLCHAIN") + "/bin/clang");
        qputenv("UC2_CC", (bin + "/fake-cc").toUtf8());
        const auto over = GameBuilder::findCompiler({}, qEnvironmentVariable("UC2_TOOLCHAIN"));
        QCOMPARE(over.program, bin + "/fake-cc");
        QVERIFY(over.compileFlags.isEmpty() && over.linkFlags.isEmpty());
    }

    void incompleteToolchainIsIgnored() {
        QVERIFY(GameBuilder::bundledClang(makeToolchain("half", false)).isEmpty());
        QVERIFY(GameBuilder::bundledClang(dir.filePath("nowhere")).isEmpty());
        QVERIFY(GameBuilder::bundledClang(QString()).isEmpty());
    }

    void anotherToolchainMeansBuildingAgain() {
        const QString tc = makeToolchain("tc");
        qputenv("UC2_TOOLCHAIN", tc.toUtf8());
        const GamePaths p = GamePaths::resolve();
        const QString before = GameBuilder::stamp(p);
        QFile v(tc + "/VERSION");
        QVERIFY(v.open(QIODevice::WriteOnly));
        v.write("clang version 19\n");
        v.close();
        QVERIFY(GameBuilder::stamp(p) != before);
    }

    void noCompilerSaysWhatToInstall() {
        qputenv("UC2_CC", "no-such-cc");
        qputenv("PATH", dir.filePath("empty").toUtf8());
        GameBuilder b;
        QVERIFY(!b.build(iso));
        QVERIFY(!b.building());
        QVERIFY(b.error().contains("clang"));
        QVERIFY(b.status().isEmpty());
    }

    void missingPiecesAreReported() {
        GameBuilder b;
        QVERIFY(!b.build(dir.filePath("nope.iso")));
        qputenv("UC2_INCLUDE", dir.filePath("no-include").toUtf8());
        QVERIFY(!b.build(iso));
        QVERIFY(b.error().contains("headers"));
        b.clearError();
        QVERIFY(b.error().isEmpty());
    }

    void buildsLiftsCompilesLinks() {
        GameBuilder b;
        QVERIFY(b.needed());
        QSignalSpy fin(&b, &GameBuilder::finished);
        QSignalSpy prog(&b, &GameBuilder::progressChanged);
        QList<int> stages;
        QStringList details;
        connect(&b, &GameBuilder::progressChanged, this, [&] {
            if (stages.isEmpty() || stages.last() != b.stage()) stages << b.stage();
            if (!b.detail().isEmpty() && (details.isEmpty() || details.last() != b.detail())) details << b.detail();
        });
        QVERIFY(b.build(iso));
        QVERIFY(b.building());
        QCOMPARE(b.stage(), 1);
        QCOMPARE(b.stageCount(), 3);
        QVERIFY(!b.build(iso));  // one build at a time
        QVERIFY(fin.wait(20000));
        // Recompile, compile, link, in order, counting the parts.
        QCOMPARE(stages.mid(0, 3), (QList<int>{1, 2, 3}));
        QVERIFY2(details.contains("3 of 3 parts"), qPrintable(details.join(" | ")));
        QVERIFY(b.error().isEmpty());
        QCOMPARE(fin.first().at(0).toBool(), true);
        QVERIFY(!b.building());
        QVERIFY2(b.status().isEmpty(), qPrintable(b.status()));
        QCOMPARE(b.progress(), 1.0);

        // xrecomp got the disc path whole and wrote into the game folder.
        const QStringList a = readAll(args).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(a.value(0), QString("lift"));
        QCOMPARE(a.value(1), iso);
        QCOMPARE(a.value(3), data + "/game/gen");
        QVERIFY(!a.contains("--hints"));  // none recorded yet
        QCOMPARE(a.value(a.indexOf("--shard") + 1), QString::number(GameBuilder::kShardSize));

        // Three compiles with the runtime headers, largest file first, then one link.
        const QStringList calls = readAll(cclog).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(calls.size(), 4);
        QVERIFY(calls[0].contains("shard_0001.c"));
        for (int i = 0; i < 3; i++) {
            QVERIFY(calls[i].contains(" -c "));
            QVERIFY(calls[i].contains("-I" + inc));
            QVERIFY(calls[i].contains("-O2"));
        }
        QVERIFY(calls[3].contains("-shared"));
        QVERIFY(calls[3].contains("-luc2rt"));

        // The library is in place, the disc-derived files are gone, and the
        // game no longer needs building.
        QVERIFY(QFileInfo::exists(data + "/game/uc2_game.so"));
        QVERIFY(!QFileInfo::exists(data + "/game/gen"));
        QVERIFY(!QFileInfo::exists(data + "/game/obj"));
        QVERIFY(!b.needed());
    }

    void newHintsMeanBuildingAgain() {
        {
            GameBuilder b;
            QSignalSpy fin(&b, &GameBuilder::finished);
            QVERIFY(b.build(iso));
            QVERIFY(fin.wait(20000));
            QVERIFY(!b.needed());
        }
        QDir().mkpath(data + "/build");
        QFile h(data + "/build/hints.txt");
        QVERIFY(h.open(QIODevice::WriteOnly));
        h.write("0x002b4db3\n");
        h.close();
        GameBuilder b;
        QVERIFY(b.needed());
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        QVERIFY(readAll(args).split('\n').contains("--hints"));
        QVERIFY(!b.needed());
    }

    void liftFailureShowsTheLog() {
        qputenv("FAKE_LIFT_EXIT", "3");
        GameBuilder b;
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        QCOMPARE(fin.first().at(0).toBool(), false);
        QVERIFY(b.error().contains("Recompiling"));
        // The box gets the end of the log, without the long command lines.
        QVERIFY2(b.errorDetails().contains("lift: something went wrong"), qPrintable(b.errorDetails()));
        QVERIFY(!b.errorDetails().contains("$ "));
        QCOMPARE(b.logPath(), data + "/game/build.log");
        QVERIFY(b.status().isEmpty());
        QCOMPARE(b.progress(), 0.0);
        QVERIFY(b.needed());
        QVERIFY(!QFileInfo::exists(data + "/game/uc2_game.so"));
    }

    void compileFailureKeepsNoLibrary() {
        qputenv("FAKE_CC_EXIT", "1");
        GameBuilder b;
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        QCOMPARE(fin.first().at(0).toBool(), false);
        QVERIFY(b.error().contains("Compiling"));
        QVERIFY(!QFileInfo::exists(data + "/game/uc2_game.so"));
    }

    void cancelSaysSoWithoutAnError() {
        GameBuilder b;
        QVERIFY(b.build(iso));
        b.cancel();
        QVERIFY(!b.building());
        QVERIFY(b.error().isEmpty());
        QVERIFY(b.status().contains("cancelled"));
    }

    void logTailKeepsTheLastLines() {
        const QString p = dir.filePath("tail.log");
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("one\n$ cc -c a.c\ntwo\n\nthree\r\nfour\n");
        f.close();
        QCOMPARE(logTail(p, 2), QString("three\nfour"));
        QCOMPARE(logTail(p, 3, true), QString("two\nthree\nfour"));
        QCOMPARE(logTail(p, 10, true), QString("one\ntwo\nthree\nfour"));
        QVERIFY(logTail(dir.filePath("missing.log"), 5).isEmpty());
    }

    void builtElsewhereIsLeftAlone() {
        const QString elsewhere = dir.filePath("dev/uc2_game.so");
        QDir().mkpath(dir.filePath("dev"));
        qputenv("UC2_GAME_LIB", elsewhere.toUtf8());
        {
            GameBuilder b;
            QVERIFY(b.needed());  // not there yet
            QVERIFY(!b.build(iso));
        }
        QVERIFY(QFile(elsewhere).open(QIODevice::WriteOnly));
        GameBuilder b;
        QVERIFY(!b.needed());
    }
};

QTEST_GUILESS_MAIN(TstGameBuilder)
#include "tst_gamebuilder.moc"
