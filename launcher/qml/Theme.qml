pragma Singleton
import QtQuick

QtObject {
    readonly property color background: "#0b0d12"
    readonly property color panel: "#cc161a22"   // #161a22cc, QML colors are #AARRGGBB
    readonly property color panelBorder: "#26ffffff"
    readonly property color accent: "#e0a020"
    readonly property color text: "#e8ecf2"
    readonly property color textDim: "#9aa3b2"
    readonly property color good: "#5fd08a"
    readonly property color bad: "#e5604f"
    readonly property string fontFamily: "Inter"  // app-wide default set in main.cpp, with sans fallbacks
    readonly property int animMs: 200
    readonly property int radius: 10
}
