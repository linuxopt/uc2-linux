import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

ColumnLayout {
    property string text
    Layout.fillWidth: true
    Layout.topMargin: 12
    spacing: 4
    Label { text: parent.text; color: Theme.accent; font.pixelSize: 17; font.bold: true }
    Rectangle { Layout.fillWidth: true; height: 1; color: Theme.panelBorder }
}
