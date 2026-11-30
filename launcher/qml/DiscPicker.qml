import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import UC2Launcher

// Where the player's own UC2 disc is: a field to type or paste the path
// (Enter or Use applies it), Browse… for a disc image, Folder… for an
// extracted disc. `chosen` carries the path; the caller checks it.
RowLayout {
    id: root
    property string path: ""
    property bool busy: false
    signal chosen(string path)
    spacing: 8

    onPathChanged: field.text = path

    function apply(p) {
        const local = identifier.normalizePath(p)
        if (local === "") return
        field.text = local
        root.chosen(local)
    }

    TextField {
        id: field
        objectName: "discPathField"
        Layout.fillWidth: true
        text: root.path
        placeholderText: qsTr("Path to your UC2 disc image (.iso) or extracted disc folder")
        selectByMouse: true
        enabled: !root.busy
        onAccepted: root.apply(text)
    }
    Button {
        objectName: "discUseButton"
        text: qsTr("Use")
        visible: field.text.trim() !== "" && identifier.normalizePath(field.text) !== root.path
        enabled: !root.busy
        onClicked: root.apply(field.text)
    }
    AccentButton {
        objectName: "discBrowseButton"
        text: qsTr("Browse…")
        enabled: !root.busy
        onClicked: fileDialog.open()
    }
    Button {
        objectName: "discFolderButton"
        text: qsTr("Folder…")
        enabled: !root.busy
        onClicked: folderDialog.open()
    }

    FileDialog {
        id: fileDialog
        title: qsTr("Select your UC2 disc image")
        nameFilters: [qsTr("Disc images (*.iso *.ISO)"), qsTr("All files (*)")]
        currentFolder: identifier.folderUrlOf(root.path)
        onAccepted: root.apply(identifier.toLocalPath(selectedFile))
    }
    FolderDialog {
        id: folderDialog
        title: qsTr("Select your extracted UC2 disc folder")
        currentFolder: identifier.folderUrlOf(root.path)
        onAccepted: root.apply(identifier.toLocalPath(selectedFolder))
    }
}
