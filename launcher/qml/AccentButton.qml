import QtQuick
import QtQuick.Controls
import UC2Launcher

// The primary action of a screen: accent background, dark text.
Button {
    id: b
    contentItem: Text {
        text: b.text
        color: b.enabled ? "#101010" : "#80101010"
        font.pixelSize: 14
        font.bold: true
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }
    background: Rectangle {
        implicitWidth: 100
        implicitHeight: 36
        radius: 4
        color: !b.enabled ? "#806c5520" : b.down ? "#c08a18" : b.hovered ? "#f0b030" : Theme.accent
    }
}
