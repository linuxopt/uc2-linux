#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "AutoRebuild.h"
#include "GameBuilder.h"
#include "GameRunner.h"
#include "uc2rt/exit_codes.h"

using V = AutoRebuild::Verdict;

static void writeExe(const QString &path, const QByteArray &body) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("#!/bin/sh\n" + body);
    f.close();
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

// The same stand-ins as tst_gamebuilder.
static const QByteArray kFakeXrecomp =
    "sleep ${FAKE_LIFT_SLEEP:-0}\n"
    "out=\"$4\"\n"
    "mkdir -p \"$out\"\n"
    "printf -- '-std=c11\\n-O1\\n-fPIC\\n' > \"$out/cflags.txt\"\n"
    "for s in shard_0000 functions; do echo 'int x;' > \"$out/$s.c\"; done\n"
    "exit ${FAKE_LIFT_EXIT:-0}\n";
static const QByteArray kFakeCc =
    "out=\n"
    "while [ $# -gt 0 ]; do [ \"$1\" = -o ] && out=\"$2\"; shift; done\n"
    "[ -n \"$out\" ] && : > \"$out\"\n"
    "exit 0\n";
// A stand-in for uc2-run: the first $FAKE_MISSES runs miss at a new address
// (or always the same one with $FAKE_SAME), like the runtime appends it to
// hints.txt only if it isn't there, and exit with 71; later runs exit
// $FAKE_END. Each run is counted in <data>/runs.
static const QByteArray kFakeRuntime =
    "n=$(cat \"$UC2_DATA_DIR/runs\" 2>/dev/null || echo 0); n=$((n+1)); echo $n > \"$UC2_DATA_DIR/runs\"\n"
    "if [ $n -le ${FAKE_MISSES:-0} ]; then\n"
    "  a=$(printf '0x%08x' $((4096 + n * 16))); [ -n \"$FAKE_SAME\" ] && a=0x00001000\n"
    "  mkdir -p \"$UC2_DATA_DIR/build\"; grep -qx \"$a\" \"$UC2_DATA_DIR/build/hints.txt\" 2>/dev/null"
    " || echo \"$a\" >> \"$UC2_DATA_DIR/build/hints.txt\"\n"
    "  exit 71\n"
    "fi\n"
    "exit ${FAKE_END:-0}\n";

class TstAutoRebuild : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QString iso, data, bin, inc, lib;
    QByteArray oldPath;

    int runs() {
        QFile f(data + "/runs");
        return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed().toInt() : 0;
    }
    // The game built once, as after the player's first build.
    void buildFirst(GameBuilder &b) {
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        QVERIFY(!b.needed());
    }
    // Waits until the game has ended and no rebuild is going on.
    void settle(GameRunner &g, GameBuilder &b) {
        QTRY_VERIFY_WITH_TIMEOUT(!g.running() && !b.building(), 60000);
        QTest::qWait(300);  // a restart follows the end of a build at once
        QVERIFY(!g.running() && !b.building());
    }

