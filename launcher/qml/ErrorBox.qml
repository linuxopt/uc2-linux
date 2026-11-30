import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// An error on the Play tab: what went wrong in one sentence, the end of the
// log it came from (shown on request, selectable), and buttons to open the
// whole log, copy the details for a bug report, or dismiss the box.
Rectangle {
    id: root
    property string title
    property string message
    property string details
    property string logPath
    signal dismissed()

    property bool expanded: false
    implicitHeight: content.implicitHeight + 28
    radius: Theme.radius
    color: "#33e5604f"           // Theme.bad, faint
    border.color: Theme.bad
    border.width: 1

    // QML has no clipboard API; a hidden text editor copies for us.
    TextEdit { id: clip; visible: false }

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 14
        spacing: 8

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Rectangle {
                Layout.alignment: Qt.AlignTop
                width: 22; height: 22; radius: 11
                color: Theme.bad
                Text {
                    anchors.centerIn: parent
                    text: "!"
                    color: Theme.background
                    font.pixelSize: 15
                    font.bold: true
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Text {
                    objectName: "errorTitle"
                    Layout.fillWidth: true
                    text: root.title
                    color: Theme.text
                    font.pixelSize: 15
                    font.bold: true
                    wrapMode: Text.Wrap
                }
                Text {
                    objectName: "errorMessage"
                    Layout.fillWidth: true
                    text: root.message
                    color: Theme.text
                    font.pixelSize: 13
                    wrapMode: Text.Wrap
                }
            }
            ToolButton {
                Layout.alignment: Qt.AlignTop
                text: "✕"
                onClicked: root.dismissed()
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Dismiss")
            }
        }

        // The end of the log.
        ScrollView {
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(log.implicitHeight + 12, 140)
            visible: root.expanded && root.details !== ""
            clip: true
            background: Rectangle { color: "#66000000"; radius: 6 }
            TextArea {
                id: log
                objectName: "errorDetails"
                text: root.details
                readOnly: true
                selectByMouse: true
                wrapMode: TextEdit.WrapAnywhere
                color: Theme.textDim
                font.family: "monospace"
                font.pixelSize: 11
                background: null
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 8
            Button {
                visible: root.details !== ""
                text: root.expanded ? qsTr("Hide details") : qsTr("Show details")
                onClicked: root.expanded = !root.expanded
            }
            Button {
                visible: root.logPath !== ""
                text: qsTr("Open log")
                onClicked: Qt.openUrlExternally("file://" + encodeURI(root.logPath))
            }
            Button {
                id: copyButton
                property bool copied: false
                text: copied ? qsTr("Copied") : qsTr("Copy details")
                onClicked: {
                    clip.text = root.title + "\n" + root.message
                        + (root.logPath !== "" ? "\nLog: " + root.logPath : "")
                        + (root.details !== "" ? "\n\n" + root.details : "")
                    clip.selectAll()
                    clip.copy()
                    copied = true
                    copiedTimer.restart()
                }
                Timer { id: copiedTimer; interval: 2000; onTriggered: copyButton.copied = false }
            }
            Item { Layout.fillWidth: true }
        }
        Text {
            Layout.fillWidth: true
            visible: root.logPath !== ""
            text: qsTr("Log: %1").arg(root.logPath)
            color: Theme.textDim
            font.pixelSize: 11
            elide: Text.ElideMiddle
        }
    }
}
