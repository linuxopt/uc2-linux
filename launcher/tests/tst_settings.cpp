#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QtTest>

#include "Settings.h"

class TstSettings : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;

private slots:
    void init() {
        QDir(m_dir.path()).removeRecursively();
        qputenv("XDG_CONFIG_HOME", m_dir.path().toUtf8());
    }

    void pathHonorsXdg() {
        QCOMPARE(Settings::configPath(), m_dir.path() + "/uc2-native/settings.toml");
    }

    void missingFileIsEmpty() {
        Settings s;
        QCOMPARE(s.isoPath(), QString());
    }

    void roundTripCreatesParentDirs() {
        const QString p = "/games/UC2 (USA, Europe), disc \"1\"\\x.iso";
        {
            Settings s;
            s.setIsoPath(p);
        }
        QVERIFY(QFile::exists(Settings::configPath()));
        Settings again;
        QCOMPARE(again.isoPath(), p);
    }

    void malformedFileIsEmpty() {
        QVERIFY(QDir().mkpath(m_dir.path() + "/uc2-native"));
        QFile f(Settings::configPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[game\niso_path = = \"\n");
        f.close();
        Settings s;
        QCOMPARE(s.isoPath(), QString());
    }

    void wrongTypeIsEmpty() {
        QVERIFY(QDir().mkpath(m_dir.path() + "/uc2-native"));
        QFile f(Settings::configPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("game = 3\n");
        f.close();
        Settings s;
        QCOMPARE(s.isoPath(), QString());
    }
};

QTEST_MAIN(TstSettings)
#include "tst_settings.moc"
