import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import UC2Launcher

// Graphics, display and FOV options (spec §6). The runtime reads these from
// settings.toml when the game starts; options the chosen GPU cannot do are
// disabled.
ScrollView {
    id: root
    clip: true
    contentWidth: availableWidth

    // The GPU the settings apply to: the chosen one, else the first discrete one.
    readonly property var gpus: gpuInfo.gpus
    property string gpuName: settings.get("graphics", "gpu", "auto")
    readonly property var activeGpu: {
        let best = null
        for (const g of gpus) {
            if (gpuName !== "auto" && g.name === gpuName) return g
            if (!best || (g.type === "discrete" && best.type !== "discrete")) best = g
        }
        return best
    }
    readonly property int maxMsaa: activeGpu ? activeGpu.maxMsaa : 1

    ColumnLayout {
        width: root.availableWidth - 24
        spacing: 10

        Label {
            Layout.fillWidth: true
            visible: gpuInfo.error !== ""
            text: gpuInfo.error + " " + qsTr("The game needs a Vulkan 1.1 GPU.")
            color: Theme.bad
            wrapMode: Text.WordWrap
        }

        SectionTitle { text: qsTr("Renderer") }
        SettingCombo {
            section: "graphics"; key: "gpu"; label: qsTr("GPU")
            hint: root.activeGpu ? qsTr("Vulkan %1 · up to %2× MSAA").arg(root.activeGpu.apiVersion).arg(root.maxMsaa) : ""
            defaultValue: "auto"
            options: [{text: qsTr("Automatic (fastest)"), value: "auto"}].concat(
                         root.gpus.map(g => ({text: g.name + " (" + g.type + ")", value: g.name})))
            onEdited: v => root.gpuName = v
        }
        SettingCombo {
            section: "graphics"; key: "internal_scale"; label: qsTr("Internal resolution")
            hint: qsTr("The resolution the game renders at, before upscaling to your screen.")
            defaultValue: 2
            options: [
                {text: qsTr("Native (640×480)"), value: 1}, {text: "2× (1280×960)", value: 2},
                {text: "3× (1920×1440)", value: 3}, {text: "4× (2560×1920)", value: 4},
                {text: "5× (3200×2400)", value: 5}, {text: "6× (3840×2880)", value: 6},
                {text: "8× (5120×3840)", value: 8}, {text: qsTr("Match display"), value: 0}
            ]
        }
        SettingCombo {
            section: "graphics"; key: "aspect"; label: qsTr("Aspect ratio")
            hint: qsTr("Widescreen shows more to the sides (Hor+); menus keep their shape.")
            defaultValue: "auto"
            options: [
                {text: qsTr("Auto (match window)"), value: "auto"}, {text: "4:3 (original)", value: "4:3"},
                {text: "16:9", value: "16:9"}, {text: "16:10", value: "16:10"}, {text: "21:9", value: "21:9"},
                {text: "32:9", value: "32:9"}, {text: qsTr("Stretch"), value: "stretch"}
            ]
        }

        SectionTitle { text: qsTr("Upscaling and sharpening") }
        SettingCombo {
            section: "graphics"; key: "upscaler"; label: qsTr("Upscaling filter")
            hint: qsTr("How the rendered image is scaled to the window.")
            defaultValue: "fsr1"
            options: [
                {text: qsTr("AMD FidelityFX Super Resolution 1"), value: "fsr1"},
                {text: qsTr("NVIDIA Image Scaling (not available yet: uses FSR 1)"), value: "nis"},
                {text: qsTr("Lanczos"), value: "lanczos"}, {text: qsTr("Bicubic"), value: "bicubic"},
                {text: qsTr("Bilinear"), value: "bilinear"}, {text: qsTr("Nearest"), value: "nearest"},
                {text: qsTr("Integer scaling (pixel-perfect)"), value: "integer"}
            ]
        }
        SettingSlider {
            section: "graphics"; key: "sharpening"; label: qsTr("Sharpening (AMD CAS)")
            hint: qsTr("0 turns it off.")
            from: 0; to: 100; defaultValue: 30; suffix: "%"
        }

        SectionTitle { text: qsTr("Anti-aliasing and textures") }
        SettingCombo {
            section: "graphics"; key: "aa"; label: qsTr("Anti-aliasing")
            hint: qsTr("A higher internal resolution also smooths edges (supersampling).")
            defaultValue: "smaa"
            options: [
                {text: qsTr("Off"), value: "off"}, {text: "FXAA", value: "fxaa"},
                {text: "SMAA", value: "smaa"},
                {text: qsTr("MSAA 2× (not available yet: uses SMAA)"), value: "msaa2"},
                {text: qsTr("MSAA 4× (not available yet: uses SMAA)"), value: "msaa4"},
                {text: qsTr("MSAA 8× (not available yet: uses SMAA)"), value: "msaa8"}
            ]
            disabledValues: ["msaa2", "msaa4", "msaa8"].filter(v => Number(v.slice(4)) > root.maxMsaa)
        }
        SettingCombo {
            section: "graphics"; key: "texture_filter"; label: qsTr("Texture filtering")
            defaultValue: "default"
            options: [
                {text: qsTr("Game default"), value: "default"}, {text: qsTr("Force bilinear"), value: "bilinear"},
                {text: qsTr("Force trilinear"), value: "trilinear"}
            ]
        }
        SettingCombo {
            section: "graphics"; key: "anisotropy"; label: qsTr("Anisotropic filtering")
            defaultValue: 16
            options: [
                {text: qsTr("Off"), value: 1}, {text: "2×", value: 2}, {text: "4×", value: 4},
                {text: "8×", value: 8}, {text: "16×", value: 16}
            ]
        }
        SettingSlider {
            section: "graphics"; key: "lod_bias"; label: qsTr("Mipmap LOD bias")
            hint: qsTr("Negative values keep textures sharper at a distance.")
            from: -2; to: 2; stepSize: 0.25; defaultValue: 0; decimals: 2
        }
        SectionTitle { text: qsTr("Lighting") }
        SettingSwitch {
            section: "graphics"; key: "ssao"; label: qsTr("Ambient occlusion (SSAO)")
            hint: qsTr("Soft shadows in corners, creases and where things meet the ground, worked out from the scene's depth. The HUD and menus are left as they are.")
            defaultValue: true
        }
        SettingSlider {
            section: "graphics"; key: "ssao_strength"; label: qsTr("Ambient occlusion strength")
            from: 0; to: 200; defaultValue: 100; suffix: "%"
        }
        SettingSwitch {
            section: "graphics"; key: "bloom"; label: qsTr("Bloom")
            hint: qsTr("Torches, lights and glowing materials spill a soft glow onto what is around them. Highlights roll off softly instead of clipping. The HUD doesn't glow.")
            defaultValue: true
        }
        SettingSlider {
            section: "graphics"; key: "bloom_strength"; label: qsTr("Bloom strength")
            from: 0; to: 200; defaultValue: 100; suffix: "%"
        }
        SectionTitle { text: qsTr("Smoothness") }
        SettingSwitch {
            section: "graphics"; key: "shader_cache"; label: qsTr("Save compiled shaders")
            hint: qsTr("Keeps every shader the game has needed on disk and builds them all when the game starts, so effects don't stutter the first time they appear again. Stored in ~/.cache/uc2-native.")
            defaultValue: true
        }
        // Precompile: every shader and pipeline the game has used on this
        // computer, built now (and translated again after an update) so the
        // game starts with all of them ready (ShaderPrecompiler).
        RowLayout {
            Layout.fillWidth: true
            spacing: 16
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Label { text: qsTr("Precompile shaders"); color: Theme.text; font.pixelSize: 14 }
                Label {
                    Layout.fillWidth: true
                    text: shaders.status !== "" ? shaders.status
                          : qsTr("Builds every shader the game has used on this computer now, instead of while you play: do it after an update to avoid first-match stutter. New effects are still saved the first time they appear.")
                    color: Theme.textDim
                    font.pixelSize: 11
                    wrapMode: Text.WordWrap
                }
                ProgressBar {
                    id: shaderBar
                    Layout.fillWidth: true
                    visible: shaders.running
                    value: shaders.progress
                    background: Rectangle { implicitHeight: 6; radius: 3; color: Theme.panelBorder }
                    contentItem: Item {
                        implicitHeight: 6
                        Rectangle { width: shaderBar.visualPosition * parent.width; height: parent.height; radius: 3; color: Theme.accent }
                    }
                }
            }
            AccentButton {
                objectName: "precompileShadersButton"
                text: shaders.running ? qsTr("Cancel") : qsTr("Precompile shaders")
                enabled: shaders.running || (!game.running && !builder.building && settings.get("graphics", "shader_cache", true))
                onClicked: shaders.running ? shaders.cancel() : shaders.start()
            }
        }

        SectionTitle { text: qsTr("Texture packs") }
        SettingSwitch {
            section: "graphics"; key: "texture_packs"; label: qsTr("Load HD texture packs")
            hint: qsTr("Replacement textures (<id>.dds) from ~/.local/share/uc2-native/override/textures/. scripts/build-texture-pack.py makes them from your copy of the game with Real-ESRGAN.")
            defaultValue: true
        }
        SettingSwitch {
            section: "graphics"; key: "texture_dump"; label: qsTr("Dump textures")
            hint: qsTr("Writes every texture the game uses to ~/.local/share/uc2-native/dump/textures/ (<id>.tga), for making texture packs. uc2-run --dump-textures writes all of the disc's textures at once.")
        }

        SectionTitle { text: qsTr("Post-processing") }
        RowLayout {
            Layout.fillWidth: true
            spacing: 16
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                Label { text: qsTr("Shader preset"); color: Theme.text; font.pixelSize: 14; Layout.fillWidth: true }
                Label { text: qsTr("A RetroArch .slangp preset (CRT, scanlines, …)."); color: Theme.textDim; font.pixelSize: 11 }
            }
            TextField {
                id: preset
                Layout.preferredWidth: 240
                placeholderText: qsTr("None")
                Component.onCompleted: text = settings.get("graphics", "shader_preset", "")
                onEditingFinished: settings.set("graphics", "shader_preset", text)
            }
            Button { text: qsTr("Browse…"); onClicked: presetDialog.open() }
            Button {
                text: qsTr("Clear")
                onClicked: { preset.text = ""; settings.set("graphics", "shader_preset", "") }
            }
        }
        FileDialog {
            id: presetDialog
            title: qsTr("Choose a shader preset")
            nameFilters: [qsTr("Slang presets (*.slangp)")]
            onAccepted: {
                const p = decodeURIComponent(selectedFile.toString().replace(/^file:\/\//, ""))
                preset.text = p
                settings.set("graphics", "shader_preset", p)
            }
        }

        SectionTitle { text: qsTr("Display") }
        SettingCombo {
            section: "display"; key: "mode"; label: qsTr("Window mode")
            hint: qsTr("Alt+Enter or F11 switches between a window and fullscreen while playing.")
            defaultValue: "windowed"
            options: [
                {text: qsTr("Windowed"), value: "windowed"},
                {text: qsTr("Borderless fullscreen"), value: "borderless"},
                {text: qsTr("Exclusive fullscreen"), value: "fullscreen"}
            ]
        }
        SettingCombo {
            section: "display"; key: "vsync"; label: qsTr("VSync")
            defaultValue: "on"
            options: [
                {text: qsTr("On"), value: "on"}, {text: qsTr("Mailbox (low latency)"), value: "mailbox"},
                {text: qsTr("Off"), value: "off"}
            ]
        }
        SettingCombo {
            section: "display"; key: "fps_limit"; label: qsTr("Frame rate limit")
            hint: qsTr("Above 60 needs the high-frame-rate fixes (milestone M8).")
            defaultValue: 60
            options: [
                {text: "30", value: 30}, {text: "60", value: 60}, {text: "120", value: 120}, {text: "144", value: 144},
                {text: "165", value: 165}, {text: "240", value: 240}, {text: qsTr("Unlimited"), value: 0}
            ]
        }
        SettingSwitch {
            section: "display"; key: "fps_overlay"; label: qsTr("FPS and frame-time overlay")
        }
        SettingSwitch {
            section: "display"; key: "mangohud"; label: qsTr("Start with MangoHud")
            hint: qsTr("Runs the game under MangoHud when it is installed.")
        }
        SettingCombo {
            section: "graphics"; key: "model_detail"; label: qsTr("Model and texture detail")
            hint: qsTr("Maximum: characters, weapons and levels at their textures' full resolution, and no detail dropped when the frame rate dips. HD texture packs go further.")
            defaultValue: "max"
            options: [{text: qsTr("Normal (original)"), value: "normal"}, {text: qsTr("Maximum"), value: "max"}]
        }
        SettingCombo {
            section: "gore"; key: "blood"; label: qsTr("Blood")
            hint: qsTr("More: on-screen blood lasts longer and comes back sooner, and blood on walls and floors stays 4× as long. Maximum: longer still, 10×.")
            defaultValue: "more"
            options: [
                {text: qsTr("Normal (original)"), value: "normal"}, {text: qsTr("More"), value: "more"},
                {text: qsTr("Maximum"), value: "max"}
            ]
        }
        SettingSwitch {
            section: "game"; key: "skip_boot_waits"; label: qsTr("Skip boot screen waits")
            hint: qsTr("The startup screens otherwise hold for about 9 seconds with nothing to do.")
            defaultValue: true
        }

        SectionTitle { text: qsTr("Field of view") }
        SettingSlider {
            section: "fov"; key: "horizontal"; label: qsTr("Horizontal FOV")
            hint: qsTr("90° is the original game's view at 4:3.")
            from: 60; to: 130; defaultValue: 90; suffix: "°"
        }
        SettingSlider {
            section: "fov"; key: "weapon"; label: qsTr("Weapon FOV")
            from: 60; to: 130; defaultValue: 90; suffix: "°"
        }
        SettingSlider {
            section: "fov"; key: "melee_distance"; label: qsTr("Melee camera distance")
            hint: qsTr("Distance of the third-person camera in melee.")
            from: 50; to: 200; defaultValue: 100; suffix: "%"
        }
        Item { Layout.preferredHeight: 16 }
    }
}