private slots:
    void initTestCase() {
        oldPath = qgetenv("PATH");
        iso = dir.filePath("game.iso");
        data = dir.filePath("data");
        bin = dir.filePath("bin");
        inc = dir.filePath("include");
        lib = dir.filePath("lib/libuc2rt.so");
        QVERIFY(QFile(iso).open(QIODevice::WriteOnly));
        QDir().mkpath(bin);
        QDir().mkpath(inc + "/uc2rt");
        QDir().mkpath(dir.filePath("lib"));
        QVERIFY(QFile(inc + "/uc2rt/guest.h").open(QIODevice::WriteOnly));
        QVERIFY(QFile(lib).open(QIODevice::WriteOnly));
        writeExe(bin + "/xrecomp", kFakeXrecomp);
        writeExe(bin + "/fake-cc", kFakeCc);
        writeExe(bin + "/uc2-run", kFakeRuntime);
    }
    void init() {
        QDir(data).removeRecursively();
        qputenv("UC2_XRECOMP", (bin + "/xrecomp").toUtf8());
        qputenv("UC2_RUN", (bin + "/uc2-run").toUtf8());
        qputenv("UC2_INCLUDE", inc.toUtf8());
        qputenv("UC2_RUNTIME_LIB", lib.toUtf8());
        qputenv("UC2_DATA_DIR", data.toUtf8());
        qputenv("UC2_CC", (bin + "/fake-cc").toUtf8());
        qputenv("UC2_PROFILES", dir.filePath("profiles").toUtf8());
        qunsetenv("UC2_GAME_LIB");
        qunsetenv("UC2_RUN_LOG");
        qunsetenv("FAKE_SAME");
        qunsetenv("FAKE_END");
        qputenv("FAKE_MISSES", "0");
    }

    // ---- the decision ----

    void exitCodeIsTheRuntimes() { QCOMPARE(UC2RT_EXIT_INDIRECT_MISS, 71); }

    void missWithNewHintAndStaleBuildRebuilds() {
        QString a;
        QCOMPARE(AutoRebuild::decide(71, false, "0x00001000\n", "0x00001000\n0x0000ABCD\n", true, {}, &a), V::Rebuild);
        QCOMPARE(a, QString("0x0000abcd"));
        // The first hint, with no hints file before.
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", true, {}, &a), V::Rebuild);
        QCOMPARE(a, QString("0x00002000"));
    }
    void otherExitCodesDoNothing() {
        for (int code : {0, 1, 70, 72, 73, 74, 75, 76, 77, 78, -1})
            QCOMPARE(AutoRebuild::decide(code, false, "", "0x00002000\n", true, {}), V::NotAMiss);
    }
    void unchangedHintsDoNothing() {
        QCOMPARE(AutoRebuild::decide(71, false, "0x00001000\n", "0x00001000\n", true, {}), V::HintsUnchanged);
        QCOMPARE(AutoRebuild::decide(71, false, "", "", true, {}), V::HintsUnchanged);
        QCOMPARE(AutoRebuild::decide(71, false, "0x00001000", "0x00001000\n\n", true, {}), V::HintsUnchanged);
    }
    void currentBuildDoesNothing() {
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", false, {}), V::BuildCurrent);
    }
    void repeatedAddressStops() {
        AutoRebuild::Session s;
        s.rebuilds = 1;
        s.addresses = {"0x00002000"};
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", true, s), V::Repeat);
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", true, {}), V::Rebuild);
    }
    void capStops() {
        AutoRebuild::Session s;
        s.rebuilds = AutoRebuild::kMaxRebuilds - 1;
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", true, s), V::Rebuild);
        s.rebuilds = AutoRebuild::kMaxRebuilds;
        QCOMPARE(AutoRebuild::decide(71, false, "", "0x00002000\n", true, s), V::CapReached);
    }
    void onlineStops() {
        QCOMPARE(AutoRebuild::decide(71, true, "", "0x00002000\n", true, {}), V::Online);
    }

    // ---- the whole thing, with stand-ins for the tools ----

    void missRebuildsAndRestarts() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "2");
        QStringList notices;
        connect(&a, &AutoRebuild::noticeChanged, this, [&] { notices << a.notice(); });
        QVERIFY(a.play(iso, false));
        settle(g, b);
        QCOMPARE(runs(), 3);  // two misses, then a game that ends well
        QVERIFY2(g.error().isEmpty(), qPrintable(g.error()));
        QVERIFY(b.error().isEmpty() && !b.needed());
        QCOMPARE(notices.size(), 4);  // up, down, up, down
        QVERIFY(notices[0].contains("hadn't built yet") && notices[0].contains("0x00001010"));
        QVERIFY(notices[1].isEmpty() && notices[3].isEmpty());
        QVERIFY(a.notice().isEmpty());
    }
    void otherExitCodeShowsTheErrorAsToday() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "0");
        qputenv("FAKE_END", "74");
        QVERIFY(a.play(iso, false));
        settle(g, b);
        QCOMPARE(runs(), 1);
        QVERIFY2(g.error().contains("exit code 74"), qPrintable(g.error()));
        QVERIFY(b.error().isEmpty());
    }
    void sameAddressAgainStopsWithTheNormalError() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "9");
        qputenv("FAKE_SAME", "1");
        QVERIFY(a.play(iso, false));
        settle(g, b);
        // The first miss is new; the build ran, the game missed the same
        // address again and the hints file didn't change: stop at 2 runs.
        QCOMPARE(runs(), 2);
        QVERIFY2(g.error().contains("exit code 71"), qPrintable(g.error()));
    }
    void capEndsARunAwayChain() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "99");
        QVERIFY(a.play(iso, false));
        settle(g, b);
        QCOMPARE(runs(), AutoRebuild::kMaxRebuilds + 1);
        QVERIFY2(g.error().contains("exit code 71"), qPrintable(g.error()));
        // The player going on by hand starts a new count.
        QVERIFY(b.needed());
        QSignalSpy fin(&b, &GameBuilder::finished);
        QVERIFY(b.build(iso));
        QVERIFY(fin.wait(20000));
        qputenv("FAKE_MISSES", "0");
        qputenv("FAKE_END", "0");
        QVERIFY(a.play(iso, false));
        settle(g, b);
        QVERIFY(g.error().isEmpty());
    }
    void failedBuildStopsAndShowsTheBuildError() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "5");
        qputenv("FAKE_LIFT_EXIT", "1");
        QVERIFY(a.play(iso, false));
        settle(g, b);
        qunsetenv("FAKE_LIFT_EXIT");
        QCOMPARE(runs(), 1);  // not started again
        QVERIFY(!b.error().isEmpty());
        QVERIFY(a.notice().isEmpty());
    }
    void cancelledBuildStops() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "5");
        qputenv("FAKE_LIFT_SLEEP", "5");  // long enough to cancel in
        QVERIFY(a.play(iso, false));
        QTRY_VERIFY_WITH_TIMEOUT(b.building(), 20000);
        b.cancel();
        qunsetenv("FAKE_LIFT_SLEEP");
        settle(g, b);
        QCOMPARE(runs(), 1);
        QVERIFY(a.notice().isEmpty());
    }
    void onlineGameIsNotRestarted() {
        GameRunner g;
        GameBuilder b;
        AutoRebuild a(&g, &b);
        buildFirst(b);
        qputenv("FAKE_MISSES", "5");
        QVERIFY(a.play(iso, false, {{"server", "h:1"}, {"token", "t"}, {"vaddr", "v"}}));
        settle(g, b);
        QCOMPARE(runs(), 1);
        QVERIFY(g.error().contains("exit code 71"));
        QVERIFY(b.needed());  // the player builds by hand, as before
    }
};

QTEST_GUILESS_MAIN(TstAutoRebuild)
#include "tst_autorebuild.moc"
