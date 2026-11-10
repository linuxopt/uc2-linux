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
};

QTEST_MAIN(TstGameIdentifier)
#include "tst_gameidentifier.moc"
