#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "SaveManager.h"

class TstSaveManager : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

    QString root() const { return m_dir.path() + "/uc2-native/saves/E/UDATA/4d570021"; }
    void makeSave(const QString &id, const QByteArray &meta, int bytes) {
        QVERIFY(QDir().mkpath(root() + "/" + id));
        if (!meta.isEmpty()) {
            QFile m(root() + "/" + id + "/SaveMeta.xbx");
            QVERIFY(m.open(QIODevice::WriteOnly));
            m.write(meta);
        }
        QFile d(root() + "/" + id + "/data.bin");
        QVERIFY(d.open(QIODevice::WriteOnly));
        d.write(QByteArray(bytes, 'x'));
    }
    static QByteArray utf16(const QString &s) {
        QByteArray b("\xFF\xFE", 2);
        for (QChar c : s) {
            b.append(char(c.unicode() & 0xFF));
            b.append(char(c.unicode() >> 8));
        }
        return b;
    }

private slots:
    void init() {
        QDir(m_dir.path()).removeRecursively();
        QDir().mkpath(m_dir.path());
        qputenv("XDG_DATA_HOME", m_dir.path().toUtf8());
    }

    void emptyWhenNoSaves() {
        SaveManager s;
        QCOMPARE(s.saves().size(), 0);
    }

    void listsSavesWithMetaNames() {
        makeSave("AB12CD34EF56", utf16("Name=Ladder (Raptor)\r\n"), 100);
        makeSave("0123456789AB", QByteArray(), 20);
        SaveManager s;
        const QVariantList list = s.saves();
        QCOMPARE(list.size(), 2);
        QStringList names;
        for (const QVariant &v : list) names << v.toMap()["name"].toString();
        QVERIFY(names.contains("Ladder (Raptor)"));
        QVERIFY(names.contains("0123456789AB"));  // no SaveMeta.xbx: the directory name
    }

    void deleteRemovesOnlyThatSave() {
        makeSave("AAAA", utf16("Name=One\r\n"), 10);
        makeSave("BBBB", utf16("Name=Two\r\n"), 10);
        SaveManager s;
        QVERIFY(s.remove(root() + "/AAAA"));
        QVERIFY(!QDir(root() + "/AAAA").exists());
        QVERIFY(QDir(root() + "/BBBB").exists());
    }

    void deleteRefusesPathsOutsideTheSaves() {
        makeSave("AAAA", utf16("Name=One\r\n"), 10);
        SaveManager s;
        QVERIFY(!s.remove(root()));                         // the root itself
        QVERIFY(!s.remove(m_dir.path()));                   // above it
        QVERIFY(!s.remove(root() + "/AAAA/../../.."));      // escaping with ..
        QVERIFY(!s.remove(root() + "/AAAA/data.bin"));      // a file
        QVERIFY(!s.remove(root() + "/missing"));
        QVERIFY(QDir(root() + "/AAAA").exists());
    }

    void backupCopiesEverything() {
        makeSave("AAAA", utf16("Name=One\r\n"), 10);
        SaveManager s;
        const QString dst = s.backupAll();
        QVERIFY(!dst.isEmpty());
        QVERIFY(QFile::exists(dst + "/AAAA/data.bin"));
        QVERIFY(QFile::exists(dst + "/AAAA/SaveMeta.xbx"));
    }
};

QTEST_MAIN(TstSaveManager)
#include "tst_savemanager.moc"
