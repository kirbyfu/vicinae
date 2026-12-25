pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls
import Vicinae

Window {
    id: root

    readonly property int rowHeight: 32
    readonly property int visibleRows: 8
    readonly property int barHeight: 42
    readonly property int listMargin: 6

    width: 480
    height: 2 * barHeight - 10 + visibleRows * rowHeight + 2 * listMargin
    minimumWidth: width
    maximumWidth: width
    minimumHeight: height
    maximumHeight: height
    title: qsTr("File Search")
    flags: Qt.Tool | Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint
    color: "transparent"
    visible: false

    WindowsWindow.enabled: true
    WindowsWindow.blurEnabled: Config.blurEnabled
    WindowsWindow.appearance: Theme.isDark ? "dark" : "light"
    WindowsWindow.borderColor: Theme.mainWindowBorder

    Component.onCompleted: ExplorerSearch.registerWindow(root)

    Rectangle {
        anchors.fill: parent
        color: Config.withAlpha(Theme.background, WindowsWindow.acrylicSupported ? Config.windowOpacity : 1)
        border.width: WindowsWindow.nativeChromeSupported ? 0 : 1
        border.color: Theme.mainWindowBorder
    }

    TextInput {
        id: input
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        height: root.barHeight
        verticalAlignment: TextInput.AlignVCenter
        focus: true
        clip: true
        color: Theme.foreground
        selectionColor: Theme.textSelectionBg
        selectedTextColor: Theme.textSelectionFg
        font.family: Theme.fontFamily
        font.pointSize: Theme.regularFontSize * 1.1
        Accessible.name: root.title

        onTextEdited: ExplorerSearch.query = text

        Keys.onPressed: event => {
            switch (event.key) {
            case Qt.Key_Escape:
                ExplorerSearch.dismiss();
                break;
            case Qt.Key_Return:
            case Qt.Key_Enter:
                ExplorerSearch.activate((event.modifiers & Qt.ControlModifier) !== 0);
                break;
            case Qt.Key_Down:
                ExplorerSearch.moveSelection(1);
                break;
            case Qt.Key_Up:
                ExplorerSearch.moveSelection(-1);
                break;
            case Qt.Key_PageDown:
                ExplorerSearch.moveSelection(root.visibleRows);
                break;
            case Qt.Key_PageUp:
                ExplorerSearch.moveSelection(-root.visibleRows);
                break;
            default:
                return;
            }
            event.accepted = true;
        }

        Connections {
            target: ExplorerSearch
            function onQueryChanged() {
                if (input.text === ExplorerSearch.query)
                    return;
                input.text = ExplorerSearch.query;
                input.cursorPosition = input.text.length;
            }
        }
    }

    ViciDivider {
        id: topDivider
        anchors.top: input.bottom
        anchors.left: parent.left
        anchors.right: parent.right
    }

    ListView {
        id: list
        anchors.top: topDivider.bottom
        anchors.bottom: bottomDivider.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: root.listMargin
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        highlightMoveDuration: 0
        highlightFollowsCurrentItem: true
        model: ExplorerSearch.results
        currentIndex: ExplorerSearch.selectedIndex

        ScrollBar.vertical: ScrollBar {
            policy: ScrollBar.AsNeeded
        }

        delegate: Rectangle {
            id: row

            required property int index
            required property string name
            required property string folder
            required property var icon
            readonly property bool selected: ListView.isCurrentItem

            width: ListView.view.width
            height: root.rowHeight
            radius: 6
            color: selected ? Config.withAlpha(Theme.listItemSelectionBg, Config.surfaceOpacity) : mouse.containsMouse ? Config.withAlpha(Theme.listItemHoverBg, Config.surfaceOpacity) : "transparent"

            Accessible.role: Accessible.ListItem
            Accessible.name: name.replace(/<[^>]*>/g, "")
            Accessible.selected: selected

            ViciImage {
                id: image
                anchors.left: parent.left
                anchors.leftMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 18
                height: 18
                source: row.icon
            }

            Text {
                id: title
                anchors.left: image.right
                anchors.leftMargin: 9
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(implicitWidth, row.width - x - 8)
                text: row.name
                textFormat: Text.StyledText
                elide: Text.ElideRight
                maximumLineCount: 1
                color: row.selected ? Theme.listItemSelectionFg : Theme.foreground
                font.family: Theme.fontFamily
                font.pointSize: Theme.regularFontSize
            }

            Text {
                anchors.left: title.right
                anchors.leftMargin: 8
                anchors.right: parent.right
                anchors.rightMargin: 8
                anchors.baseline: title.baseline
                visible: width > 40
                text: row.folder
                textFormat: Text.PlainText
                elide: Text.ElideMiddle
                maximumLineCount: 1
                color: row.selected ? Theme.listItemSecondarySelectionFg : Theme.textMuted
                font.family: Theme.fontFamily
                font.pointSize: Theme.smallerFontSize
            }

            MouseArea {
                id: mouse
                anchors.fill: parent
                hoverEnabled: true
                onClicked: {
                    ExplorerSearch.select(row.index);
                    if (Config.activateOnSingleClick)
                        ExplorerSearch.activate(false);
                }
                onDoubleClicked: mouse => ExplorerSearch.activate((mouse.modifiers & Qt.ControlModifier) !== 0)
            }
        }
    }

    Text {
        anchors.centerIn: list
        visible: ExplorerSearch.noResults
        text: qsTr("No results")
        color: Theme.textMuted
        font.family: Theme.fontFamily
        font.pointSize: Theme.regularFontSize
    }

    ViciDivider {
        id: bottomDivider
        anchors.bottom: footer.top
        anchors.left: parent.left
        anchors.right: parent.right
    }

    Text {
        id: footer
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        height: root.barHeight - 10
        verticalAlignment: Text.AlignVCenter
        text: ExplorerSearch.selectedPath
        textFormat: Text.PlainText
        elide: Text.ElideMiddle
        maximumLineCount: 1
        color: Theme.textMuted
        font.family: Theme.fontFamily
        font.pointSize: Theme.smallerFontSize
    }
}
