#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "GameBuilder.h"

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

    void noCompilerSaysWhatToInstall() {
        qputenv("UC2_CC", "no-such-cc");
        qputenv("PATH", dir.filePath("empty").toUtf8());
        GameBuilder b;
        QVERIFY(!b.build(iso));
        QVERIFY(!b.building());
        QVERIFY(b.status().contains("clang"));
    }

    void missingPiecesAreReported() {
        GameBuilder b;
        QVERIFY(!b.build(dir.filePath("nope.iso")));
        qputenv("UC2_INCLUDE", dir.filePath("no-include").toUtf8());
        QVERIFY(!b.build(iso));
        QVERIFY(b.status().contains("headers"));
    }

    void buildsLiftsCompilesLinks() {
        GameBuilder b;
        QVERIFY(b.needed());
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(b.building());
        QVERIFY(!b.build(iso));  // one build at a time
        QVERIFY(fin.wait(20000));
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

        // Three compiles with the runtime headers, then one link.
        const QStringList calls = readAll(cclog).split('\n', Qt::SkipEmptyParts);
        QCOMPARE(calls.size(), 4);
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
        QVERIFY(b.status().contains("build.log"));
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
        QVERIFY(b.status().contains("Compiling"));
        QVERIFY(!QFileInfo::exists(data + "/game/uc2_game.so"));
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
