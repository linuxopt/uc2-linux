import QtQuick
import UC2Launcher

Item {
    property string name
    Column {
        anchors.centerIn: parent
        spacing: 8
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: name
            color: Theme.text
            font.pixelSize: 28
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: qsTr("Coming soon")
            color: Theme.textDim
            font.pixelSize: 14
        }
    }
}
