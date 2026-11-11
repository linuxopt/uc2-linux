import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import UC2Launcher

// Built-in cheat toggles and Xbox-format memory codes (spec §7). Cheats are
// for local play only: the runtime ignores every one of them in online
// matches and never sends them to a server.
ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth

    ColumnLayout {
        width: root.availableWidth - 24
        spacing: 10

        Rectangle {
            Layout.fillWidth: true
            implicitHeight: notice.implicitHeight + 20
            radius: Theme.radius
            color: "#33e0a020"
            border.color: Theme.accent
            Label {
                id: notice
                anchors.fill: parent
                anchors.margins: 10
                text: qsTr("Local play only. Cheats work in single-player and split-screen, and switch off automatically in online matches.")
                color: Theme.text
                wrapMode: Text.WordWrap
            }
        }

        SettingSwitch {
            id: cheatsOn
            section: "cheats"; key: "enabled"; label: qsTr("Enable cheats")
            hint: qsTr("Master switch for everything on this page.")
        }

        ColumnLayout {
            Layout.fillWidth: true
            spacing: 10
            enabled: cheatsOn.checked
            opacity: cheatsOn.checked ? 1 : 0.45

            SectionTitle { text: qsTr("Player") }
            SettingSwitch { section: "cheats"; key: "god_mode"; label: qsTr("God mode") }
            SettingSwitch { section: "cheats"; key: "infinite_ammo"; label: qsTr("Infinite ammo") }
            SettingSwitch { section: "cheats"; key: "all_weapons"; label: qsTr("All weapons") }
            SettingSwitch { section: "cheats"; key: "infinite_adrenaline"; label: qsTr("Infinite adrenaline") }
            SettingSwitch { section: "cheats"; key: "infinite_shield"; label: qsTr("Infinite shield") }
            SettingSwitch { section: "cheats"; key: "one_hit_kills"; label: qsTr("One-hit kills") }
            SettingSwitch { section: "cheats"; key: "ghost"; label: qsTr("Ghost (no-clip)") }
            SettingSlider {
                section: "cheats"; key: "jump_height"; label: qsTr("Jump height")
                from: 100; to: 500; stepSize: 10; defaultValue: 100; suffix: "%"
            }
            SettingSlider {
                section: "cheats"; key: "game_speed"; label: qsTr("Game speed")
                from: 25; to: 300; stepSize: 5; defaultValue: 100; suffix: "%"
            }

            SectionTitle { text: qsTr("Match") }
            SettingSwitch {
                section: "cheats"; key: "kill_all_bots_key"; label: qsTr("Kill all bots hotkey (F9)")
            }
            SettingSwitch {
                section: "cheats"; key: "spawn_pickups_key"; label: qsTr("Spawn pickups hotkey (F10)")
            }

            SectionTitle { text: qsTr("Unlocks") }
            SettingSwitch {
                section: "cheats"; key: "unlock_all"; label: qsTr("Unlock all characters, arenas, ladder, cinematics and extras")
                hint: qsTr("Your save is backed up before anything is changed.")
            }

            SectionTitle { text: qsTr("Codes") }
            Label {
                Layout.fillWidth: true
                text: qsTr("Xbox-format memory codes, one per line (write, conditional and repeat codes). Start a line with # to turn it off. Console and emulator codes work as-is.")
                color: Theme.textDim
                wrapMode: Text.WordWrap
            }
            ScrollView {
                Layout.fillWidth: true
                Layout.preferredHeight: 180
                TextArea {
                    id: codes
                    font.family: "monospace"
                    placeholderText: "# Example\n00012345 0000270F"
                    wrapMode: TextEdit.NoWrap
                    Component.onCompleted: text = settings.get("cheats", "codes", "")
                    onTextChanged: saveTimer.restart()
                    background: Rectangle { color: "#40000000"; radius: 6; border.color: Theme.panelBorder }
                }
            }
            Timer {
                id: saveTimer
                interval: 500
                onTriggered: settings.set("cheats", "codes", codes.text)
            }
        }
        Item { Layout.preferredHeight: 16 }
    }
}
