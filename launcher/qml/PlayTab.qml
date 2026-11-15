import QtQuick
import QtQuick.Controls
import UC2Launcher

// The Play tab: the game's logo and title, and the button that starts it.
Item {
    id: root
    property string name
    property string logo: ""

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
        AccentButton {
            objectName: "playButton"
            anchors.horizontalCenter: parent.horizontalCenter
            text: game.running ? qsTr("Running…") : qsTr("Play")
            enabled: !game.running
            width: 200
            height: 48
            onClicked: game.play(settings.isoPath, settings.get("display", "mangohud", false))
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Math.min(implicitWidth, root.width - 32)
            visible: text !== ""
            text: game.status
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            color: Theme.textDim
            font.pixelSize: 14
        }
    }
}
