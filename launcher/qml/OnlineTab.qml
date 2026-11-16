import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// Online play through a UC2 lobby server (spec §7a): connect, browse lobbies,
// create or join one. Starting the match itself needs the playable game.
Item {
    id: root
    property string xbeSha1: ""
    readonly property string build: (xbeSha1 !== "" ? xbeSha1 : "unknown") + ":" + runtimeAbi
    readonly property bool connected: lobby.state === LobbyClient.Connected
    readonly property bool inLobby: lobby.currentLobby.id !== undefined

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 4
        spacing: 10

        // ---- server ------------------------------------------------------------
        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            TextField {
                id: server
                Layout.fillWidth: true
                placeholderText: qsTr("Server address, e.g. 203.0.113.5:39200")
                enabled: lobby.state === LobbyClient.Disconnected
                Component.onCompleted: text = settings.get("online", "server", "")
                onEditingFinished: settings.set("online", "server", text.trim())
            }
            TextField {
                id: playerName
                Layout.preferredWidth: 200
                placeholderText: qsTr("Player name")
                maximumLength: 32
                enabled: lobby.state === LobbyClient.Disconnected
                Component.onCompleted: text = settings.get("online", "name", "")
                onEditingFinished: settings.set("online", "name", text.trim())
            }
            AccentButton {
                text: lobby.state === LobbyClient.Disconnected ? qsTr("Connect")
                      : lobby.state === LobbyClient.Connecting ? qsTr("Connecting…") : qsTr("Disconnect")
                onClicked: {
                    if (lobby.state === LobbyClient.Disconnected) {
                        settings.set("online", "server", server.text.trim())
                        settings.set("online", "name", playerName.text.trim())
                        lobby.connectTo(server.text, playerName.text, root.build)
                    } else {
                        lobby.disconnectFromServer()
                    }
                }
            }
        }
        Label {
            Layout.fillWidth: true
            visible: text !== ""
            text: lobby.error
            color: Theme.bad
            wrapMode: Text.WordWrap
        }
        Label {
            Layout.fillWidth: true
            visible: root.connected && lobby.motd !== ""
            text: lobby.motd
            color: Theme.good
            wrapMode: Text.WordWrap
        }
        Label {
            Layout.fillWidth: true
            text: qsTr("Cheats are switched off in online matches. Everyone in a lobby needs the same game build.")
            color: Theme.textDim
            font.pixelSize: 12
            wrapMode: Text.WordWrap
        }

        // ---- lobby browser -------------------------------------------------------
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.connected && !root.inLobby
            spacing: 8

            RowLayout {
                Layout.fillWidth: true
                Label { text: qsTr("Lobbies"); color: Theme.accent; font.pixelSize: 17; font.bold: true; Layout.fillWidth: true }
                Button { text: qsTr("Refresh"); onClicked: lobby.refresh() }
                AccentButton { text: qsTr("Create lobby…"); onClicked: createDialog.open() }
            }
            Label {
                Layout.fillWidth: true
                visible: lobby.lobbies.length === 0
                text: qsTr("No lobbies yet. Create one and your friends can join it.")
                color: Theme.textDim
            }
            ListView {
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                spacing: 6
                model: lobby.lobbies
                delegate: Rectangle {
                    required property var modelData
                    width: ListView.view.width
                    height: 52
                    radius: 6
                    color: "#26ffffff"
                    RowLayout {
                        anchors.fill: parent
                        anchors.margins: 10
                        spacing: 12
                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2
                            Label {
                                text: (modelData.locked ? "🔒 " : "") + modelData.name
                                color: Theme.text; font.pixelSize: 15; elide: Text.ElideRight; Layout.fillWidth: true
                            }
                            Label {
                                text: qsTr("Host %1 · %2/%3 players").arg(modelData.host).arg(modelData.players).arg(modelData.max_players)
                                      + (modelData.build_ok ? "" : qsTr(" · different game build"))
                                color: modelData.build_ok ? Theme.textDim : Theme.bad
                                font.pixelSize: 12
                            }
                        }
                        Button {
                            text: qsTr("Join")
                            enabled: modelData.build_ok && modelData.players < modelData.max_players
                            onClicked: {
                                if (modelData.locked) {
                                    joinDialog.lobbyId = modelData.id
                                    joinDialog.lobbyName = modelData.name
                                    joinDialog.open()
                                } else {
                                    lobby.joinLobby(modelData.id, "")
                                }
                            }
                        }
                    }
                }
            }
        }

        // ---- current lobby ---------------------------------------------------------
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.connected && root.inLobby
            spacing: 8

            RowLayout {
                Layout.fillWidth: true
                Label {
                    Layout.fillWidth: true
                    text: root.inLobby ? lobby.currentLobby.name : ""
                    color: Theme.accent; font.pixelSize: 17; font.bold: true
                }
                Button { text: qsTr("Leave lobby"); onClicked: lobby.leaveLobby() }
            }
            Repeater {
                model: root.inLobby ? lobby.currentLobby.members : []
                Rectangle {
                    required property var modelData
                    Layout.fillWidth: true
                    implicitHeight: 40
                    radius: 6
                    color: "#26ffffff"
                    Label {
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.leftMargin: 12
                        text: modelData.name + (modelData.host ? qsTr("  (host)") : "") + (modelData.id === lobby.playerId ? qsTr("  (you)") : "")
                        color: Theme.text
                    }
                }
            }
            Label {
                Layout.fillWidth: true
                text: qsTr("Everyone in this lobby: press Play online on the Play tab. In the game, one player chooses Networked Combat, then Host System Link Game; the others choose Join System Link Game and pick that match. Join while the host waits in the pre-match screen.")
                color: Theme.textDim
                wrapMode: Text.WordWrap
            }
            Item { Layout.fillHeight: true }
        }

        Label {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: !root.connected
            text: qsTr("Enter a UC2 lobby server and a player name, then Connect.")
            color: Theme.textDim
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
        }
    }

    Dialog {
        id: createDialog
        anchors.centerIn: parent
        modal: true
        title: qsTr("Create lobby")
        standardButtons: Dialog.Ok | Dialog.Cancel
        ColumnLayout {
            spacing: 8
            TextField { id: lobbyName; Layout.preferredWidth: 320; placeholderText: qsTr("Lobby name"); maximumLength: 40 }
            RowLayout {
                Label { text: qsTr("Players"); color: Theme.text }
                SpinBox { id: maxPlayers; from: 2; to: 16; value: 8 }
            }
            TextField {
                id: lobbyPassword
                Layout.preferredWidth: 320
                placeholderText: qsTr("Password (optional)")
                echoMode: TextInput.Password
                maximumLength: 64
            }
        }
        onAccepted: lobby.createLobby(lobbyName.text !== "" ? lobbyName.text : qsTr("%1's game").arg(playerName.text),
                                      maxPlayers.value, lobbyPassword.text)
    }

    Dialog {
        id: joinDialog
        property int lobbyId: 0
        property string lobbyName: ""
        anchors.centerIn: parent
        modal: true
        title: qsTr("Join “%1”").arg(lobbyName)
        standardButtons: Dialog.Ok | Dialog.Cancel
        TextField {
            id: joinPassword
            width: 320
            placeholderText: qsTr("Password")
            echoMode: TextInput.Password
        }
        onAccepted: {
            lobby.joinLobby(lobbyId, joinPassword.text)
            joinPassword.text = ""
        }
    }
}
