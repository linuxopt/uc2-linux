#include "LobbyClient.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {
constexpr int kMaxLine = 64 * 1024;  // the server's messages are far smaller
}

LobbyClient::LobbyClient(QObject *parent) : QObject(parent) {
    m_ping.setInterval(15000);
    m_poll.setInterval(5000);
    connect(&m_ping, &QTimer::timeout, this, [this] { send({{"op", "ping"}}); });
    connect(&m_poll, &QTimer::timeout, this, [this] {
        if (m_lobby.isEmpty()) refresh();
    });
    connect(&m_sock, &QTcpSocket::connected, this, [this] {
        send({{"op", "hello"}, {"proto", kProtocol}, {"name", m_name}, {"build", m_build}});
    });
    connect(&m_sock, &QTcpSocket::readyRead, this, &LobbyClient::onReadyRead);
    connect(&m_sock, &QTcpSocket::disconnected, this, [this] {
        if (m_state != Disconnected && m_error.isEmpty()) setError(tr("The server closed the connection."));
        setState(Disconnected);
    });
    connect(&m_sock, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        if (m_state == Connecting) setError(tr("Could not connect: %1").arg(m_sock.errorString()));
        setState(Disconnected);
    });
}

bool LobbyClient::parseAddress(const QString &address, QString *host, quint16 *port) {
    const QString a = address.trimmed();
    if (a.isEmpty() || a.contains(' ')) return false;
    *port = 39200;
    QString h = a, portText;
    if (a.startsWith('[')) {  // [IPv6] or [IPv6]:port
        const int close = a.indexOf(']');
        if (close < 0) return false;
        h = a.mid(1, close - 1);
        const QString rest = a.mid(close + 1);
        if (!rest.isEmpty()) {
            if (!rest.startsWith(':')) return false;
            portText = rest.mid(1);
        }
    } else if (a.count(':') == 1) {  // host:port (a bare IPv6 address has several colons)
        const int colon = a.indexOf(':');
        h = a.left(colon);
        portText = a.mid(colon + 1);
    }
    if (!portText.isNull()) {
        bool ok = false;
        const uint p = portText.toUInt(&ok);
        if (!ok || p == 0 || p > 65535) return false;
        *port = quint16(p);
    }
    if (h.isEmpty()) return false;
    *host = h;
    return true;
}

void LobbyClient::connectTo(const QString &address, const QString &name, const QString &build) {
    disconnectFromServer();
    QString host;
    quint16 port;
    if (!parseAddress(address, &host, &port)) {
        setError(tr("Enter the server as address:port, for example 203.0.113.5:39200."));
        return;
    }
    if (name.trimmed().isEmpty()) {
        setError(tr("Enter a player name."));
        return;
    }
    m_name = name.trimmed();
    m_build = build;
    m_host = host;
    setError({});
    setState(Connecting);
    m_sock.connectToHost(host, port);
}

void LobbyClient::disconnectFromServer() {
    m_ping.stop();
    m_poll.stop();
    m_buf.clear();
    if (m_sock.state() != QAbstractSocket::UnconnectedState) {
        m_state = Disconnected;  // a deliberate disconnect is not an error
        m_sock.abort();
    }
    m_lobbies.clear();
    m_lobby.clear();
    m_playerId = 0;
    emit lobbiesChanged();
    emit currentLobbyChanged();
    setState(Disconnected);
}

void LobbyClient::refresh() { send({{"op", "list"}}); }

void LobbyClient::createLobby(const QString &name, int maxPlayers, const QString &password) {
    send({{"op", "create"}, {"name", name.trimmed()}, {"max_players", maxPlayers}, {"password", password}});
}

void LobbyClient::joinLobby(int id, const QString &password) {
    send({{"op", "join"}, {"lobby_id", id}, {"password", password}});
}

void LobbyClient::leaveLobby() { send({{"op", "leave"}}); }

void LobbyClient::send(const QVariantMap &msg) {
    if (m_sock.state() != QAbstractSocket::ConnectedState) return;
    m_sock.write(QJsonDocument(QJsonObject::fromVariantMap(msg)).toJson(QJsonDocument::Compact) + "\n");
}

void LobbyClient::onReadyRead() {
    m_buf += m_sock.readAll();
    for (;;) {
        const int nl = m_buf.indexOf('\n');
        if (nl < 0) break;
        const QByteArray line = m_buf.left(nl);
        m_buf.remove(0, nl + 1);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (doc.isObject()) handle(doc.object().toVariantMap());
    }
    if (m_buf.size() > kMaxLine) {
        setError(tr("The server sent an invalid message."));
        disconnectFromServer();
    }
}

void LobbyClient::handle(const QVariantMap &msg) {
    const QString op = msg.value("op").toString();
    if (op == "welcome") {
        m_playerId = msg.value("player_id").toInt();
        m_motd = msg.value("motd").toString();
        m_token = msg.value("token").toString();
        m_vaddr = msg.value("vaddr").toString();
        m_udpPort = msg.value("udp_port").toInt();
        setState(Connected);
        m_ping.start();
        m_poll.start();
        refresh();
    } else if (op == "lobbies") {
        m_lobbies = msg.value("lobbies").toList();
        emit lobbiesChanged();
    } else if (op == "joined" || op == "lobby_update") {
        m_lobby = msg.value("lobby").toMap();
        setError({});
        emit currentLobbyChanged();
    } else if (op == "left" || op == "lobby_closed") {
        m_lobby.clear();
        emit currentLobbyChanged();
        if (op == "lobby_closed") setError(tr("The lobby closed: %1.").arg(msg.value("reason").toString()));
        refresh();
    } else if (op == "error") {
        setError(msg.value("message").toString());
        if (m_state == Connecting) disconnectFromServer();
    }
}

void LobbyClient::setError(const QString &e) {
    if (e == m_error) return;
    m_error = e;
    emit errorChanged();
}

void LobbyClient::setState(State s) {
    if (s == m_state) {
        emit stateChanged();
        return;
    }
    m_state = s;
    emit stateChanged();
}

QVariantMap LobbyClient::session() const {
    if (m_state != Connected || m_lobby.isEmpty() || m_token.isEmpty() || m_vaddr.isEmpty() || m_udpPort <= 0)
        return {};
    const QString host = m_host.contains(':') ? "[" + m_host + "]" : m_host;  // IPv6 literal
    return {{"server", host + ":" + QString::number(m_udpPort)}, {"token", m_token}, {"vaddr", m_vaddr}};
}
