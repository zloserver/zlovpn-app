import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Qt5Compat.GraphicalEffects

import PageEnum 1.0
import Style 1.0

import "../Controls2"
import "../Controls2/TextTypes"
import "../Config"

DrawerType2 {
    id: root

    property bool isAppSplitTinnelingEnabled: Qt.platform.os === "windows" || Qt.platform.os === "android"

    anchors.fill: parent
    expandedHeight: parent.height * 0.9

    expandedContent: ColumnLayout {
        id: content

        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 0

        Connections {
            target: root
            enabled: !GC.isMobile()
            function onOpened() {
                focusItem.forceActiveFocus()
            }
        }

        Header2Type {
            Layout.fillWidth: true
            Layout.topMargin: 24
            Layout.rightMargin: 16
            Layout.leftMargin: 16
            Layout.bottomMargin: 16

            headerText: qsTr("Split tunneling")
            descriptionText: qsTr("Allows you to connect to some sites or applications through a VPN connection and bypass others")
        }

        Item {
            id: focusItem
            KeyNavigation.tab: providerRoutingRow.visible
                               ? providerRoutingSwitch
                               : (splitTunnelingSwitch.visible ? splitTunnelingSwitch : siteBasedSplitTunnelingSwitch.rightButton)
        }

        Rectangle {
            id: providerRoutingRow
            visible: RoutingProfileController.hasProfile

            Layout.fillWidth: true
            Layout.topMargin: 8
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            Layout.bottomMargin: providerRoutingPendingNotice.visible ? 8 : 12
            implicitHeight: providerRoutingRowLayout.implicitHeight + 24

            radius: 16
            color: RoutingProfileController.isEffectivelyEnabled
                   ? AmneziaStyle.color.darkCharcoal
                   : AmneziaStyle.color.onyxBlack
            border.color: RoutingProfileController.isEffectivelyEnabled
                          ? AmneziaStyle.color.richBrown
                          : AmneziaStyle.color.slateGray
            border.width: 1

            RowLayout {
                id: providerRoutingRowLayout
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                anchors.topMargin: 12
                anchors.bottomMargin: 12
                spacing: 12

                Item {
                    id: providerRoutingViewButton
                    Layout.fillWidth: true
                    implicitHeight: Math.max(44, providerRoutingLabels.implicitHeight)

                    RowLayout {
                        id: providerRoutingLabels
                        anchors.fill: parent
                        spacing: 8

                        ColumnLayout {
                            Layout.fillWidth: true
                            spacing: 2

                            ListItemTitleType {
                                Layout.fillWidth: true
                                text: qsTr("ZloVPN exclusions")
                                color: RoutingProfileController.isSupportedOnPlatform
                                       ? AmneziaStyle.color.paleGray
                                       : AmneziaStyle.color.mutedGray
                                maximumLineCount: 2
                                elide: Text.ElideRight
                            }

                            CaptionTextType {
                                Layout.fillWidth: true
                                text: RoutingProfileController.summaryText
                                color: AmneziaStyle.color.mutedGray
                                wrapMode: Text.WordWrap
                            }
                        }

                        Image {
                            Layout.preferredWidth: 20
                            Layout.preferredHeight: 20
                            Layout.alignment: Qt.AlignVCenter
                            source: "qrc:/images/controls/chevron-right.svg"

                            layer {
                                enabled: true
                                effect: ColorOverlay {
                                    color: RoutingProfileController.isSupportedOnPlatform
                                           ? AmneziaStyle.color.goldenApricot
                                           : AmneziaStyle.color.mutedGray
                                }
                            }
                        }
                    }

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            RoutingProfileController.refreshCurrentProfile()
                            PageController.goToPage(PageEnum.PageSettingsProviderRouting)
                            root.close()
                        }
                    }
                }

                SwitcherType {
                    id: providerRoutingSwitch
                    Layout.alignment: Qt.AlignVCenter
                    implicitWidth: 52
                    implicitHeight: 40

                    enabled: RoutingProfileController.isSupportedOnPlatform
                             && !RoutingProfileController.isBlockedByUserSplitTunneling
                    checked: RoutingProfileController.isSupportedOnPlatform
                             && RoutingProfileController.isEnabled

                    onToggled: {
                        RoutingProfileController.setEnabled(checked)
                    }
                    Keys.onEnterPressed: {
                        if (enabled) {
                            toggle()
                        }
                    }
                    Keys.onReturnPressed: {
                        if (enabled) {
                            toggle()
                        }
                    }

                    KeyNavigation.tab: splitTunnelingSwitch.visible
                                       ? splitTunnelingSwitch
                                       : siteBasedSplitTunnelingSwitch.rightButton
                }
            }
        }

        ColumnLayout {
            id: providerRoutingPendingNotice
            visible: RoutingProfileController.hasProfile && RoutingProfileController.needsReconnect

            Layout.fillWidth: true
            Layout.leftMargin: 16
            Layout.rightMargin: 16
            Layout.bottomMargin: 12
            spacing: 10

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
                    root.close()
                    ConnectionController.reconnect()
                }
            }
        }

        DividerType {
            visible: RoutingProfileController.hasProfile
        }

        LabelWithButtonType {
            id: splitTunnelingSwitch
            Layout.fillWidth: true
            Layout.topMargin: 16

            visible: ServersModel.isDefaultServerDefaultContainerHasSplitTunneling

            text: qsTr("Split tunneling on the server")
            descriptionText: qsTr("Enabled \nCan't be disabled for current server")
            rightImageSource: "qrc:/images/controls/chevron-right.svg"

            KeyNavigation.tab: siteBasedSplitTunnelingSwitch.visible ? siteBasedSplitTunnelingSwitch.rightButton : focusItem

            clickedFunction: function() {
//                PageController.goToPage(PageEnum.PageSettingsSplitTunneling)
//                root.close()
            }
        }

        DividerType {
            visible: ServersModel.isDefaultServerDefaultContainerHasSplitTunneling
        }

        LabelWithButtonType {
            id: siteBasedSplitTunnelingSwitch
            Layout.fillWidth: true
            Layout.topMargin: RoutingProfileController.hasProfile ? 0 : 16

            text: qsTr("Site-based split tunneling")
            descriptionText: enabled && SitesModel.isTunnelingEnabled ? qsTr("Enabled") : qsTr("Disabled")
            rightImageSource: "qrc:/images/controls/chevron-right.svg"

            KeyNavigation.tab: appSplitTunnelingSwitch.visible ?
                                   appSplitTunnelingSwitch.rightButton :
                                   focusItem

            clickedFunction: function() {
                PageController.goToPage(PageEnum.PageSettingsSplitTunneling)
                root.close()
            }
        }

        DividerType {
        }

        LabelWithButtonType {
            id: appSplitTunnelingSwitch
            visible: isAppSplitTinnelingEnabled

            Layout.fillWidth: true

            text: qsTr("App-based split tunneling")
            descriptionText: AppSplitTunnelingModel.isTunnelingEnabled ? qsTr("Enabled") : qsTr("Disabled")
            rightImageSource: "qrc:/images/controls/chevron-right.svg"

            KeyNavigation.tab: focusItem

            clickedFunction: function() {
                PageController.goToPage(PageEnum.PageSettingsAppSplitTunneling)
                root.close()
            }
        }

        DividerType {
            visible: isAppSplitTinnelingEnabled
        }
    }
}
