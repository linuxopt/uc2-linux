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

    void genericValuesRoundTrip() {
        {
            Settings s;
            s.set("graphics", "internal_scale", 4);
            s.set("graphics", "upscaler", QString("fsr1"));
            s.set("graphics", "lod_bias", -0.5);
            s.set("display", "mangohud", true);
            s.set("controls.keyboard", "button_a", QString("Space"));
            s.set("cheats", "list", QStringList{"a", "b"});
            s.setIsoPath("/x/uc2.iso");
        }
        Settings s;
        QCOMPARE(s.get("graphics", "internal_scale").toLongLong(), 4);
        QCOMPARE(s.get("graphics", "upscaler").toString(), QString("fsr1"));
        QCOMPARE(s.get("graphics", "lod_bias").toDouble(), -0.5);
        QCOMPARE(s.get("display", "mangohud").toBool(), true);
        QCOMPARE(s.get("controls.keyboard", "button_a").toString(), QString("Space"));
        QCOMPARE(s.get("cheats", "list").toStringList(), (QStringList{"a", "b"}));
        QCOMPARE(s.isoPath(), QString("/x/uc2.iso"));
        QCOMPARE(s.get("graphics", "missing", 7).toInt(), 7);
        QCOMPARE(s.get("nosection", "x", "d").toString(), QString("d"));
    }

    void wholeNumbersFromQmlStayIntegers() {
        Settings s;
        s.set("display", "fps_limit", 144.0);  // QML passes numbers as doubles
        QFile f(Settings::configPath());
        QVERIFY(f.open(QIODevice::ReadOnly));
        QVERIFY(f.readAll().contains("fps_limit = 144\n"));
    }

    void clearSectionRestoresDefaults() {
        Settings s;
        s.set("controls.keyboard", "button_a", QString("Q"));
        s.clearSection("controls.keyboard");
        QCOMPARE(s.get("controls.keyboard", "button_a", "Space").toString(), QString("Space"));
    }

    void unknownKeysArePreserved() {
        QVERIFY(QDir().mkpath(m_dir.path() + "/uc2-native"));
        QFile f(Settings::configPath());
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("[runtime]\nfuture_option = \"keep me\"\n");
        f.close();
        Settings s;
        s.set("graphics", "aa", QString("smaa"));
        Settings again;
        QCOMPARE(again.get("runtime", "future_option").toString(), QString("keep me"));
    }
};

QTEST_MAIN(TstSettings)
#include "tst_settings.moc"
