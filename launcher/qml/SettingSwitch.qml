import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// A labelled on/off switch bound to settings[section][key].
RowLayout {
    id: row
    property string section
    property string key
    property string label
    property string hint: ""
    property bool defaultValue: false
    readonly property bool checked: sw.checked

    Layout.fillWidth: true
    spacing: 16

    ColumnLayout {
        Layout.fillWidth: true
        Layout.minimumWidth: 200
        spacing: 2
        Label { text: row.label; color: Theme.text; font.pixelSize: 14; Layout.fillWidth: true; wrapMode: Text.WordWrap }
        Label {
            visible: row.hint !== ""
            text: row.hint
            color: Theme.textDim
            font.pixelSize: 11
            wrapMode: Text.WordWrap
            Layout.fillWidth: true
        }
    }
    Switch {
        id: sw
        Component.onCompleted: checked = settings.get(row.section, row.key, row.defaultValue) === true
        onToggled: settings.set(row.section, row.key, checked)
    }
}
