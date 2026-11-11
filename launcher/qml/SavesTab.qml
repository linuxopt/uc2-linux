import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// The game's saves on the emulated hard disk, with delete and backup.
Item {
    id: root
    property var saves: saveManager.saves()
    function refresh() { saves = saveManager.saves() }
    Connections { target: saveManager; function onChanged() { root.refresh() } }
    onVisibleChanged: if (visible) refresh()

    function sizeText(b) {
        if (b < 1024) return b + " B"
        if (b < 1048576) return (b / 1024).toFixed(1) + " KB"
        return (b / 1048576).toFixed(1) + " MB"
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 4
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Label {
                Layout.fillWidth: true
                text: root.saves.length === 1 ? qsTr("1 save") : qsTr("%1 saves").arg(root.saves.length)
                color: Theme.text
                font.pixelSize: 16
            }
            Button { text: qsTr("Refresh"); onClicked: root.refresh() }
            Button {
                text: qsTr("Back up all")
                enabled: root.saves.length > 0
                onClicked: {
                    const dir = saveManager.backupAll()
                    status.text = dir !== "" ? qsTr("Backed up to %1").arg(dir) : qsTr("Backup failed.")
                    status.color = dir !== "" ? Theme.good : Theme.bad
                }
            }
            Button {
                text: qsTr("Open saves folder")
                onClicked: Qt.openUrlExternally("file://" + saveManager.savesRoot)
            }
        }
        Label { id: status; Layout.fillWidth: true; visible: text !== ""; wrapMode: Text.WordWrap }

        Label {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.saves.length === 0
            text: qsTr("No saves yet. The game's saves will appear here once you have played.")
            color: Theme.textDim
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.WordWrap
        }

        ListView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.saves.length > 0
            clip: true
            spacing: 6
            model: root.saves
            delegate: Rectangle {
                required property var modelData
                width: ListView.view.width
                height: 56
                radius: 6
                color: "#26ffffff"
                RowLayout {
                    anchors.fill: parent
                    anchors.margins: 10
                    spacing: 12
                    ColumnLayout {
                        Layout.fillWidth: true
                        spacing: 2
                        Label { text: modelData.name; color: Theme.text; font.pixelSize: 15; elide: Text.ElideRight; Layout.fillWidth: true }
                        Label {
                            text: new Date(modelData.modified).toLocaleString(Qt.locale(), Locale.ShortFormat) + " · " + root.sizeText(modelData.bytes)
                            color: Theme.textDim
                            font.pixelSize: 12
                        }
                    }
                    Button {
                        text: qsTr("Delete")
                        onClicked: {
                            confirm.target = modelData
                            confirm.open()
                        }
                    }
                }
            }
        }
    }

    Dialog {
        id: confirm
        property var target: null
        anchors.centerIn: parent
        modal: true
        title: qsTr("Delete save?")
        standardButtons: Dialog.Yes | Dialog.Cancel
        Label {
            text: confirm.target ? qsTr("“%1” will be deleted permanently. Use “Back up all” first if you may want it back.").arg(confirm.target.name) : ""
            wrapMode: Text.WordWrap
            width: 360
        }
        onAccepted: {
            const ok = saveManager.remove(target.path)
            status.text = ok ? qsTr("Deleted “%1”.").arg(target.name) : qsTr("Could not delete “%1”.").arg(target.name)
            status.color = ok ? Theme.good : Theme.bad
            root.refresh()
        }
    }
}
