import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// Gameplay options the launcher applies (the runtime reads them when the
// game starts). The game's own Options and Customize menus keep the rest:
// difficulty, crosshair, invert look, match rules, mutators.
ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth

    ColumnLayout {
        width: root.availableWidth - 24
        spacing: 10

        SectionTitle { text: qsTr("Language") }
        SettingCombo {
            section: "game"; key: "language"; label: qsTr("Game language")
            hint: qsTr("The game's menus, text and voices, as the console's language setting chose them. Every language here is on the disc. Applies the next time the game starts.")
            defaultValue: "en"
            options: [
                {text: qsTr("English"), value: "en"}, {text: qsTr("Français"), value: "fr"},
                {text: qsTr("Deutsch"), value: "de"}, {text: qsTr("Español"), value: "es"},
                {text: qsTr("Italiano"), value: "it"}
            ]
        }

        SectionTitle { text: qsTr("View") }
        SettingSlider {
            section: "fov"; key: "horizontal"; label: qsTr("Field of view")
            hint: qsTr("Horizontal, at 4:3; 90° is the game's own. Wider screens see more at the sides on top of this. The sniper scope and other zoomed views keep theirs.")
            from: 60; to: 130; defaultValue: 90; suffix: "°"
        }

        SectionTitle { text: qsTr("Startup") }
        SettingSwitch {
            section: "game"; key: "skip_boot_waits"; label: qsTr("Skip startup waits")
            hint: qsTr("The startup screens otherwise hold for about 9 seconds with nothing to do.")
            defaultValue: true
        }

        SectionTitle { text: qsTr("In the game's own menus") }
        Label {
            Layout.fillWidth: true
            text: qsTr("Difficulty, the crosshair and its size, invert look and vibration per profile: Options in the game. Goal score, time limit, bots and mutators for a match: Customize when you set the match up. Controller dead zones and response curve: the Controls tab. Blood: the Graphics tab.")
            color: Theme.textDim
            font.pixelSize: 13
            wrapMode: Text.WordWrap
        }
        Item { Layout.preferredHeight: 16 }
    }
}
