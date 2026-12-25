pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Vicinae

Flickable {
    id: root
    contentWidth: width
    contentHeight: outer.implicitHeight
    clip: true
    boundsBehavior: Flickable.StopAtBounds
    topMargin: Style.contentTopInset
    Component.onCompleted: contentY = -topMargin

    readonly property GeneralSettingsModel model: Settings.generalModel

    ViciWheelHandler {
        target: root
    }

    ScrollBar.vertical: ViciScrollBar {
        topPadding: Style.contentTopInset
        bottomPadding: 16
        policy: root.contentHeight > root.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
    }

    ColumnLayout {
        id: outer
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(root.width - 32, 720)
        spacing: 0

        SettingsSectionLabel {
            text: qsTr("Behavior")
            Layout.topMargin: 24
            Layout.bottomMargin: 10
        }

        SettingsGroup {
            SettingsRow {
                visible: Platform.supports("globalShortcuts")
                label: qsTr("Launcher hotkey")
                description: qsTr("Global shortcut to toggle the Vicinae launcher.")
                ShortcutField {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    bordered: false
                    shortcutId: GlobalShortcuts.toggleId
                    shortcut: root.model.toggleShortcut
                    onAccepted: shortcut => root.model.toggleShortcut = shortcut
                    onCleared: root.model.toggleShortcut = ""
                }
            }

            SettingsRow {
                visible: root.model.runAsAdminSupported
                label: qsTr("Run as administrator")
                description: qsTr("Makes the hotkey work while a program running as administrator is focused. Apps still open without administrator rights, but extensions and scripts get them. Takes effect the next time Vicinae starts.")
                SettingsToggle {
                    enabled: !root.model.runAsAdminBusy
                    checked: root.model.runAsAdmin
                    onToggled: checked => root.model.setRunAsAdmin(checked)
                }
            }

            SettingsRow {
                label: qsTr("Close on focus loss")
                // on Windows we always do that.
                visible: Qt.platform.os != "windows"
                SettingsToggle {
                    checked: root.model.closeOnFocusLoss
                    onToggled: checked => root.model.closeOnFocusLoss = checked
                }
            }

            SettingsRow {
                label: qsTr("Close on Escape")
                description: qsTr("Pressing Escape closes the launcher instead of navigating one view back.")
                SettingsToggle {
                    checked: root.model.closeOnEscape
                    onToggled: checked => root.model.closeOnEscape = checked
                }
            }

            SettingsRow {
                label: qsTr("Pop to root search")
                description: qsTr("How long the launcher must stay closed before it resets to root search.")
                showSeparator: false
                SearchableDropdown {
                    width: parent.width
                    model: root.model.popToRootModel
                    currentItem: root.model.currentPopToRoot
                    onActivated: item => root.model.selectPopToRoot(item.id)
                }
            }
        }

        SettingsSectionLabel {
            text: qsTr("Language")
            Layout.topMargin: 24
            Layout.bottomMargin: 10
        }

        SettingsGroup {
            SettingsRow {
                label: qsTr("Language")
                description: qsTr("Requires restarting Vicinae to take effect.")
                showSeparator: false
                SearchableDropdown {
                    width: parent.width
                    model: root.model.languageModel
                    currentItem: root.model.currentLanguage
                    onActivated: item => root.model.selectLanguage(item.id)
                }
            }
        }

        Item {
            Layout.preferredHeight: 24
        }
    }
}
