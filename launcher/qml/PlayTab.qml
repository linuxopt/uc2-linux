import QtQuick
import QtQuick.Controls
import UC2Launcher

// The Play tab: the game's logo and title, and the button that starts it.
// Before the first play (and after an update) the game is built from the
// disc image on this machine; the same button does that.
Item {
    id: root
    property string name
    property string logo: ""
    property string discPath: ""
    property string discNotice: ""
    property string discError: ""
    property bool discBusy: false
    signal discChosen(string path)

    Column {
        anchors.centerIn: parent
        spacing: 12
        Image {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: root.logo !== ""
            source: root.logo
            height: visible ? 260 : 0
            fillMode: Image.PreserveAspectFit
            sourceSize.height: 520
            smooth: true
            mipmap: true
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: root.name
            color: Theme.text
            font.pixelSize: 28
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(implicitWidth, root.width - 32)
            visible: builder.needed && !builder.building
            text: qsTr("The game is built from your disc image on this computer first. It takes a few minutes, once (and again after an update).")
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            color: Theme.textDim
            font.pixelSize: 14
        }
        AccentButton {
            objectName: "playButton"
            anchors.horizontalCenter: parent.horizontalCenter
            visible: !builder.needed && !builder.building
            text: game.running ? qsTr("Running…") : lobby.currentLobby.id !== undefined ? qsTr("Play online") : qsTr("Play")
            enabled: !game.running
            width: 200
            height: 48
            onClicked: game.play(settings.isoPath, settings.get("display", "mangohud", false), lobby.session())
        }
        AccentButton {
            objectName: "buildButton"
            anchors.horizontalCenter: parent.horizontalCenter
            visible: builder.needed && !builder.building
            text: qsTr("Build the game")
            enabled: !game.running
            width: 200
            height: 48
            onClicked: builder.build(settings.isoPath)
        }
        Column {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: builder.building
            spacing: 8
            ProgressBar {
                id: bar
                objectName: "buildProgress"
                anchors.horizontalCenter: parent.horizontalCenter
                width: 320
                value: builder.progress
                background: Rectangle {
                    implicitHeight: 8
                    radius: 4
                    color: Theme.panelBorder
                }
                contentItem: Item {
                    implicitHeight: 8
                    Rectangle {
                        width: bar.visualPosition * parent.width
                        height: parent.height
                        radius: 4
                        color: Theme.accent
                    }
                }
            }
            Button {
                objectName: "cancelBuildButton"
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Cancel")
                onClicked: builder.cancel()
            }
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(implicitWidth, root.width - 32)
            readonly property string message: builder.status !== "" ? builder.status : game.status
            visible: message !== ""
            text: message
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            color: Theme.textDim
            font.pixelSize: 14
        }
    }

    // The disc the game plays from: each player picks their own UC2 disc
    // image (or extracted folder). A new choice is checked before it is used.
    Column {
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 16
        spacing: 6
        Text {
            text: qsTr("Disc image")
            color: Theme.textDim
            font.pixelSize: 13
        }
        DiscPicker {
            width: parent.width
            path: root.discPath
            busy: root.discBusy || game.running || builder.building
            onChosen: p => root.discChosen(p)
        }
        Text {
            width: parent.width
            visible: text !== ""
            text: root.discBusy ? qsTr("Checking disc…") : root.discError !== "" ? root.discError : root.discNotice
            color: root.discError !== "" && !root.discBusy ? Theme.bad : root.discBusy ? Theme.textDim : Theme.good
            font.pixelSize: 13
            wrapMode: Text.Wrap
        }
    }
}
