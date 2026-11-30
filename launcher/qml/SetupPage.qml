import QtQuick
import UC2Launcher
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    property Item blurSource: null
    // Latest identify() result for the chosen (or saved) disc; {} before any.
    property var identity: ({})
    property bool busy: false
    property string chosenPath: ""
    // The saved disc image that is no longer there (moved or renamed).
    property string missingPath: ""
    signal pathChosen(string path)
    signal continueClicked

    readonly property bool hasResult: identity.ok !== undefined
    readonly property bool supported: hasResult && identity.ok === true && identity.supported === true

    Panel {
        anchors.centerIn: parent
        width: Math.min(parent.width - 64, 640)
        height: col.implicitHeight + 64
        blurSource: root.blurSource

        ColumnLayout {
            id: col
            anchors.fill: parent
            anchors.margins: 32
            spacing: 18

            Text {
                text: qsTr("UC2 Native Launcher")
                color: Theme.text
                font.pixelSize: 32
                font.bold: true
            }
            Text {
                Layout.fillWidth: true
                text: root.missingPath !== ""
                      ? qsTr("Your disc image isn't at its saved place any more (moved or renamed?), and no copy turned up nearby. Select it again:")
                      : qsTr("Type or paste the path to your own UC2 disc image, or browse for it. An extracted disc folder works too.")
                color: root.missingPath !== "" ? Theme.bad : Theme.textDim
                font.pixelSize: 16
                wrapMode: Text.WordWrap
            }

            DiscPicker {
                Layout.fillWidth: true
                path: root.chosenPath
                busy: root.busy
                onChosen: p => root.pathChosen(p)
            }

            // Status card
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: status.implicitHeight + 28
                radius: 8
                color: "#40000000"
                border.color: root.supported ? Theme.good : (root.hasResult ? Theme.bad : Theme.panelBorder)
                Behavior on border.color { ColorAnimation { duration: Theme.animMs } }

                ColumnLayout {
                    id: status
                    anchors.fill: parent
                    anchors.margins: 14
                    spacing: 4

                    Text {
                        Layout.fillWidth: true
                        text: root.busy ? qsTr("Checking disc…")
                            : !root.hasResult ? qsTr("No disc selected")
                            : !root.identity.ok ? qsTr("Could not read this disc")
                            : (root.identity.title || qsTr("Unknown title")) + " — "
                              + (root.supported ? qsTr("supported") : qsTr("not supported"))
                        color: root.supported ? Theme.good : (root.hasResult && !root.busy ? Theme.bad : Theme.text)
                        font.pixelSize: 20
                        font.bold: true
                        wrapMode: Text.WordWrap
                    }
                    Text {
                        Layout.fillWidth: true
                        visible: !root.busy && root.hasResult
                        text: root.identity.ok
                            ? qsTr("Title ID %1 · Version %2 · Source %3")
                                  .arg(root.identity.title_id || "?")
                                  .arg(root.identity.profile || qsTr("unknown"))
                                  .arg(root.identity.source || "?")
                            : (root.identity.error || "")
                        color: Theme.textDim
                        font.pixelSize: 13
                        wrapMode: Text.WrapAnywhere
                    }
                    Text {
                        Layout.fillWidth: true
                        visible: root.chosenPath !== ""
                        text: root.chosenPath
                        color: Theme.textDim
                        font.pixelSize: 12
                        elide: Text.ElideMiddle
                    }
                }
            }

            Button {
                id: go
                Layout.alignment: Qt.AlignRight
                text: qsTr("Continue")
                enabled: root.supported && !root.busy
                onClicked: root.continueClicked()
                contentItem: Text {
                    text: go.text
                    color: go.enabled ? "#101010" : Theme.textDim
                    font.pixelSize: 15
                    font.bold: true
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
                background: Rectangle {
                    implicitWidth: 120
                    implicitHeight: 38
                    radius: 6
                    color: go.enabled ? Theme.accent : "#33ffffff"
                }
            }
        }
    }
}
