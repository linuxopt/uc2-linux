import QtQuick
import UC2Launcher
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    property Item blurSource: null
    property string gameTitle: ""
    property string logoSource: ""
    property string xbeSha1: ""
    property string discPath: ""
    property string discNotice: ""
    property string discError: ""
    property bool discBusy: false
    signal discChosen(string path)
    readonly property var tabs: ["Play", "Graphics", "Gameplay", "Controls", "Cheats", "Saves", "Online", "About"]

    Panel {
        anchors.fill: parent
        anchors.margins: 32
        blurSource: root.blurSource

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 16
            spacing: 12

            TabBar {
                id: bar
                Layout.fillWidth: true
                background: Rectangle { color: "transparent" }
                Repeater {
                    model: root.tabs
                    TabButton {
                        id: btn
                        required property string modelData
                        text: modelData
                        width: implicitWidth
                        contentItem: Text {
                            text: btn.text
                            color: btn.checked ? Theme.accent : Theme.textDim
                            font.pixelSize: 16
                            horizontalAlignment: Text.AlignHCenter
                            verticalAlignment: Text.AlignVCenter
                        }
                        background: Rectangle {
                            color: "transparent"
                            Rectangle {
                                anchors.bottom: parent.bottom
                                width: parent.width
                                height: 2
                                color: btn.checked ? Theme.accent : "transparent"
                            }
                        }
                    }
                }
            }

            StackLayout {
                Layout.fillWidth: true
                Layout.fillHeight: true
                currentIndex: bar.currentIndex
                PlayTab {
                    name: root.gameTitle !== "" ? root.gameTitle : qsTr("Play")
                    logo: root.logoSource
                    discPath: root.discPath
                    discNotice: root.discNotice
                    discError: root.discError
                    discBusy: root.discBusy
                    onDiscChosen: path => root.discChosen(path)
                }
                GraphicsTab {}
                Placeholder { name: qsTr("Gameplay") }
                ControlsTab {}
                CheatsTab {}
                SavesTab {}
                OnlineTab { xbeSha1: root.xbeSha1 }
                Placeholder { name: qsTr("About") }
            }
        }
    }
}
