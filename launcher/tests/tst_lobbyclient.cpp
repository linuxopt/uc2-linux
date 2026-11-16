#include <QFile>
#include <QProcess>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include "LobbyClient.h"

// The launcher's lobby client against the real server (server/uc2_lobby_server.py).
class TstLobbyClient : public QObject {
    Q_OBJECT
    QTemporaryDir m_dir;
    QProcess m_server;
    QString m_address;

private slots:
    void initTestCase() {
        const QString py = QStandardPaths::findExecutable("python3");
        if (py.isEmpty()) QSKIP("python3 is not installed");
        const QString ready = m_dir.path() + "/port";
        m_server.start(py, {LOBBY_SERVER, "--host", "127.0.0.1", "--port", "0", "--ready-file", ready,
                            "--log-level", "WARNING", "--motd", "test server"});
        QVERIFY(m_server.waitForStarted());
        QTRY_VERIFY_WITH_TIMEOUT(QFile(ready).size() > 0, 5000);
        QFile f(ready);
        QVERIFY(f.open(QIODevice::ReadOnly));
        m_address = "127.0.0.1:" + QString::fromLatin1(f.readAll()).trimmed();
    }
    void cleanupTestCase() {
        m_server.terminate();
        m_server.waitForFinished(3000);
    }

    void parseAddress() {
        QString h;
        quint16 p = 0;
        QVERIFY(LobbyClient::parseAddress("62.3.24.62:39200", &h, &p));
        QCOMPARE(h, QString("62.3.24.62"));
        QCOMPARE(p, quint16(39200));
        QVERIFY(LobbyClient::parseAddress("lobby.example.org", &h, &p));
        QCOMPARE(p, quint16(39200));  // default port
        QVERIFY(LobbyClient::parseAddress("[2001:db8::1]:40000", &h, &p));
        QCOMPARE(h, QString("2001:db8::1"));
        QCOMPARE(p, quint16(40000));
        QVERIFY(!LobbyClient::parseAddress("", &h, &p));
        QVERIFY(!LobbyClient::parseAddress("host:0", &h, &p));
        QVERIFY(!LobbyClient::parseAddress("host:70000", &h, &p));
        QVERIFY(!LobbyClient::parseAddress("bad host:1", &h, &p));
    }

    void connectCreateJoinLeave() {
        LobbyClient host, guest;
        host.connectTo(m_address, "Host", "abc:3");
        QTRY_COMPARE(host.state(), LobbyClient::Connected);
        QCOMPARE(host.motd(), QString("test server"));
        host.createLobby("My game", 4, "");
        QTRY_VERIFY(!host.currentLobby().isEmpty());
        const int id = host.currentLobby().value("id").toInt();

        guest.connectTo(m_address, "Guest", "abc:3");
        QTRY_COMPARE(guest.state(), LobbyClient::Connected);
        QTRY_VERIFY(!guest.lobbies().isEmpty());
        guest.joinLobby(id, "");
        QTRY_COMPARE(guest.currentLobby().value("members").toList().size(), 2);
        QTRY_COMPARE(host.currentLobby().value("members").toList().size(), 2);  // lobby_update

        // In a lobby, each player has a relay session for the game: the
        // server's UDP port, their own token and virtual address.
        const QVariantMap hs = host.session(), gs = guest.session();
        QVERIFY(hs.value("server").toString().startsWith("127.0.0.1:"));
        QCOMPARE(hs.value("server"), gs.value("server"));
        QCOMPARE(hs.value("token").toString().size(), 16);
        QVERIFY(hs.value("token") != gs.value("token"));
        QVERIFY(hs.value("vaddr").toString().startsWith("10."));
        QVERIFY(hs.value("vaddr") != gs.value("vaddr"));

        host.leaveLobby();  // the host leaving closes the lobby
        QTRY_VERIFY(guest.currentLobby().isEmpty());
        QVERIFY(guest.error().contains("host left"));
        QVERIFY(guest.session().isEmpty());  // no lobby, no session
    }

    void buildMismatchIsReported() {
        LobbyClient host, other;
        host.connectTo(m_address, "Host2", "abc:3");
        QTRY_COMPARE(host.state(), LobbyClient::Connected);
        host.createLobby("Build check", 4, "");
        QTRY_VERIFY(!host.currentLobby().isEmpty());
        other.connectTo(m_address, "Other", "def:3");
        QTRY_COMPARE(other.state(), LobbyClient::Connected);
        other.joinLobby(host.currentLobby().value("id").toInt(), "");
        QTRY_VERIFY(other.error().contains("different game build"));
        QVERIFY(other.currentLobby().isEmpty());
    }

    void unreachableServerIsAnError() {
        LobbyClient c;
        c.connectTo("127.0.0.1:1", "Nobody", "abc:3");
        QTRY_COMPARE(c.state(), LobbyClient::Disconnected);
        QVERIFY(c.error().startsWith("Could not connect"));
    }

    void badInputIsRefusedLocally() {
        LobbyClient c;
        c.connectTo("", "Name", "abc:3");
        QCOMPARE(c.state(), LobbyClient::Disconnected);
        QVERIFY(!c.error().isEmpty());
        c.connectTo(m_address, "   ", "abc:3");
        QCOMPARE(c.state(), LobbyClient::Disconnected);
        QVERIFY(c.error().contains("player name"));
    }
};

QTEST_MAIN(TstLobbyClient)
#include "tst_lobbyclient.moc"
