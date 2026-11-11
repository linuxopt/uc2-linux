import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// A labelled slider bound to settings[section][key], with the value shown.
RowLayout {
    id: row
    property string section
    property string key
    property string label
    property string hint: ""
    property real from: 0
    property real to: 100
    property real stepSize: 1
    property real defaultValue: 0
    property string suffix: ""
    property int decimals: 0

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
    Slider {
        id: slider
        Layout.preferredWidth: 270
        from: row.from
        to: row.to
        stepSize: row.stepSize
        snapMode: Slider.SnapAlways
        Component.onCompleted: value = Number(settings.get(row.section, row.key, row.defaultValue))
        onMoved: settings.set(row.section, row.key, value)
    }
    Label {
        Layout.preferredWidth: 64
        text: slider.value.toFixed(row.decimals) + row.suffix
        color: Theme.accent
        font.pixelSize: 14
    }
}
