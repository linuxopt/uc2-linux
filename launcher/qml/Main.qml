import QtQuick
import UC2Launcher
import QtQuick.Controls

ApplicationWindow {
    id: win
    width: 1100
    height: 720
    minimumWidth: 800
    minimumHeight: 560
    visible: true
    title: "UC2 Native Launcher"
    color: Theme.background

    // Dark palette for the Basic-style controls.
    palette.window: Theme.background
    palette.windowText: Theme.text
    palette.base: "#1b2029"
    palette.alternateBase: "#222833"
    palette.text: Theme.text
    palette.button: "#262c38"
    palette.buttonText: Theme.text
    palette.highlight: Theme.accent
    palette.highlightedText: "#101010"
    palette.placeholderText: Theme.textDim
    palette.mid: "#3a4150"
    palette.dark: "#11141a"
    palette.light: "#3a4150"
    palette.midlight: "#2f3542"
    palette.shadow: "#000000"
    palette.toolTipBase: "#262c38"
    palette.toolTipText: Theme.text

    // Result of the latest identification; {} until one completes.
    property var identity: ({})
    property bool busy: false
    property string pendingPath: settings.isoPath

    readonly property bool ready: settings.isoPath !== "" && identity.ok === true && identity.supported === true

    // The launcher steps aside while the game runs and comes back when it ends.
    Connections {
        target: game
        function onRunningChanged() {
            if (game.running) win.hide()
            else {
                win.show(); win.raise(); win.requestActivate()
                builder.refresh()  // the game may have recorded new entry points
            }
        }
    }

    Connections {
        target: identifier
        function onFinished(result) {
            win.busy = false
            win.identity = result
        }
    }

    function identify(path) {
        pendingPath = path
        busy = true
        identity = ({})
        identifier.identify(path)
    }

    Component.onCompleted: if (settings.isoPath !== "") identify(settings.isoPath)

    Image {
        id: backdrop
        anchors.fill: parent
        source: "qrc:/qt/qml/UC2Launcher/assets/background-default.svg"
        fillMode: Image.PreserveAspectCrop
        sourceSize.width: 1920
        sourceSize.height: 1080
    }

    Loader {
        anchors.fill: parent
        sourceComponent: win.ready ? mainPage : setupPage
    }

    Component {
        id: setupPage
        SetupPage {
            blurSource: backdrop
            identity: win.identity
            busy: win.busy
            chosenPath: win.pendingPath
            onPathChosen: path => win.identify(path)
            onContinueClicked: settings.isoPath = win.pendingPath
        }
    }
    Component {
        id: mainPage
        MainPage {
            blurSource: backdrop
            gameTitle: win.identity.title || ""
            logoSource: artLogo
            xbeSha1: win.identity.xbe_sha1 || ""
        }
    }
}
