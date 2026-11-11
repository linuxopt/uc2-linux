import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// A labelled drop-down bound to settings[section][key]. `options` is a list of
// {text, value}; disabled options are kept but greyed out.
RowLayout {
    id: row
    property string section
    property string key
    property string label
    property string hint: ""
    property var options: []
    property var defaultValue
    property var disabledValues: []
    readonly property var value: options.length && combo.currentIndex >= 0 ? options[combo.currentIndex].value : defaultValue
    signal edited(var value)

    Layout.fillWidth: true
    spacing: 16

    function indexOf(v) {
        for (let i = 0; i < options.length; i++)
            if (options[i].value === v) return i
        return -1
    }
    function reload() {
        let i = indexOf(settings.get(section, key, defaultValue))
        if (i < 0) i = indexOf(defaultValue)
        combo.currentIndex = Math.max(0, i)
    }
    Component.onCompleted: reload()
    onOptionsChanged: reload()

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
    ComboBox {
        id: combo
        Layout.preferredWidth: 340
        model: row.options.map(o => o.text)
        delegate: ItemDelegate {
            required property int index
            required property string modelData
            width: combo.width
            text: modelData
            enabled: row.disabledValues.indexOf(row.options[index].value) < 0
            highlighted: combo.highlightedIndex === index
        }
        onActivated: idx => {
            settings.set(row.section, row.key, row.options[idx].value)
            row.edited(row.options[idx].value)
        }
    }
}
