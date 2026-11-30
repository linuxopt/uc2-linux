import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// Input devices, keyboard and mouse bindings, mouse and controller tuning
// (spec §6). Every Xbox controller input can be bound to a key, a mouse
// button or the wheel; the mouse itself always aims (raw, 1:1), like the
// right stick.
ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth

    // Xbox controller inputs with PC-style defaults.
    readonly property var inputs: [
        {key: "move_forward", label: qsTr("Move forward (left stick up)"), def: "W"},
        {key: "move_back", label: qsTr("Move back (left stick down)"), def: "S"},
        {key: "move_left", label: qsTr("Strafe left (left stick left)"), def: "A"},
        {key: "move_right", label: qsTr("Strafe right (left stick right)"), def: "D"},
        {key: "trigger_right", label: qsTr("Right trigger"), def: "Mouse Left"},
        {key: "trigger_left", label: qsTr("Left trigger"), def: "Mouse Right"},
        {key: "button_a", label: qsTr("A button"), def: "Space"},
        {key: "button_b", label: qsTr("B button"), def: "Left Ctrl"},
        {key: "button_x", label: qsTr("X button"), def: "E"},
        {key: "button_y", label: qsTr("Y button"), def: "Q"},
        {key: "button_black", label: qsTr("Black button"), def: "R"},
        {key: "button_white", label: qsTr("White button"), def: "F"},
        {key: "stick_left_click", label: qsTr("Left stick click"), def: "Left Shift"},
        {key: "stick_right_click", label: qsTr("Right stick click"), def: "Mouse Middle"},
        {key: "dpad_up", label: qsTr("D-pad up"), def: "1"},
        {key: "dpad_down", label: qsTr("D-pad down"), def: "2"},
        {key: "dpad_left", label: qsTr("D-pad left"), def: "3"},
        {key: "dpad_right", label: qsTr("D-pad right"), def: "4"},
        {key: "start", label: qsTr("Start"), def: "Escape"},
        {key: "back", label: qsTr("Back"), def: "Tab"},
        {key: "weapon_next", label: qsTr("Next weapon"), def: "Wheel Up"},
        {key: "weapon_prev", label: qsTr("Previous weapon"), def: "Wheel Down"}
    ]

    ColumnLayout {
        width: root.availableWidth - 24
        spacing: 10

        SectionTitle { text: qsTr("Player 1") }
        SettingCombo {
            section: "controls"; key: "player1_device"; label: qsTr("Device")
            hint: qsTr("With Controller 1, the keyboard and mouse also control player 1. Split-screen players 2-4 always use controllers.")
            defaultValue: "controller1"
            options: [
                {text: qsTr("Controller 1"), value: "controller1"},
                {text: qsTr("Keyboard and mouse"), value: "keyboard_mouse"}
            ]
        }

        SectionTitle { text: qsTr("Mouse") }
        SettingSlider {
            section: "controls"; key: "sensitivity_x"; label: qsTr("Horizontal sensitivity")
            hint: qsTr("Degrees turned per 100 counts of raw mouse movement.")
            from: 0.5; to: 40; stepSize: 0.5; defaultValue: 8; decimals: 1
        }
        SettingSlider {
            section: "controls"; key: "sensitivity_y"; label: qsTr("Vertical sensitivity")
            from: 0.5; to: 40; stepSize: 0.5; defaultValue: 8; decimals: 1
        }
        SettingSlider {
            section: "controls"; key: "sensitivity_melee"; label: qsTr("Melee sensitivity")
            hint: qsTr("Multiplier while in third-person melee.")
            from: 25; to: 200; defaultValue: 100; suffix: "%"
        }
        SettingSwitch { section: "controls"; key: "invert_y"; label: qsTr("Invert vertical look") }
        SettingSwitch {
            section: "controls"; key: "mouse_smoothing"; label: qsTr("Mouse smoothing")
            hint: qsTr("Off gives raw 1:1 aim.")
        }

        SectionTitle { text: qsTr("Keyboard and mouse bindings") }
        Label {
            Layout.fillWidth: true
            text: qsTr("Click a binding, then press a key, click a mouse button or turn the wheel. The mouse always aims.")
            color: Theme.textDim
            wrapMode: Text.WordWrap
        }
        Repeater {
            id: bindings
            model: root.inputs
            KeyBinding {
                required property var modelData
                input: modelData.key
                label: modelData.label
                defaultBinding: modelData.def
            }
        }
        Button {
            text: qsTr("Restore default bindings")
            onClicked: {
                settings.clearSection("controls.keyboard")
                for (let i = 0; i < bindings.count; i++) bindings.itemAt(i).reload()
            }
        }

        SectionTitle { text: qsTr("Controller") }
        SettingSlider {
            section: "controls"; key: "deadzone_left"; label: qsTr("Left stick dead zone")
            from: 0; to: 50; defaultValue: 15; suffix: "%"
        }
        SettingSlider {
            section: "controls"; key: "deadzone_right"; label: qsTr("Right stick dead zone")
            from: 0; to: 50; defaultValue: 15; suffix: "%"
        }
        SettingCombo {
            section: "controls"; key: "response_curve"; label: qsTr("Stick response curve")
            defaultValue: "original"
            options: [
                {text: qsTr("Original"), value: "original"}, {text: qsTr("Smooth (finer near the centre)"), value: "smooth"},
                {text: qsTr("Exponential (finest near the centre)"), value: "exponential"}
            ]
        }
        SettingSwitch { section: "controls"; key: "vibration"; label: qsTr("Vibration"); defaultValue: true }
        Item { Layout.preferredHeight: 16 }
    }
}
