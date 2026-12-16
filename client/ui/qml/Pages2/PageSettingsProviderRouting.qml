import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import PageEnum 1.0
import Style 1.0

import "./"
import "../Controls2"
import "../Controls2/TextTypes"
import "../Config"
import "../Components"

PageType {
    id: root

    defaultActiveFocusItem: searchField.textField

    Component.onCompleted: {
        RoutingProfileRulesModel.category = "domain"
        RoutingProfileRulesModel.searchQuery = ""
        RoutingProfileController.refreshCurrentProfile()
    }

    ColumnLayout {
        id: header
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.topMargin: 20
        spacing: 0

        BackButtonType {
            id: backButton
            KeyNavigation.tab: providerSwitch
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            spacing: 12

            HeaderType {
                Layout.fillWidth: true
                headerText: qsTr("ZloVPN exclusions")
                descriptionText: RoutingProfileController.profileName
            }

            SwitcherType {
                id: providerSwitch
                Layout.alignment: Qt.AlignVCenter
                implicitWidth: 52
                implicitHeight: 40

                enabled: RoutingProfileController.hasProfile
                         && RoutingProfileController.isSupportedOnPlatform
                         && !RoutingProfileController.isBlockedByUserSplitTunneling
                checked: RoutingProfileController.isSupportedOnPlatform
                         && RoutingProfileController.isEnabled

                onToggled: {
                    RoutingProfileController.setEnabled(checked)
                }
                Keys.onEnterPressed: {
                    if (enabled) {
                        RoutingProfileController.setEnabled(checked)
                    }
                }
                Keys.onReturnPressed: {
                    if (enabled) {
                        RoutingProfileController.setEnabled(checked)
                    }
                }

                KeyNavigation.tab: searchField.textField
            }
        }

        ParagraphTextType {
            Layout.fillWidth: true
            Layout.topMargin: 10
            Layout.leftMargin: 16
            Layout.rightMargin: 16

            text: RoutingProfileController.statusText
            color: AmneziaStyle.color.mutedGray
            wrapMode: Text.WordWrap
        }

        ColumnLayout {
            visible: RoutingProfileController.needsReconnect
            Layout.fillWidth: true
            Layout.topMargin: 12
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            spacing: 8

            CaptionTextType {
                Layout.fillWidth: true
                text: qsTr("Changes will take effect on the next connection.")
                color: AmneziaStyle.color.mutedGray
                wrapMode: Text.WordWrap
            }

            BasicButtonType {
                Layout.fillWidth: true
                implicitHeight: 48

                defaultColor: AmneziaStyle.color.goldenApricot
                hoveredColor: AmneziaStyle.color.burntOrange
                pressedColor: AmneziaStyle.color.richBrown
                textColor: AmneziaStyle.color.midnightBlack

                text: qsTr("Reconnect now")

                clickedFunc: function() {
                    ConnectionController.reconnect()
                }
            }
        }

        TextFieldWithHeaderType {
            id: searchField
            Layout.fillWidth: true
            Layout.topMargin: 14
            Layout.leftMargin: 16
            Layout.rightMargin: 16

            textFieldPlaceholderText: qsTr("Search list")
            buttonImageSource: textFieldText !== "" ? "qrc:/images/controls/close.svg" : "qrc:/images/controls/search.svg"

            Component.onCompleted: {
                textField.rightPadding = 52
            }

            clickedFunc: function() {
                if (textFieldText !== "") {
                    textFieldText = ""
                } else {
                    textField.forceActiveFocus()
                }
            }

            Connections {
                target: searchField.textField
                function onTextChanged() {
                    RoutingProfileRulesModel.searchQuery = searchField.textField.text
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 12
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            spacing: 8

            BasicButtonType {
                id: domainsTab
                Layout.fillWidth: true
                implicitHeight: 44

                property bool isSelected: RoutingProfileRulesModel.category === "domain"

                defaultColor: isSelected ? AmneziaStyle.color.darkCharcoal : AmneziaStyle.color.onyxBlack
                hoveredColor: isSelected ? AmneziaStyle.color.darkCharcoal : AmneziaStyle.color.slateGray
                pressedColor: AmneziaStyle.color.richBrown
                textColor: isSelected ? AmneziaStyle.color.goldenApricot : AmneziaStyle.color.paleGray
                borderColor: isSelected ? AmneziaStyle.color.goldenApricot : AmneziaStyle.color.slateGray
                borderWidth: 1

                text: qsTr("Domains · %1").arg(RoutingProfileRulesModel.domainCount)

                clickedFunc: function() {
                    RoutingProfileRulesModel.category = "domain"
                }
            }

            BasicButtonType {
                id: ipsTab
                Layout.fillWidth: true
                implicitHeight: 44

                property bool isSelected: RoutingProfileRulesModel.category === "ip"

                defaultColor: isSelected ? AmneziaStyle.color.darkCharcoal : AmneziaStyle.color.onyxBlack
                hoveredColor: isSelected ? AmneziaStyle.color.darkCharcoal : AmneziaStyle.color.slateGray
                pressedColor: AmneziaStyle.color.richBrown
                textColor: isSelected ? AmneziaStyle.color.goldenApricot : AmneziaStyle.color.paleGray
                borderColor: isSelected ? AmneziaStyle.color.goldenApricot : AmneziaStyle.color.slateGray
                borderWidth: 1

                text: qsTr("IPs and subnets · %1").arg(RoutingProfileRulesModel.ipCount)

                clickedFunc: function() {
                    RoutingProfileRulesModel.category = "ip"
                }
            }
        }
    }

    Item {
        anchors.top: header.bottom
        anchors.topMargin: 12
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom

        SpinnerType {
            anchors.centerIn: parent
            visible: RoutingProfileController.isLoading && !RoutingProfileController.isLoaded
            running: visible
        }

        ColumnLayout {
            visible: !RoutingProfileController.isLoading
                     && !RoutingProfileController.isLoaded
                     && RoutingProfileController.hasLoadError
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: 16
            spacing: 12

            ParagraphTextType {
                Layout.fillWidth: true
                text: RoutingProfileController.loadErrorText
                color: AmneziaStyle.color.mutedGray
                wrapMode: Text.WordWrap
            }

            BasicButtonType {
                Layout.fillWidth: true
                implicitHeight: 48
                text: qsTr("Try again")
                clickedFunc: function() {
                    RoutingProfileController.refreshCurrentProfile()
                }
            }
        }

        ParagraphTextType {
            visible: !RoutingProfileController.isLoading
                     && RoutingProfileController.isLoaded
                     && RoutingProfileRulesModel.visibleCount === 0
            anchors.top: parent.top
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.margins: 16

            color: AmneziaStyle.color.mutedGray
            wrapMode: Text.WordWrap
            text: {
                if (RoutingProfileRulesModel.searchQuery.trim() !== "") {
                    return qsTr("No matches found.")
                }
                return RoutingProfileRulesModel.category === "ip"
                        ? qsTr("There are no IP exclusions for this connection.")
                        : qsTr("There are no domain exclusions for this connection.")
            }
        }

        ListView {
            id: rulesListView
            visible: RoutingProfileController.isLoaded && RoutingProfileRulesModel.visibleCount > 0
            anchors.fill: parent
            anchors.bottomMargin: 16
            clip: true

            model: RoutingProfileRulesModel

            ScrollBar.vertical: ScrollBar {
                policy: rulesListView.height >= rulesListView.contentHeight ? ScrollBar.AlwaysOff : ScrollBar.AlwaysOn
            }

            delegate: Item {
                width: rulesListView.width
                implicitHeight: ruleColumn.implicitHeight

                ColumnLayout {
                    id: ruleColumn
                    anchors.left: parent.left
                    anchors.right: parent.right
                    spacing: 0

                    RowLayout {
                        Layout.fillWidth: true
                        Layout.leftMargin: 16
                        Layout.rightMargin: 16
                        Layout.topMargin: 12
                        Layout.bottomMargin: 12
                        spacing: 6

                        ParagraphTextType {
                            text: label
                            color: AmneziaStyle.color.paleGray
                            wrapMode: Text.NoWrap
                            maximumLineCount: 1
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                            Layout.maximumWidth: subtitle === "" ? Number.POSITIVE_INFINITY : implicitWidth
                        }

                        CaptionTextType {
                            visible: subtitle !== ""
                            text: "· " + subtitle
                            color: AmneziaStyle.color.mutedGray
                            wrapMode: Text.NoWrap
                            maximumLineCount: 1
                            Layout.fillWidth: false
                        }

                        Item {
                            visible: subtitle !== ""
                            Layout.fillWidth: true
                        }
                    }

                    DividerType {
                        Layout.fillWidth: true
                    }
                }
            }
        }
    }
}
