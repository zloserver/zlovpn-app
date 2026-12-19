import QtQuick
import QtQuick.Layouts

import Style 1.0

import "TextTypes"

RowLayout {
    id: root

    // milliseconds, negative when there was no answer, undefined when it was not measured
    property var ping
    property bool isMeasuring: false

    readonly property bool isKnown: ping !== undefined
    readonly property bool isAnswered: isKnown && ping >= 0

    // a layout inside a layout takes all the free width by default
    Layout.fillWidth: false
    spacing: 6

    Rectangle {
        Layout.preferredWidth: 8
        Layout.preferredHeight: 8
        Layout.alignment: Qt.AlignVCenter

        visible: root.isAnswered
        radius: 4
        color: {
            if (!root.isAnswered || root.ping >= 300) {
                return AmneziaStyle.color.vibrantRed
            }
            return root.ping < 120 ? AmneziaStyle.color.softGreen : AmneziaStyle.color.softYellow
        }
    }

    CaptionTextType {
        Layout.alignment: Qt.AlignVCenter

        visible: text !== ""
        wrapMode: Text.NoWrap
        color: root.isKnown && !root.isAnswered ? AmneziaStyle.color.vibrantRed : AmneziaStyle.color.mutedGray
        text: {
            if (root.isAnswered) {
                return qsTr("%1 ms").arg(root.ping)
            }
            if (root.isKnown) {
                return qsTr("n/a")
            }
            return root.isMeasuring ? "..." : ""
        }
    }
}
