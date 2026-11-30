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
    // The saved disc image is gone and no copy was found: setup says so.
    property string missingPath: ""
    // A found copy of a moved disc image is saved once it checks out.
    property bool acceptIfSupported: false
    // The Play tab's disc picker: a candidate being checked, and what the
    // last check said. A candidate replaces the saved disc only once it is a
    // supported UC2 disc; until then the game keeps the one it has.
    property bool checkingCandidate: false
    property string discNotice: ""
    property string discError: ""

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
            if (win.checkingCandidate) {
                win.checkingCandidate = false
                if (result.ok === true && result.supported === true) {
                    win.identity = result
                    settings.isoPath = win.pendingPath
                    win.discNotice = qsTr("Now playing from %1").arg(win.pendingPath)
                } else {
                    win.discError = (result.ok === true
                        ? qsTr("%1 is not a supported UC2 disc (%2).").arg(win.pendingPath).arg(result.title || qsTr("unknown title"))
                        : qsTr("Could not read %1: %2").arg(win.pendingPath).arg(result.error || qsTr("unknown error")))
                        + " " + qsTr("Still using the previous disc.")
                    win.pendingPath = settings.isoPath
                }
                return
            }
            win.identity = result
            if (win.acceptIfSupported) {
                win.acceptIfSupported = false
                if (result.ok === true && result.supported === true) {
                    settings.isoPath = win.pendingPath
                    win.discNotice = qsTr("Your disc image had moved; found it at %1").arg(win.pendingPath)
                    win.missingPath = ""
                }
            }
        }
    }

    function identify(path) {
        pendingPath = path
        busy = true
        identity = ({})
        identifier.identify(path)
    }

    // The saved disc image moved: look for it by name in the likely places
    // (GameIdentifier::findMoved) before asking for it again.
    function checkSavedDisc() {
        const saved = settings.isoPath
        if (saved === "") return
        if (identifier.exists(saved)) {
            identify(saved)
            return
        }
        const found = identifier.findMoved(saved)
        if (found !== "") {
            acceptIfSupported = true
            identify(found)
        } else {
            missingPath = saved
            identify(saved)
        }
    }

    // A disc chosen on the Play tab (DiscPicker): checked before it is used.
    function tryDisc(path) {
        if (path === settings.isoPath) return
        discNotice = ""
        discError = ""
        checkingCandidate = true
        pendingPath = path
        busy = true
        identifier.identify(path)
    }

    Component.onCompleted: checkSavedDisc()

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
            missingPath: win.missingPath
            onPathChosen: path => { win.missingPath = ""; win.identify(path) }
            onContinueClicked: {
                settings.isoPath = win.pendingPath
                win.discNotice = ""
            }
        }
    }
    Component {
        id: mainPage
        MainPage {
            blurSource: backdrop
            gameTitle: win.identity.title || ""
            logoSource: artLogo
            xbeSha1: win.identity.xbe_sha1 || ""
            discPath: settings.isoPath
            discNotice: win.discNotice
            discError: win.discError
            discBusy: win.checkingCandidate
            onDiscChosen: path => win.tryDisc(path)
        }
    }
}
