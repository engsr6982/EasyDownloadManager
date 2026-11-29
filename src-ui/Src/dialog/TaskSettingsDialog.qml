import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Templates as T
import ".."
import "../fluent"

import edm.qml.ui 1.0

FluPopup {
    id: root

    property int taskId: -1
    property var settings: ({})
    property string errorMessage: ""
    property int selectedCategory: 0

    // Fluent 层级颜色：画布底色之上，内容区面板与配置项 island 逐层提亮
    readonly property color layerStroke: Qt.rgba(0, 0, 0, 0.06)

    readonly property bool hasSettings: Object.keys(settings).length > 0
    // 非终态任务的下载目标已固定，只允许修改连接与请求参数
    readonly property bool isActive: settings.active === true
    readonly property bool isRunning: settings.state === "Running"

    width: Math.min(640, parent ? parent.width - 48 : 640)
    height: Math.min(parent ? parent.height - 48 : 560, 470)
    closePolicy: Popup.CloseOnEscape
    padding: 0

    // 背板用画布色调，内容区与配置项 island 在其上以颜色形成层级
    background: Item {
        Rectangle {
            id: bgPlate

            width: root.width
            height: root.height
            radius: Constants.radiusCard
            color: Constants.windowBase
            border.color: root.layerStroke
            border.width: 1
        }

        MultiEffect {
            source: bgPlate
            anchors.fill: bgPlate
            autoPaddingEnabled: true
            shadowEnabled: true
            shadowColor: Constants.bgShadowColor
            shadowBlur: Constants.bgShadowBlur
            shadowVerticalOffset: Constants.bgShadowVerticalOffset

            opacity: root.contentItem ? root.contentItem.opacity : 0.0
        }
    }

    onOpened: {
        loadSettings();
        root.selectedCategory = 0;
        saveButton.forceActiveFocus();
    }

    // 长文本与凭据不驻留在输入框
    onClosed: {
        urlInput.text = "";
        userAgentInput.text = "";
        cookieInput.text = "";
        headersInput.text = "";
        root.errorMessage = "";
    }

    function loadSettings() {
        root.settings = TaskListModel.taskSettings(root.taskId);
        root.errorMessage = "";

        if (!root.hasSettings) {
            root.errorMessage = qsTr("未找到任务数据");
            return;
        }

        urlInput.text = root.settings.url || "";
        fileNameInput.text = root.settings.fileName || "";
        saveDirInput.text = root.settings.saveDir || "";
        userAgentInput.text = root.settings.userAgent || "";
        refererInput.text = root.settings.referer || "";
        originInput.text = root.settings.origin || "";
        cookieInput.text = root.settings.cookie || "";
        headersInput.text = root.settings.customHeaders || "";
        pageUrlInput.text = root.settings.pageUrl || "";
        pageTitleInput.text = root.settings.pageTitle || "";
        bandLimitInput.text = String(root.settings.bandLimit || 0);
        proxySwitch.checked = root.settings.useProxy === true;
        resumeCheck.checked = true;

        var counts = SettingsModel.threadCounts;
        var index = counts.indexOf(root.settings.threadCount);
        threadCombo.currentIndex = index >= 0 ? index : counts.indexOf(8);
    }

    function stateText(state) {
        switch (state) {
        case "Pending": return qsTr("等待中");
        case "Preparing": return qsTr("准备中");
        case "Running": return qsTr("下载中");
        case "Paused": return qsTr("已暂停");
        case "Finished": return qsTr("已完成");
        case "Failed": return qsTr("失败");
        case "Canceled": return qsTr("已取消");
        default: return "N/A";
        }
    }

    function stateColor(state) {
        switch (state) {
        case "Pending":
        case "Preparing":
        case "Running": return Constants.accentPrimary;
        case "Paused": return Constants.warning;
        case "Finished": return Constants.success;
        case "Failed": return Constants.danger;
        default: return Constants.textSecondary;
        }
    }

    function validate() {
        var invalidField = null;
        var invalidInput = null;

        function mark(field, input, message) {
            field.errorText = message;
            if (message !== "" && invalidField === null) {
                invalidField = field;
                invalidInput = input;
            }
        }

        mark(urlField, urlInput, urlInput.text.trim() === "" ? qsTr("下载链接不能为空") : "");
        mark(fileNameField, fileNameInput, fileNameInput.text.trim() === "" ? qsTr("文件名不能为空") : "");
        mark(saveDirField, saveDirInput, saveDirInput.text.trim() === "" ? qsTr("保存目录不能为空") : "");

        var headersText = headersInput.text.trim();
        var headersMessage = "";
        if (headersText !== "") {
            try {
                var parsed = JSON.parse(headersText);
                if (parsed === null || typeof parsed !== "object" || Array.isArray(parsed))
                    headersMessage = qsTr("自定义请求头必须是 JSON 对象");
            } catch (error) {
                headersMessage = qsTr("自定义请求头不是合法的 JSON");
            }
        }
        mark(headersField, headersInput, headersMessage);

        if (invalidField !== null) {
            // 出错字段可能不在当前分类页，先切换到对应页再聚焦
            root.selectedCategory = invalidField.page;
            invalidInput.forceActiveFocus();
            return false;
        }
        return true;
    }

    function save() {
        root.errorMessage = "";
        if (!validate())
            return;
        var bandText = bandLimitInput.text.trim();
        var bandLimit = bandText === "" ? 0 : Number(bandText);
        if (!Number.isInteger(bandLimit) || bandLimit < 0) {
            root.errorMessage = qsTr("带宽限制必须是非负整数，0 表示不限制");
            return;
        }

        var payload = {
            "url": urlInput.text.trim(),
            "fileName": fileNameInput.text.trim(),
            "saveDir": saveDirInput.text.trim(),
            "userAgent": userAgentInput.text,
            "pageUrl": pageUrlInput.text.trim(),
            "pageTitle": pageTitleInput.text.trim(),
            "customHeaders": headersInput.text.trim(),
            "origin": originInput.text.trim(),
            "referer": refererInput.text.trim(),
            "cookie": cookieInput.text,
            "bandLimit": bandLimit,
            "threadCount": Number(threadCombo.currentText),
            "useProxy": proxySwitch.checked
        };

        if (TaskListModel.updateTaskSettings(root.taskId, payload, resumeCheck.checked))
            root.close();
    }

    // 左侧分类导航项：hover 与选中以白色 island 层级表达，图标与文本成组水平居中
    component CategoryItem: T.Button {
        id: navItem

        property string iconText: ""

        height: 36
        hoverEnabled: true
        padding: 0
        leftPadding: 13
        rightPadding: 12
        Layout.fillWidth: true

        background: Rectangle {
            radius: Constants.radiusControl
            color: navItem.pressed ? Constants.standardHover
                 : navItem.checked ? Constants.bgContent
                 : navItem.hovered ? Qt.alpha(Constants.bgContent, 0.55)
                 : "transparent"

            FluIndicator {
                active: navItem.checked
                anchors.left: parent.left
                anchors.leftMargin: 2
                anchors.verticalCenter: parent.verticalCenter
            }
        }

        contentItem: Item {
            Row {
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                spacing: Constants.itemSpacing

                Text {
                    text: navItem.iconText
                    font.family: Constants.iconFontFamily
                    font.pixelSize: Constants.iconFontSize
                    color: navItem.checked ? Constants.accentPrimary : Constants.textSecondary
                    anchors.verticalCenter: parent.verticalCenter
                }

                Text {
                    text: navItem.text
                    font.family: Constants.fontFamily
                    font.pixelSize: Constants.fontSizeBody
                    color: Constants.textPrimary
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }
    }

    // 配置项 island（控件整行居下）：标题与描述居左，右侧动作区放置复制与打开按钮
    component FieldCard: Rectangle {
        id: field

        property string label: ""
        property string description: ""
        property string errorText: ""
        property string copyText: ""
        property bool openable: false
        property int page: -1

        default property alias contentData: controlRow.data

        Layout.fillWidth: true
        implicitHeight: fieldColumn.implicitHeight + 24

        radius: Constants.radiusCard
        color: Constants.bgContent
        border.color: Constants.borderCard
        border.width: 1

        ColumnLayout {
            id: fieldColumn

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 12
            spacing: 6

            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    FluText {
                        text: field.label
                        font.bold: true
                        Layout.fillWidth: true
                    }

                    FluText {
                        text: field.description
                        visible: text !== ""
                        isSecondary: true
                        Layout.fillWidth: true
                    }
                }

                Row {
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 4

                    FluIconButton {
                        text: "\uF32C" // copy
                        enabled: field.copyText !== ""
                        onClicked: AppController.copyToClipboard(field.copyText)
                    }

                    FluIconButton {
                        visible: field.openable
                        enabled: field.copyText !== ""
                        text: "\uF45A" // ic_fluent_globe_20_regular
                        onClicked: Qt.openUrlExternally(field.copyText)
                    }
                }
            }

            RowLayout {
                id: controlRow

                Layout.fillWidth: true
                spacing: Constants.itemSpacing
            }

            FluText {
                text: field.errorText
                visible: text !== ""
                color: Constants.danger
                font.pixelSize: Constants.fontSizeSecondary
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                elide: Text.ElideNone
            }
        }
    }

    // 配置项 island（控件居右）：标题与描述居左，控件居右，左右分割
    component FieldRow: Rectangle {
        id: rowField

        property string label: ""
        property string description: ""
        property string errorText: ""
        property int page: -1

        default property alias contentData: actionRow.data

        Layout.fillWidth: true
        implicitHeight: rowColumn.implicitHeight + 24

        radius: Constants.radiusCard
        color: Constants.bgContent
        border.color: Constants.borderCard
        border.width: 1

        ColumnLayout {
            id: rowColumn

            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 12
            spacing: 4

            RowLayout {
                Layout.fillWidth: true
                spacing: Constants.itemSpacing

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2

                    FluText {
                        text: rowField.label
                        font.bold: true
                        Layout.fillWidth: true
                    }

                    FluText {
                        text: rowField.description
                        visible: text !== ""
                        isSecondary: true
                        Layout.fillWidth: true
                    }
                }

                RowLayout {
                    id: actionRow

                    spacing: Constants.itemSpacing
                    Layout.alignment: Qt.AlignVCenter
                }
            }

            FluText {
                text: rowField.errorText
                visible: text !== ""
                color: Constants.danger
                font.pixelSize: Constants.fontSizeSecondary
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                elide: Text.ElideNone
            }
        }
    }

    Item {
        anchors.fill: parent
        clip: true

        ColumnLayout {
            anchors.fill: parent
            spacing: 0

            // 标题区：指示器与主标题居左，文件名以说明文字辅助，徽章居右
            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: 16
                Layout.rightMargin: 16
                Layout.topMargin: 16
                Layout.bottomMargin: 8
                spacing: Constants.itemSpacing

                FluIndicator {
                    active: true
                    animate: false
                }

                FluText {
                    text: qsTr("任务设置")
                    isTitle: true
                    font.bold: true
                }

                FluText {
                    visible: root.hasSettings
                    text: root.settings.fileName || root.settings.url || ""
                    isSecondary: true
                    Layout.fillWidth: true
                    elide: Text.ElideMiddle
                }

                Item {
                    visible: !root.hasSettings
                    Layout.fillWidth: true
                }

                Rectangle {
                    visible: root.hasSettings
                    implicitWidth: stateBadgeText.implicitWidth + 14
                    implicitHeight: 22
                    radius: height / 2
                    color: Qt.alpha(root.stateColor(root.settings.state), 0.12)
                    border.color: Qt.alpha(root.stateColor(root.settings.state), 0.25)
                    border.width: 1

                    FluText {
                        id: stateBadgeText
                        anchors.centerIn: parent
                        text: root.stateText(root.settings.state)
                        color: root.stateColor(root.settings.state)
                        font.pixelSize: Constants.fontSizeSecondary
                    }
                }
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                ColumnLayout {
                    id: navColumn
                    anchors.left: parent.left
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 12
                    width: 118
                    spacing: 2

                    CategoryItem {
                        iconText: "\uF4E4" // ic_fluent_link_20_regular
                        text: qsTr("下载目标")
                        checked: root.selectedCategory === 0
                        onClicked: root.selectedCategory = 0
                    }

                    CategoryItem {
                        iconText: "\uF45A" // ic_fluent_globe_20_regular
                        text: qsTr("连接参数")
                        checked: root.selectedCategory === 1
                        onClicked: root.selectedCategory = 1
                    }

                    CategoryItem {
                        iconText: "\uF2EF" // ic_fluent_code_20_regular
                        text: qsTr("请求参数")
                        checked: root.selectedCategory === 2
                        onClicked: root.selectedCategory = 2
                    }

                    CategoryItem {
                        iconText: "\uF747" // ic_fluent_tab_desktop_20_regular
                        text: qsTr("来源信息")
                        checked: root.selectedCategory === 3
                        onClicked: root.selectedCategory = 3
                    }

                    Item {
                        Layout.fillHeight: true
                    }
                }

                ColumnLayout {
                    id: contentColumn
                    anchors.left: navColumn.right
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 12
                    anchors.rightMargin: 12
                    spacing: 8

                    // InfoBar 式错误提示
                    Rectangle {
                        Layout.fillWidth: true
                        implicitHeight: errorRow.implicitHeight + 16
                        radius: Constants.radiusControl
                        color: Qt.alpha(Constants.danger, 0.06)
                        border.color: Qt.alpha(Constants.danger, 0.25)
                        border.width: 1
                        visible: root.errorMessage !== ""

                        RowLayout {
                            id: errorRow

                            anchors.fill: parent
                            anchors.leftMargin: 12
                            anchors.rightMargin: 8
                            spacing: Constants.itemSpacing

                            Text {
                                text: "\uF3F1" // ic_fluent_error_circle_20_regular
                                font.family: Constants.iconFontFamily
                                font.pixelSize: Constants.iconFontSize
                                color: Constants.danger
                            }

                            FluText {
                                id: errorText
                                text: root.errorMessage
                                color: Constants.danger
                                Layout.fillWidth: true
                                wrapMode: Text.Wrap
                                elide: Text.ElideNone
                            }

                            FluIconButton {
                                text: "\uF36A" // ic_fluent_dismiss_24_regular
                                onClicked: root.errorMessage = ""
                            }
                        }
                    }

                    // 内容区面板：与画布底色形成第一层颜色区分
                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        radius: Constants.radiusCard
                        color: Constants.windowSecondaryBase

                        ColumnLayout {
                            anchors.fill: parent
                            anchors.margins: 8
                            spacing: 8

                            StackLayout {
                                Layout.fillWidth: true
                                Layout.fillHeight: true
                                currentIndex: root.selectedCategory

                                // 下载
                                ScrollView {
                                    id: downloadScroll
                                    contentWidth: availableWidth
                                    clip: true

                                    ColumnLayout {
                                        width: downloadScroll.availableWidth
                                        spacing: 8

                                        FieldCard {
                                            id: urlField
                                            label: qsTr("下载链接")
                                            description: qsTr("资源的 HTTP/HTTPS 地址")
                                            copyText: urlInput.text
                                            page: 0

                                            FluTextArea {
                                                id: urlInput
                                                Layout.fillWidth: true
                                                enabled: !root.isActive
                                                placeholderText: "https://"
                                                onTextChanged: urlField.errorText = ""
                                            }
                                        }

                                        FieldRow {
                                            id: fileNameField
                                            label: qsTr("文件名")
                                            description: qsTr("保存到磁盘的文件名")
                                            page: 0

                                            FluTextField {
                                                id: fileNameInput
                                                width: 180
                                                implicitHeight: 32
                                                enabled: !root.isActive
                                                onTextChanged: fileNameField.errorText = ""
                                            }
                                        }

                                        FieldRow {
                                            id: saveDirField
                                            label: qsTr("保存目录")
                                            description: qsTr("文件保存的文件夹")
                                            page: 0

                                            FluTextField {
                                                id: saveDirInput
                                                width: 180
                                                implicitHeight: 32
                                                enabled: !root.isActive
                                                onTextChanged: saveDirField.errorText = ""
                                            }

                                            FluIconButton {
                                                text: "\uF419" // ic_fluent_folder_open_20_regular
                                                enabled: !root.isActive
                                                onClicked: saveDirPicker.open()
                                            }
                                        }

                                        Item {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 2
                                        }
                                    }
                                }

                                // 连接
                                ScrollView {
                                    id: connectScroll
                                    contentWidth: availableWidth
                                    clip: true

                                    ColumnLayout {
                                        width: connectScroll.availableWidth
                                        spacing: 8

                                        FieldRow {
                                            label: qsTr("下载线程数")
                                            description: qsTr("单个任务的并发连接数")

                                            FluComboBox {
                                                id: threadCombo
                                                width: 140
                                                implicitHeight: 32
                                                enabled: !root.isActive
                                                model: SettingsModel.threadCounts
                                            }
                                        }

                                        FieldRow {
                                            label: qsTr("带宽限制")
                                            description: qsTr("限制单任务速度，KB/s，0 为不限")

                                            FluTextField {
                                                id: bandLimitInput
                                                width: 140
                                                implicitHeight: 32
                                                validator: IntValidator {
                                                    bottom: 0
                                                }
                                            }
                                        }

                                        FieldRow {
                                            label: qsTr("使用代理")
                                            description: qsTr("通过全局代理服务器下载")

                                            FluSwitch {
                                                id: proxySwitch
                                                showText: false
                                            }
                                        }

                                        Item {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 2
                                        }
                                    }
                                }

                                // 请求参数
                                ScrollView {
                                    id: requestScroll
                                    contentWidth: availableWidth
                                    clip: true

                                    ColumnLayout {
                                        width: requestScroll.availableWidth
                                        spacing: 8

                                        FieldCard {
                                            label: qsTr("User-Agent")
                                            description: qsTr("随请求发送的客户端标识")
                                            copyText: userAgentInput.text

                                            FluTextField {
                                                id: userAgentInput
                                                Layout.fillWidth: true
                                                implicitHeight: 32
                                            }
                                        }

                                        FieldCard {
                                            label: qsTr("Referer")
                                            description: qsTr("请求来源页地址")
                                            copyText: refererInput.text

                                            FluTextField {
                                                id: refererInput
                                                Layout.fillWidth: true
                                                implicitHeight: 32
                                            }
                                        }

                                        FieldCard {
                                            label: qsTr("Origin")
                                            description: qsTr("请求来源站点")
                                            copyText: originInput.text

                                            FluTextField {
                                                id: originInput
                                                Layout.fillWidth: true
                                                implicitHeight: 32
                                            }
                                        }

                                        FieldCard {
                                            label: qsTr("Cookie")
                                            description: qsTr("会话凭据，留空则不发送")
                                            copyText: cookieInput.text

                                            FluTextField {
                                                id: cookieInput
                                                Layout.fillWidth: true
                                                implicitHeight: 32
                                                isPassword: true
                                            }
                                        }

                                        FieldCard {
                                            id: headersField
                                            label: qsTr("自定义请求头")
                                            description: qsTr("JSON 对象，随每个分片请求发送")
                                            copyText: headersInput.text
                                            page: 2

                                            FluTextArea {
                                                id: headersInput
                                                Layout.fillWidth: true
                                                placeholderText: "{\"Authorization\": \"Bearer token\"}"
                                                onTextChanged: headersField.errorText = ""
                                            }
                                        }

                                        Item {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 2
                                        }
                                    }
                                }

                                // 来源
                                ScrollView {
                                    id: sourceScroll
                                    contentWidth: availableWidth
                                    clip: true

                                    ColumnLayout {
                                        width: sourceScroll.availableWidth
                                        spacing: 8

                                        FieldCard {
                                            label: qsTr("来源页面")
                                            description: qsTr("触发下载的页面地址")
                                            copyText: pageUrlInput.text
                                            openable: true

                                            FluTextField {
                                                id: pageUrlInput
                                                Layout.fillWidth: true
                                                implicitHeight: 32
                                            }
                                        }

                                        FieldRow {
                                            label: qsTr("页面标题")
                                            description: qsTr("来源页面的显示标题")

                                            FluTextField {
                                                id: pageTitleInput
                                                width: 180
                                                implicitHeight: 32
                                            }
                                        }

                                        Item {
                                            Layout.fillWidth: true
                                            Layout.preferredHeight: 2
                                        }
                                    }
                                }
                            }

                            FluCheckBox {
                                id: resumeCheck
                                visible: root.isRunning
                                text: qsTr("保存后继续下载")
                                checked: true
                            }
                        }
                    }
                }
            }

            // 底部命令区：命令按钮右对齐
            Item {
                Layout.fillWidth: true
                Layout.leftMargin: 16
                Layout.rightMargin: 16
                Layout.topMargin: 8
                Layout.bottomMargin: 12
                implicitHeight: 32

                Row {
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    layoutDirection: Qt.RightToLeft
                    spacing: Constants.itemSpacing

                    FluButton {
                        id: saveButton
                        text: qsTr("保存")
                        isAccent: true
                        width: 96
                        height: 32
                        enabled: root.hasSettings
                        onClicked: root.save()
                    }

                    FluButton {
                        text: qsTr("取消")
                        width: 96
                        height: 32
                        onClicked: root.close()
                    }
                }
            }
        }
    }

    FolderDialog {
        id: saveDirPicker
        title: qsTr("请选择文件保存路径")
        onAccepted: saveDirInput.text = AppController.removeFileUrlPrefix(selectedFolder)
    }

    Connections {
        target: TaskListModel

        function onTaskActionError(action, taskId, message) {
            if (action === "update" && taskId === root.taskId && root.opened)
                root.errorMessage = message;
        }
    }
}
