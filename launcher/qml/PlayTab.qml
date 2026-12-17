import QtQuick
import QtQuick.Controls
import UC2Launcher

// The Play tab: the game's logo and title, and the button that starts it.
// Before the first play (and after an update) the game is built from the
// disc image on this machine; the same button does that, with a progress
// panel while it runs. Errors (a failed build, a game that couldn't start
// or stopped with an error) show in a box with the end of the log. A game
// that stops on code the build hadn't found is rebuilt and started again
// (AutoRebuild), the panel saying so.
Item {
    id: root
    property string name
    property string logo: ""
    property string discPath: ""
    property string discNotice: ""
    property string discError: ""
    property bool discBusy: false
    signal discChosen(string path)

    // mm:ss (or h:mm:ss) for elapsed time; "about N s/min" for time left.
    function clockText(s) {
        const h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60, sec = s % 60
        return (h > 0 ? h + ":" + String(m).padStart(2, "0") : m) + ":" + String(sec).padStart(2, "0")
    }
    function timeLeftText(s) {
        if (s < 0) return qsTr("estimating time left…")
        if (s < 60) return qsTr("about %1 s left").arg(Math.max(1, s))
        return qsTr("about %1 min left").arg(Math.round(s / 60))
    }
    readonly property bool hasError: builder.error !== "" || game.error !== ""

    // Everything above the disc picker, centred in the space it leaves.
    Item {
        id: stageArea
        anchors.top: parent.top
        anchors.bottom: discArea.top
        anchors.bottomMargin: 8
        anchors.left: parent.left
        anchors.right: parent.right
        Column {
            anchors.centerIn: parent
            spacing: 12
            Image {
                anchors.horizontalCenter: parent.horizontalCenter
                // Smaller while a progress panel or an error box needs the room,
                // gone while the error's details are open.
                visible: root.logo !== "" && !(errorBox.visible && errorBox.expanded)
                source: root.logo
                height: visible ? (root.hasError || builder.building ? 160 : 260) : 0
                fillMode: Image.PreserveAspectFit
                sourceSize.height: 520
                smooth: true
                mipmap: true
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: root.name
                color: Theme.text
                font.pixelSize: 28
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(implicitWidth, root.width - 32)
                visible: builder.needed && !builder.building
                text: qsTr("The game is built from your disc image on this computer first. It takes a few minutes, once (and again after an update).")
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                color: Theme.textDim
                font.pixelSize: 14
            }
            AccentButton {
                objectName: "playButton"
                anchors.horizontalCenter: parent.horizontalCenter
                visible: !builder.needed && !builder.building
                text: game.running ? qsTr("Running…") : lobby.currentLobby.id !== undefined ? qsTr("Play online") : qsTr("Play")
                enabled: !game.running
                width: 200
                height: 48
                onClicked: autoRebuild.play(settings.isoPath, settings.get("display", "mangohud", false), lobby.session())
            }
            AccentButton {
                objectName: "buildButton"
                anchors.horizontalCenter: parent.horizontalCenter
                visible: builder.needed && !builder.building
                text: qsTr("Build the game")
                enabled: !game.running
                width: 200
                height: 48
                onClicked: builder.build(settings.isoPath)
            }
            // Building: which step, how far, how long.
            Rectangle {
                objectName: "buildPanel"
                anchors.horizontalCenter: parent.horizontalCenter
                visible: builder.building
                width: Math.min(480, root.width - 32)
                implicitHeight: progressColumn.implicitHeight + 28
                radius: Theme.radius
                color: Theme.panel
                border.color: Theme.panelBorder
                Column {
                    id: progressColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: 14
                    spacing: 8
                    // Why, when the launcher started this build itself.
                    Text {
                        objectName: "buildNotice"
                        width: parent.width
                        visible: text !== ""
                        text: autoRebuild.notice
                        color: Theme.text
                        font.pixelSize: 13
                        wrapMode: Text.Wrap
                    }
                    Item {
                        width: parent.width
                        height: stepText.implicitHeight
                        Text {
                            id: stepText
                            objectName: "buildStep"
                            anchors.left: parent.left
                            anchors.right: percentText.left
                            anchors.rightMargin: 8
                            text: qsTr("Step %1 of %2 · %3").arg(Math.max(1, builder.stage)).arg(builder.stageCount)
                                  .arg(builder.stage === 1 ? qsTr("Recompiling the disc's program")
                                       : builder.stage === 2 ? qsTr("Compiling the game")
                                       : qsTr("Linking the game"))
                            color: Theme.text
                            font.pixelSize: 14
                            elide: Text.ElideRight
                        }
                        Text {
                            id: percentText
                            objectName: "buildPercent"
                            anchors.right: parent.right
                            text: Math.floor(builder.progress * 100) + "%"
                            color: Theme.accent
                            font.pixelSize: 14
                            font.bold: true
                        }
                    }
                    ProgressBar {
                        id: bar
                        objectName: "buildProgress"
                        width: parent.width
                        value: builder.progress
                        background: Rectangle {
                            implicitHeight: 10
                            radius: 5
                            color: Theme.panelBorder
                        }
                        contentItem: Item {
                            implicitHeight: 10
                            Rectangle {
                                width: bar.visualPosition * parent.width
                                height: parent.height
                                radius: 5
                                color: Theme.accent
                                Behavior on width { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
                            }
                        }
                    }
                    // The three steps, the current one lit.
                    Row {
                        spacing: 6
                        Repeater {
                            model: [qsTr("Recompile"), qsTr("Compile"), qsTr("Link")]
                            delegate: Text {
                                required property int index
                                required property string modelData
                                text: (index + 1 < builder.stage ? "✓ " : "") + modelData + (index < 2 ? "  ›" : "")
                                color: index + 1 === builder.stage ? Theme.accent
                                     : index + 1 < builder.stage ? Theme.good : Theme.textDim
                                font.pixelSize: 12
                            }
                        }
                    }
                    Text {
                        objectName: "buildDetail"
                        width: parent.width
                        text: builder.detail
                        color: Theme.textDim
                        font.pixelSize: 12
                        wrapMode: Text.Wrap
                    }
                    Item {
                        width: parent.width
                        height: cancelButton.implicitHeight
                        Text {
                            objectName: "buildTime"
                            anchors.verticalCenter: parent.verticalCenter
                            text: qsTr("Elapsed %1 · %2").arg(root.clockText(builder.elapsed)).arg(root.timeLeftText(builder.remaining))
                            color: Theme.textDim
                            font.pixelSize: 12
                        }
                        Button {
                            id: cancelButton
                            objectName: "cancelBuildButton"
                            anchors.right: parent.right
                            text: qsTr("Cancel")
                            onClicked: builder.cancel()
                        }
                    }
                }
            }
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(implicitWidth, root.width - 32)
                readonly property string message: builder.building ? "" : builder.status !== "" ? builder.status : game.status
                visible: message !== ""
                text: message
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                color: Theme.textDim
                font.pixelSize: 14
            }
            // What went wrong, building or playing (the latest of the two).
            ErrorBox {
                id: errorBox
                objectName: "errorBox"
                anchors.horizontalCenter: parent.horizontalCenter
                width: Math.min(560, root.width - 32)
                visible: root.hasError && !builder.building
                readonly property bool fromBuild: builder.error !== ""
                title: fromBuild ? qsTr("Building the game didn't finish") : qsTr("The game ran into a problem")
                message: fromBuild ? builder.error : game.error
                details: fromBuild ? builder.errorDetails : game.errorDetails
                logPath: fromBuild ? (builder.errorDetails !== "" ? builder.logPath : "") : game.logPath
                onDismissed: fromBuild ? builder.clearError() : game.clearError()
            }
        }
    }

    // The disc the game plays from: each player picks their own UC2 disc
    // image (or extracted folder). A new choice is checked before it is used.
    Column {
        id: discArea
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: 16
        spacing: 6
        Text {
            text: qsTr("Disc image")
            color: Theme.textDim
            font.pixelSize: 13
        }
        DiscPicker {
            width: parent.width
            path: root.discPath
            busy: root.discBusy || game.running || builder.building
            onChosen: p => root.discChosen(p)
        }
        Text {
            width: parent.width
            visible: text !== ""
            text: root.discBusy ? qsTr("Checking disc…") : root.discError !== "" ? root.discError : root.discNotice
            color: root.discError !== "" && !root.discBusy ? Theme.bad : root.discBusy ? Theme.textDim : Theme.good
            font.pixelSize: 13
            wrapMode: Text.Wrap
        }
    }
}
