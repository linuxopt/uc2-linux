#pragma once
#include <QObject>
#include <QTcpSocket>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

// The launcher's connection to a UC2 lobby server (server/PROTOCOL.md, the
// TCP part). While the player is in a lobby, session() is what the game
// needs for the UDP relay (GameRunner hands it over as UC2_NET_*); this
// connection stays open while the game runs, which keeps the session alive.
class LobbyClient : public QObject {
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY stateChanged)
    Q_PROPERTY(QString motd READ motd NOTIFY stateChanged)
    Q_PROPERTY(QString error READ error NOTIFY errorChanged)
    Q_PROPERTY(QVariantList lobbies READ lobbies NOTIFY lobbiesChanged)
    Q_PROPERTY(QVariantMap currentLobby READ currentLobby NOTIFY currentLobbyChanged)
    Q_PROPERTY(int playerId READ playerId NOTIFY stateChanged)
public:
    enum State { Disconnected, Connecting, Connected };
    Q_ENUM(State)

    static constexpr int kProtocol = 1;

    explicit LobbyClient(QObject *parent = nullptr);

    State state() const { return m_state; }
    QString motd() const { return m_motd; }
    QString error() const { return m_error; }
    QVariantList lobbies() const { return m_lobbies; }
    QVariantMap currentLobby() const { return m_lobby; }
    int playerId() const { return m_playerId; }

    // The relay session while in a lobby: {server: "host:udp_port", token,
    // vaddr}; empty otherwise.
    Q_INVOKABLE QVariantMap session() const;

    // "host:port" (port defaults to 39200); `build` identifies the game build
    // ("<xbe sha1>:<runtime ABI>") so only matching players meet.
    Q_INVOKABLE void connectTo(const QString &address, const QString &name, const QString &build);
    Q_INVOKABLE void disconnectFromServer();
    Q_INVOKABLE void refresh();
    Q_INVOKABLE void createLobby(const QString &name, int maxPlayers, const QString &password);
    Q_INVOKABLE void joinLobby(int id, const QString &password);
    Q_INVOKABLE void leaveLobby();

    // Splits "host:port"; false when malformed. Exposed for tests.
    static bool parseAddress(const QString &address, QString *host, quint16 *port);

signals:
    void stateChanged();
    void errorChanged();
    void lobbiesChanged();
    void currentLobbyChanged();

private:
    void send(const QVariantMap &msg);
    void onReadyRead();
    void handle(const QVariantMap &msg);
    void setError(const QString &e);
    void setState(State s);

    QTcpSocket m_sock;
    QTimer m_ping, m_poll;
    QByteArray m_buf;
    State m_state = Disconnected;
    QString m_name, m_build, m_motd, m_error;
    QString m_host, m_token, m_vaddr;  // the server, and this player's relay session
    int m_udpPort = 0;
    QVariantList m_lobbies;
    QVariantMap m_lobby;
    int m_playerId = 0;
};
