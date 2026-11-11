import QtQuick
import UC2Launcher

Item {
    property string name
    property string logo: ""
    property string subtitle: qsTr("Coming soon")
    Column {
        anchors.centerIn: parent
        spacing: 8
        Image {
            anchors.horizontalCenter: parent.horizontalCenter
            visible: logo !== ""
            source: logo
            height: visible ? 260 : 0
            fillMode: Image.PreserveAspectFit
            sourceSize.height: 520
            smooth: true
            mipmap: true
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: name
            color: Theme.text
            font.pixelSize: 28
        }
        Text {
            anchors.horizontalCenter: parent.horizontalCenter
            text: subtitle
            horizontalAlignment: Text.AlignHCenter
            color: Theme.textDim
            font.pixelSize: 14
        }
    }
}
