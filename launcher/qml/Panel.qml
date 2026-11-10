import QtQuick
import UC2Launcher
import QtQuick.Effects

// Translucent panel blurring whatever `blurSource` shows behind it; fades/slides in.
Item {
    id: root
    property Item blurSource: null
    default property alias content: inner.data

    opacity: 0
    transform: Translate { id: slide; y: 16 }
    Component.onCompleted: appear.start()
    ParallelAnimation {
        id: appear
        NumberAnimation { target: root; property: "opacity"; to: 1; duration: Theme.animMs; easing.type: Easing.OutCubic }
        NumberAnimation { target: slide; property: "y"; to: 0; duration: Theme.animMs; easing.type: Easing.OutCubic }
    }

    ShaderEffectSource {
        id: snapshot
        anchors.fill: parent
        visible: false
        sourceItem: root.blurSource
        sourceRect: root.blurSource ? root.mapToItem(root.blurSource, 0, 0, root.width, root.height) : Qt.rect(0, 0, 0, 0)
    }
    MultiEffect {
        anchors.fill: parent
        source: snapshot
        visible: root.blurSource !== null
        blurEnabled: true
        blur: 1.0
        blurMax: 40
        maskEnabled: true
        maskSource: roundMask
    }
    Rectangle {
        id: roundMask
        anchors.fill: parent
        radius: Theme.radius
        visible: false
        layer.enabled: true
    }
    Rectangle {
        anchors.fill: parent
        radius: Theme.radius
        color: Theme.panel
        border.color: Theme.panelBorder
        border.width: 1
    }
    Item { id: inner; anchors.fill: parent }
}
