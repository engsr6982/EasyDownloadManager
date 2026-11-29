import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

import "components"
import "drawer"
import "dialog"
import "fluent"

import edm.qml.ui 1.0

Window {
    id: mainWindow
    width: 800
    height: 500
    visible: true
    title: Constants.projectName

    // 显式赋值 flags 会覆盖默认窗口提示位：需保留 MinimizeButtonHint 与 SystemMenuHint，
    // 否则 Windows 不加 WS_MINIMIZEBOX/WS_SYSMENU，任务栏点击无法最小化
    flags: Qt.Window | Qt.FramelessWindowHint | Qt.WindowMinimizeButtonHint | Qt.WindowSystemMenuHint

    color: Constants.windowBase

    // 绘制自定义标题栏
    Rectangle {
        id: titlebar
        width: parent.width
        height: 48
        color: "transparent"

        // 当鼠标左键按下时，同步开启窗口移动
        MouseArea {
            anchors.fill: parent
            onPressed: mouse => mainWindow.startSystemMove()
        }

        // 标题
        Text {
            text: Constants.projectName
            font.family: Constants.fontFamily
            font.pixelSize: Constants.fontSizeBody
            font.bold: true // 加粗
            color: Constants.textPrimary
            anchors.left: parent.left // 左对齐
            anchors.leftMargin: 16 // 外边距
            anchors.verticalCenter: parent.verticalCenter // 水平对齐
        }

        // 行布局(水平)
        Row {
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom

            // 命令面板
            Button {
                id: btnPalette
                width: titlebar.height
                height: titlebar.height
                flat: true
                background: Rectangle {
                    color: btnPalette.hovered ? Constants.navHover : "transparent"
                }
                contentItem: Text {
                    text: "" // key_command
                    font.family: Constants.iconFontFamily
                    font.pixelSize: 14
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: Constants.textPrimary
                }
                onClicked: commandPalette.toggle()
            }

            // 功能区与窗口操作的分隔符
            Rectangle {
                width: 1
                height: 20
                anchors.verticalCenter: parent.verticalCenter
                color: Constants.borderSubtle
            }

            // 最小化
            Button {
                id: btnMin
                width: titlebar.height
                height: titlebar.height
                flat: true
                background: Rectangle {
                    color: btnMin.hovered ? "#E0E0E0" : "transparent"
                }
                contentItem: Text {
                    text: "\uEBD1" // subtract
                    font.family: Constants.iconFontFamily
                    font.pixelSize: 12
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: Constants.textPrimary
                }
                onClicked: mainWindow.showMinimized()
            }

            // 关闭程序
            Button {
                id: btnClose
                width: titlebar.height
                height: titlebar.height
                flat: true
                background: Rectangle {
                    color: btnClose.hovered ? Constants.danger : "transparent"
                }
                contentItem: Text {
                    text: "\uF36A" // dismiss
                    font.family: Constants.iconFontFamily
                    font.pixelSize: 14
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: btnClose.hovered ? Constants.bgContent : Constants.textPrimary
                }
                onClicked: AppController.minimizeToTray()
            }
        }
    }

    // 主窗口内容布局
    Row {
        id: contentContainer
        anchors.top: titlebar.bottom
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        spacing: 0

        // 侧边栏
        Rectangle {
            id: sidebar
            width: 160
            height: parent.height
            color: Constants.sidebar

            // 侧边栏按钮元素
            Item {
                id: sidebarContent
                anchors.fill: parent
                anchors.margins: 12

                ButtonGroup {
                    id: navGroup
                }

                // 上半部分
                Column {
                    id: topNavColumn
                    spacing: 4
                    anchors.top: parent.top
                    anchors.left: parent.left
                    anchors.right: parent.right

                    NavButton {
                        text: qsTr("任务列表")
                        iconText: "\uf151"
                        checked: true // 默认选中任务列表
                        targetGroup: navGroup
                        viewIndex: 0
                        onClicked: viewStack.currentIndex = viewIndex
                    }

                    NavButton {
                        text: qsTr("插件中心")
                        iconText: "\uf134"
                        targetGroup: navGroup
                        viewIndex: 1
                        onClicked: viewStack.currentIndex = viewIndex
                    }
                }

                // 固定底部
                Column {
                    id: bottomNavColumn
                    anchors.bottom: parent.bottom
                    anchors.left: parent.left
                    anchors.right: parent.right
                    spacing: 4

                    // 分割线
                    Rectangle {
                        height: 1
                        anchors.left: parent.left
                        anchors.right: parent.right
                        color: Constants.borderSubtle
                    }

                    NavButton {
                        text: qsTr("下载设置")
                        iconText: "\uf6aa"
                        targetGroup: navGroup
                        viewIndex: 2
                        onClicked: viewStack.currentIndex = viewIndex
                    }
                }
            }
        }

        // 内容区
        Rectangle {
            id: centerContentView
            height: parent.height
            width: parent.width - sidebar.width // 吃满剩余空间
            topLeftRadius: Constants.radiusWindow
            color: Constants.windowSecondaryBase
            border.width: 1
            border.color: Constants.borderSubtle

            Item {
                anchors.fill: parent
                anchors.margins: Constants.marginStandard // 内边距

                StackLayout {
                    id: viewStack
                    anchors.fill: parent
                    currentIndex: 0

                    Loader {
                        id: taskViewLoader
                        asynchronous: true
                        source: Qt.resolvedUrl("./views/TaskListView.qml")
                    }

                    Loader {
                        id: pluginViewLoader
                        asynchronous: true
                        source: Qt.resolvedUrl("./views/ExtensionView.qml")
                    }

                    Loader {
                        id: settingsViewLoader
                        asynchronous: true
                        source: Qt.resolvedUrl("./views/SettingsView.qml")
                    }
                }
            }
        }
    }

    // 虚拟控制台窗口（挂在根级，切换视图不影响其存活；数据按脚本切换）
    ConsoleWindow {
        id: consoleWindow
    }

    // 命令面板：Ctrl+Shift+P 或标题栏按钮呼出，Esc 或点击遮罩关闭
    CommandPalette {
        id: commandPalette
        parent: Overlay.overlay
    }

    Shortcut {
        sequences: ["Ctrl+Shift+P"]
        context: Qt.WindowShortcut
        onActivated: commandPalette.toggle()
    }

    Shortcut {
        sequences: ["Esc"]
        enabled: commandPalette.visible
        onActivated: commandPalette.close()
    }

    Connections {
        target: AppController
        function onNewTaskRequested() {
            globalNewTaskDialog.open();
        }
        function onClearAllTasksRequested() {
            globalClearTasksDialog.open();
        }
        function onConsoleOpenRequested(name, version) {
            consoleWindow.openFor(name, version);
        }
    }

    // 全局操作失败提示条：任务操作已改为后台线程执行，失败必须让用户看见，不能再静默
    Rectangle {
        id: errorToast
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 24
        width: Math.min(parent.width - 48, errorText.implicitWidth + 32)
        height: errorText.implicitHeight + 20
        radius: Constants.radiusCard
        color: Constants.bgContent
        border.color: Constants.danger
        border.width: 1
        visible: false
        z: 200

        property string message: ""

        function show(msg) {
            if (!msg || msg === "")
                return;
            message = msg;
            visible = true;
            errorToastTimer.restart();
        }

        FluText {
            id: errorText
            anchors.centerIn: parent
            width: parent.width - 24
            color: Constants.danger
            text: errorToast.message
            wrapMode: Text.WrapAnywhere
        }

        Timer {
            id: errorToastTimer
            interval: 5000
            onTriggered: errorToast.visible = false
        }
    }

    Connections {
        target: TaskListModel
        function onTaskActionError(action, taskId, message) {
            errorToast.show(message);
        }
        function onCreateTaskError(url, message) {
            errorToast.show(message);
        }
    }

    // 全局控件
    NewTaskDialog {
        id: globalNewTaskDialog
        parent: contentContainer
    }
    TaskDetailDrawer {
        id: globalTaskDetailDrawer
        parent: centerContentView
        height: contentContainer.height
        width: 280
        z: 100
    }
    DeleteTaskDialog {
        id: globalDeleteTaskDialog
        parent: contentContainer
    }
    TaskSettingsDialog {
        id: globalTaskSettingsDialog
        parent: contentContainer
    }
    ClearTasksDialog {
        id: globalClearTasksDialog
        parent: contentContainer
    }
    UnInstallExtensionDialog {
        id: globalUninstallDialog
        parent: contentContainer
    }

    Connections {
        target: taskViewLoader.item
        ignoreUnknownSignals: true
        function onTaskSelected(taskId) {
            globalTaskDetailDrawer.currentTaskId = taskId;
            globalTaskDetailDrawer.open();
        }
        function onShowNewTaskDialog() {
            globalNewTaskDialog.open();
        }
        function onShowDeleteTaskDialog(taskId) {
            globalDeleteTaskDialog.taskId = taskId;
            globalDeleteTaskDialog.open();
        }
        function onShowTaskSettingsDialog(taskId) {
            globalTaskSettingsDialog.taskId = taskId;
            globalTaskSettingsDialog.open();
        }
    }
    Connections {
        target: pluginViewLoader.item
        ignoreUnknownSignals: true
        function onShowUninstallPluginDialog(name, dirPath) {
            globalUninstallDialog.pluginName = name;
            globalUninstallDialog.dirPath = dirPath;
            globalUninstallDialog.open();
        }
    }
    Connections {
        target: globalDeleteTaskDialog
        function onConfirmed(taskId, deleteFiles) {
            TaskListModel.deleteTask(taskId, deleteFiles);
        }
    }
    Connections {
        target: globalClearTasksDialog
        function onConfirmed(deleteFiles) {
            TaskListModel.deleteAllTasks(deleteFiles);
        }
    }
    Connections {
        target: globalUninstallDialog
        function onConfirmed(name) {
            ScriptManager.uninstallScript(name);
        }
    }
    Connections {
        target: ScriptManager
        function onScriptActionError(action, name, message) {
            errorToast.show(message);
        }
    }
}
