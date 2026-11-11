import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// One rebindable input: click the button, then press a key, a mouse button or
// turn the wheel. Bindings are stored as SDL key names ("W", "Space",
// "Left Shift") or mouse names ("Mouse Left", "Wheel Up") in
// settings["controls.keyboard"][input]; the runtime maps them with SDL.
RowLayout {
    id: row
    property string input          // settings key, e.g. "button_a"
    property string label          // e.g. "A button"
    property string defaultBinding: ""
    property bool listening: false
    property string binding: ""

    Layout.fillWidth: true
    spacing: 12

    function reload() { binding = settings.get("controls.keyboard", input, defaultBinding) }
    Component.onCompleted: reload()
    function store(name) {
        binding = name
        settings.set("controls.keyboard", input, name)
        listening = false
    }

    // Qt key -> SDL key name, for the keys whose names differ.
    function sdlName(event) {
        const k = event.key
        const special = {
            [Qt.Key_Escape]: "Escape", [Qt.Key_Tab]: "Tab", [Qt.Key_Backspace]: "Backspace",
            [Qt.Key_Return]: "Return", [Qt.Key_Enter]: "Keypad Enter", [Qt.Key_Insert]: "Insert",
            [Qt.Key_Delete]: "Delete", [Qt.Key_Home]: "Home", [Qt.Key_End]: "End",
            [Qt.Key_PageUp]: "PageUp", [Qt.Key_PageDown]: "PageDown", [Qt.Key_Left]: "Left",
            [Qt.Key_Right]: "Right", [Qt.Key_Up]: "Up", [Qt.Key_Down]: "Down", [Qt.Key_Space]: "Space",
            [Qt.Key_CapsLock]: "CapsLock", [Qt.Key_Shift]: "Left Shift", [Qt.Key_Control]: "Left Ctrl",
            [Qt.Key_Alt]: "Left Alt", [Qt.Key_Meta]: "Left GUI", [Qt.Key_AltGr]: "Right Alt",
            [Qt.Key_QuoteLeft]: "`", [Qt.Key_Minus]: "-", [Qt.Key_Equal]: "=", [Qt.Key_BracketLeft]: "[",
            [Qt.Key_BracketRight]: "]", [Qt.Key_Backslash]: "\\", [Qt.Key_Semicolon]: ";",
            [Qt.Key_Apostrophe]: "'", [Qt.Key_Comma]: ",", [Qt.Key_Period]: ".", [Qt.Key_Slash]: "/"
        }
        if (special[k] !== undefined) return special[k]
        if (k >= Qt.Key_F1 && k <= Qt.Key_F24) return "F" + (k - Qt.Key_F1 + 1)
        if ((k >= Qt.Key_A && k <= Qt.Key_Z) || (k >= Qt.Key_0 && k <= Qt.Key_9))
            return (event.modifiers & Qt.KeypadModifier ? "Keypad " : "") + String.fromCharCode(k)
        return event.text !== "" ? event.text.toUpperCase() : ""
    }

    Label {
        Layout.fillWidth: true
        text: row.label
        color: Theme.text
        font.pixelSize: 14
    }
    Button {
        id: btn
        Layout.preferredWidth: 300
        text: row.listening ? qsTr("Press a key or mouse button…") : (row.binding !== "" ? row.binding : qsTr("Unbound"))
        palette.button: row.listening ? Theme.accent : "#262c38"
        palette.buttonText: row.listening ? "#101010" : Theme.text
        focusPolicy: Qt.StrongFocus
        onClicked: {
            row.listening = true
            forceActiveFocus()
        }
        onActiveFocusChanged: if (!activeFocus) row.listening = false
        Keys.onPressed: event => {
            if (!row.listening) return
            const name = row.sdlName(event)
            if (name !== "") row.store(name)
            event.accepted = true
        }
        MouseArea {
            anchors.fill: parent
            enabled: row.listening
            acceptedButtons: Qt.AllButtons
            onPressed: mouse => {
                const names = {
                    [Qt.LeftButton]: "Mouse Left", [Qt.RightButton]: "Mouse Right",
                    [Qt.MiddleButton]: "Mouse Middle", [Qt.BackButton]: "Mouse X1", [Qt.ForwardButton]: "Mouse X2"
                }
                if (names[mouse.button] !== undefined) row.store(names[mouse.button])
            }
            onWheel: wheel => row.store(wheel.angleDelta.y > 0 ? "Wheel Up" : "Wheel Down")
        }
    }
    ToolButton {
        text: "✕"
        ToolTip.visible: hovered
        ToolTip.text: qsTr("Unbind")
        onClicked: row.store("")
    }
}
