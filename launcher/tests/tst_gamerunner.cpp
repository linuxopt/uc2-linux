#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "GameRunner.h"

// A stand-in for uc2-run (or mangohud): writes its argv, one per line, to
// $FAKE_ARGS_OUT and exits with $FAKE_EXIT.
static void writeScript(const QString &path) {
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write("#!/bin/sh\n: > \"$FAKE_ARGS_OUT\"\nfor a in \"$0\" \"$@\"; do printf '%s\\n' \"$a\" >> \"$FAKE_ARGS_OUT\"; done\n"
            "exit ${FAKE_EXIT:-0}\n");
    f.close();
    f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

class TstGameRunner : public QObject {
    Q_OBJECT
    QTemporaryDir dir;
    QString iso, data, runtime, args;
    QByteArray oldPath;

    QStringList readArgs() {
        QFile f(args);
        if (!f.open(QIODevice::ReadOnly)) return {};
        QStringList l = QString::fromUtf8(f.readAll()).split('\n');
        if (!l.isEmpty() && l.last().isEmpty()) l.removeLast();
        return l;
    }

private slots:
    void initTestCase() {
        oldPath = qgetenv("PATH");
        iso = dir.filePath("a b, (c).iso");
        data = dir.filePath("data dir");
        runtime = dir.filePath("uc2-run");
        args = dir.filePath("args.txt");
        QVERIFY(QFile(iso).open(QIODevice::WriteOnly));
        QDir().mkpath(data + "/game");
        QVERIFY(QFile(data + "/game/uc2_game.so").open(QIODevice::WriteOnly));
        writeScript(runtime);
    }
    void init() {
        qputenv("PATH", oldPath);
        qputenv("UC2_RUN", runtime.toUtf8());
        qputenv("UC2_DATA_DIR", data.toUtf8());
        qunsetenv("UC2_GAME_LIB");
        qunsetenv("UC2_RUN_LOG");
        qputenv("FAKE_ARGS_OUT", args.toUtf8());
        qunsetenv("FAKE_EXIT");
    }

    void commandPassesPathsWhole() {
        const auto c = GameRunner::command(iso, false);
        QVERIFY2(c.error.isEmpty(), qPrintable(c.error));
        QCOMPARE(c.program, runtime);
        QCOMPARE(c.args, (QStringList{"--iso", iso, "--game", data + "/game/uc2_game.so", "--data-dir", data, "--log",
                                      data + "/logs/last-run.log"}));
    }

    void onlineSessionGoesToTheGame() {
        const QVariantMap online{{"server", "203.0.113.5:39200"}, {"token", "00112233445566ff"}, {"vaddr", "10.0.0.7"}};
        const auto c = GameRunner::command(iso, false, online);
        QVERIFY2(c.error.isEmpty(), qPrintable(c.error));
        QCOMPARE(c.env, (QStringList{"UC2_NET_SERVER=203.0.113.5:39200", "UC2_NET_TOKEN=00112233445566ff",
                                     "UC2_NET_VADDR=10.0.0.7"}));
        QVERIFY(GameRunner::command(iso, false).env.isEmpty());  // offline
    }

    void missingPiecesAreReported() {
        QVERIFY(!GameRunner::command(dir.filePath("nope.iso"), false).error.isEmpty());
        qputenv("UC2_GAME_LIB", dir.filePath("missing.so").toUtf8());
        QVERIFY(GameRunner::command(iso, false).error.contains("recompiled"));
        qunsetenv("UC2_GAME_LIB");
        qputenv("UC2_RUN", dir.filePath("no-runtime").toUtf8());
        QVERIFY(GameRunner::command(iso, false).error.contains("runtime"));
    }

    void mangohudWrapsTheRuntime() {
        QTemporaryDir bin;
        writeScript(bin.filePath("mangohud"));
        qputenv("PATH", (bin.path() + ":" + QString::fromUtf8(oldPath)).toUtf8());
        const auto c = GameRunner::command(iso, true);
        QCOMPARE(c.program, bin.filePath("mangohud"));
        QCOMPARE(c.args.value(0), runtime);
        QCOMPARE(c.args.value(1), QString("--iso"));
    }

    void mangohudMissingRunsPlain() {
        qputenv("PATH", dir.filePath("empty").toUtf8());
        QCOMPARE(GameRunner::command(iso, true).program, runtime);
    }

    void playRunsAndReportsTheEnd() {
        GameRunner g;
        QSignalSpy fin(&g, &GameRunner::finished);
        QVERIFY(g.play(iso, false));
        QVERIFY(g.running());
        QVERIFY(!g.play(iso, false));  // one game at a time
        QVERIFY(fin.wait(10000));
        QVERIFY(!g.running());
        QCOMPARE(fin.first().at(0).toInt(), 0);
        QCOMPARE(fin.first().at(1).toBool(), false);
        QVERIFY(g.status().isEmpty());
        const QStringList a = readArgs();
        QCOMPARE(a.value(2), iso);
        QVERIFY(QFileInfo(data + "/logs").isDir());
    }

    void failureShowsTheLog() {
        qputenv("FAKE_EXIT", "3");
        GameRunner g;
        QSignalSpy fin(&g, &GameRunner::finished);
        QVERIFY(g.play(iso, false));
        QVERIFY(fin.wait(10000));
        QCOMPARE(fin.first().at(0).toInt(), 3);
        QCOMPARE(fin.first().at(1).toBool(), true);
        QVERIFY2(g.error().contains("exit code 3"), qPrintable(g.error()));
        QVERIFY(g.logPath().endsWith("last-run.log"));
        QVERIFY(g.status().isEmpty());
        // The box shows the end of the game's log.
        QFile log(g.logPath());
        QVERIFY(log.open(QIODevice::WriteOnly));
        log.write("boot\nerror: something broke\n");
        log.close();
        QSignalSpy fin2(&g, &GameRunner::finished);
        QVERIFY(g.play(iso, false));
        QVERIFY(g.error().isEmpty());  // a new run clears the old error
        QVERIFY(fin2.wait(10000));
        QCOMPARE(g.errorDetails(), QString("boot\nerror: something broke"));
        g.clearError();
        QVERIFY(g.error().isEmpty() && g.errorDetails().isEmpty());
    }

    void cantStartSaysWhy() {
        GameRunner g;
        QVERIFY(!g.play(dir.filePath("nope.iso"), false));
        QVERIFY(!g.running());
        QVERIFY(!g.error().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TstGameRunner)
#include "tst_gamerunner.moc"
