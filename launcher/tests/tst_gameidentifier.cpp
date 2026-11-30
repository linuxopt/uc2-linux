#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "GameIdentifier.h"

class TstGameIdentifier : public QObject {
    Q_OBJECT
    static QVariantMap runIdentify(const QString &path) {
        GameIdentifier id;
        QSignalSpy spy(&id, &GameIdentifier::finished);
        id.identify(path);
        if (!spy.wait(10000)) return {};
        return spy.first().first().toMap();
    }

private slots:
    void init() {
        qputenv("UC2_XRECOMP", FAKE_XRECOMP);
        qunsetenv("FAKE_MODE");
        qunsetenv("FAKE_ARGS_OUT");
    }

    void okResultAndNoShellSplitting() {
        QTemporaryDir dir;
        const QString argsFile = dir.filePath("args.txt");
        qputenv("FAKE_ARGS_OUT", argsFile.toUtf8());
        qputenv("FAKE_MODE", "ok");
        const QString path = "/tmp/a b, (c).iso";
        const QVariantMap r = runIdentify(path);
        QVERIFY(!r.isEmpty());
        QCOMPARE(r["ok"].toBool(), true);
        QCOMPARE(r["title"].toString(), QString("T"));
        QCOMPARE(r["supported"].toBool(), true);
        QCOMPARE(r["title_id"].toString(), QString("4D570021"));

        QFile f(argsFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = f.readAll().split('\n');
        QCOMPARE(lines.value(0), QByteArray("3"));
        QCOMPARE(lines.value(1), QByteArray("identify"));
        QCOMPARE(lines.value(2), QByteArray("--json"));
        QCOMPARE(QString::fromUtf8(lines.value(3)), path);
    }

    void garbageOutputIsError() {
        qputenv("FAKE_MODE", "garbage");
        const QVariantMap r = runIdentify("/x.iso");
        QVERIFY(!r.isEmpty());
        QCOMPARE(r["ok"].toBool(), false);
        QVERIFY(!r["error"].toString().isEmpty());
    }

    void hungProcessIsKilledOnTimeout() {
        qputenv("FAKE_MODE", "hang");
        GameIdentifier id;
        id.setTimeoutMs(300);
        QSignalSpy spy(&id, &GameIdentifier::finished);
        id.identify("/x.iso");
        QVERIFY(spy.wait(10000));
        QCOMPARE(spy.count(), 1);
        const QVariantMap r = spy.first().first().toMap();
        QCOMPARE(r["ok"].toBool(), false);
        QVERIFY(r["error"].toString().contains("Timed out"));
    }

    void missingBinaryIsError() {
        qputenv("UC2_XRECOMP", "/nonexistent/xrecomp");
        const QVariantMap r = runIdentify("/x.iso");
        QVERIFY(!r.isEmpty());
        QCOMPARE(r["ok"].toBool(), false);
        QVERIFY(!r["error"].toString().isEmpty());
    }

    void movedDiscIsFoundByName() {
        QTemporaryDir t;
        const QString name = "Unreal Championship 2 (USA, Europe).iso";
        const QString old = t.filePath("Downloads/" + name);  // where it was saved, gone now
        QDir().mkpath(t.filePath("Downloads"));
        QDir().mkpath(t.filePath("drive/games/uc2"));
        QDir().mkpath(t.filePath("drive/.hidden"));
        QDir().mkpath(t.filePath("drive/a/b/c/d"));
        auto touch = [](const QString &p) { QFile f(p); QVERIFY(f.open(QIODevice::WriteOnly)); };
        touch(t.filePath("drive/games/uc2/" + name));
        const QStringList roots{t.filePath("Downloads"), t.filePath("drive")};
        QCOMPARE(GameIdentifier::findMoved(old, roots), t.filePath("drive/games/uc2/" + name));

        // Not deeper than asked, never in hidden folders, never the old path.
        QVERIFY(GameIdentifier::findMoved(old, roots, 1).isEmpty());
        QFile::remove(t.filePath("drive/games/uc2/" + name));
        touch(t.filePath("drive/.hidden/" + name));
        touch(t.filePath("drive/a/b/c/d/" + name));
        QVERIFY(GameIdentifier::findMoved(old, roots).isEmpty());  // .hidden skipped, d is level 4
        touch(old);
        QVERIFY(GameIdentifier::findMoved(old, {t.filePath("Downloads")}).isEmpty());

        // Typed or pasted paths: URLs, ~/, quotes and spaces.
        const QString home = QDir::homePath();
        QCOMPARE(GameIdentifier::normalizePath("  ~/Games/uc2.iso "), home + "/Games/uc2.iso");
        QCOMPARE(GameIdentifier::normalizePath("'/a b/(c), d.iso'"), QString("/a b/(c), d.iso"));
        QCOMPARE(GameIdentifier::normalizePath("\"/x/y.iso\""), QString("/x/y.iso"));
        QCOMPARE(GameIdentifier::normalizePath("file:///a%20b/c.iso"), QString("/a b/c.iso"));
        QCOMPARE(GameIdentifier::normalizePath("/a//b/../c.iso"), QString("/a/c.iso"));
        QVERIFY(GameIdentifier::normalizePath("   ").isEmpty());

        GameIdentifier id;
        QVERIFY(id.exists(old));
        QVERIFY(!id.exists(t.filePath("nope.iso")));
        QVERIFY(!id.exists(""));
    }
};

QTEST_MAIN(TstGameIdentifier)
#include "tst_gameidentifier.moc"
