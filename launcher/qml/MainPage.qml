import QtQuick
import UC2Launcher
import QtQuick.Controls
import QtQuick.Layouts

Item {
    id: root
    property Item blurSource: null
    property string gameTitle: ""
    property string logoSource: ""
    readonly property var tabs: ["Play", "Graphics", "Gameplay", "Controls", "Cheats", "Saves", "About"]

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
                Repeater {
                    model: root.tabs
                    Placeholder {
                        required property string modelData
                        required property int index
                        name: index === 0 && root.gameTitle !== "" ? root.gameTitle : modelData
                        logo: index === 0 ? root.logoSource : ""
                        subtitle: index === 0
                                  ? qsTr("Disc recognised and saved.\nThe game can't be played yet: the native runtime is still being built.")
                                  : qsTr("Coming soon")
                    }
                }
            }
        }
    }
}
