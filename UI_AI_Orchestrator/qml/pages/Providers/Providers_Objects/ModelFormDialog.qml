import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: dialog

    required property var hostWindow
    required property var colors

    property string providerId: ""
    property bool editMode: false
    // Internal DB model id (stable primary key) - only meaningful/used in
    // editMode, never shown in the form itself (the "Model ID" field below
    // is the provider's own apiModelId, a separate editable string).
    property string editingModelId: ""

    // L4-h C1: the user's permission for agent tools on the SAVED model being edited. The page gives all three, live: the Backend's ready
    // admission map of editingModelId (null while the model or the catalog read is missing), the model identifier as SAVED, and the immutable
    // readiness of the runtime composition. The form stores no copy and runs no rule of its own.
    property var admission: null
    property string storedApiModelId: ""
    property bool agentAdmissionAvailable: false
    // The two intents; the page owns the one command. Neither is ever emitted by opening, prefilling, Save or Cancel.
    signal agentAdmissionGrantRequested(string modelId)
    signal agentAdmissionRevokeRequested(string modelId)

    signal modelAccepted(string providerId,
                         string modelId,
                         string name,
                         string contextLabel,
                         string maxOutputTokens,
                         string inputPrice,
                         string outputPrice)
    signal modelEditAccepted(string modelId,
                             string apiModelId,
                             string name,
                             string contextLabel,
                             string maxOutputTokens,
                             string inputPrice,
                             string outputPrice)

    anchors.centerIn: parent
    width: Math.min(parent ? parent.width - hostWindow.dp(32) : hostWindow.dp(500),
                    hostWindow.dp(500))
    // Taller content scrolls inside the dialog (Save / Cancel are the footer and stay in view); a compact window never clips the dialog.
    height: Math.min(implicitHeight, parent ? parent.height - hostWindow.dp(32) : implicitHeight)
    modal: true
    standardButtons: Dialog.NoButton

    function decimalPrice(micros) {
        let value = (Number(micros || 0) / 1000000).toFixed(6)
        value = value.replace(/0+$/, "").replace(/\.$/, "")
        return value.length > 0 ? value : "0"
    }

    function openForProvider(targetProviderId) {
        editMode = false
        editingModelId = ""
        providerId = targetProviderId
        modelIdField.clear()
        nameField.clear()
        contextField.text = "128K"
        maxOutputField.text = "4096"
        inputPriceField.text = "0.00"
        outputPriceField.text = "0.00"
        open()
    }

    function openForEdit(modelData) {
        editMode = true
        editingModelId = modelData.modelId
        providerId = modelData.providerId
        modelIdField.text = modelData.apiModelId
        nameField.text = modelData.name
        contextField.text = String(modelData.contextWindowTokens || 0)
        maxOutputField.text = String(modelData.maxOutputTokens || 0)
        inputPriceField.text = decimalPrice(modelData.inputPriceMicros)
        outputPriceField.text = decimalPrice(modelData.outputPriceMicros)
        open()
    }

    onOpened: modelIdField.forceActiveFocus()

    background: Rectangle {
        radius: dialog.colors.cornerRadiusMedium
        color: dialog.colors.popupBackground
        border.width: 1
        border.color: dialog.colors.border
    }

    header: Rectangle {
        implicitHeight: dialog.hostWindow.dp(50)
        color: dialog.colors.surfaceAlternative

        Text {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: dialog.hostWindow.dp(18)
            anchors.rightMargin: dialog.hostWindow.dp(18)
            text: dialog.editMode ? qsTr("Edit model") : qsTr("Add model")
            color: dialog.colors.textPrimary
            font.pixelSize: dialog.hostWindow.dp(15)
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }

        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 1
            color: dialog.colors.separator
        }
    }

    contentItem: Flickable {
        id: scroller
        objectName: "modelFormScroller"
        clip: true
        implicitHeight: formColumn.implicitHeight
        contentWidth: width
        contentHeight: formColumn.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.VerticalFlick

        ScrollBar.vertical: ScrollBar {
            policy: scroller.contentHeight > scroller.height ? ScrollBar.AlwaysOn : ScrollBar.AlwaysOff
        }

    ColumnLayout {
        id: formColumn
        width: scroller.width
        spacing: dialog.hostWindow.dp(10)

        Text { text: qsTr("Model ID"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: dialog.hostWindow.dp(36)
            radius: dialog.colors.cornerRadiusSmall
            color: dialog.colors.inputBackground
            border.width: modelIdField.activeFocus ? 1 : 0
            border.color: dialog.colors.inputBorderFocused
            Text { anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); text: "model-id"; visible: modelIdField.text.length === 0 && !modelIdField.activeFocus; color: dialog.colors.textMuted; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: Text.AlignVCenter }
            TextInput { id: modelIdField; objectName: "modelIdField"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true }
        }

        Text { text: qsTr("Display name"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: dialog.hostWindow.dp(36)
            radius: dialog.colors.cornerRadiusSmall
            color: dialog.colors.inputBackground
            border.width: nameField.activeFocus ? 1 : 0
            border.color: dialog.colors.inputBorderFocused
            Text { anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); text: qsTr("Model name"); visible: nameField.text.length === 0 && !nameField.activeFocus; color: dialog.colors.textMuted; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: Text.AlignVCenter }
            TextInput { id: nameField; objectName: "modelNameField"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: dialog.hostWindow.dp(10)

            ColumnLayout {
                Layout.fillWidth: true
                spacing: dialog.hostWindow.dp(5)
                Text { text: qsTr("Context window"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: dialog.hostWindow.dp(36)
                    radius: dialog.colors.cornerRadiusSmall
                    color: dialog.colors.inputBackground
                    border.width: contextField.activeFocus ? 1 : 0
                    border.color: dialog.colors.inputBorderFocused
                    TextInput { id: contextField; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: dialog.hostWindow.dp(5)
                Text { text: qsTr("Max output"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: dialog.hostWindow.dp(36)
                    radius: dialog.colors.cornerRadiusSmall
                    color: dialog.colors.inputBackground
                    border.width: maxOutputField.activeFocus ? 1 : 0
                    border.color: dialog.colors.inputBorderFocused
                    TextInput { id: maxOutputField; objectName: "modelMaxOutputField"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true; validator: IntValidator { bottom: 1 } }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: dialog.hostWindow.dp(5)
                Text { text: qsTr("Input / 1M"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: dialog.hostWindow.dp(36)
                    radius: dialog.colors.cornerRadiusSmall
                    color: dialog.colors.inputBackground
                    border.width: inputPriceField.activeFocus ? 1 : 0
                    border.color: dialog.colors.inputBorderFocused

                    TextInput {
                        id: inputPriceField
                        anchors.fill: parent
                        anchors.leftMargin: dialog.hostWindow.dp(11)
                        anchors.rightMargin: dialog.hostWindow.dp(11)
                        color: dialog.colors.textPrimary
                        font.pixelSize: dialog.hostWindow.dp(11)
                        verticalAlignment: TextInput.AlignVCenter
                        selectByMouse: true
                        validator: DoubleValidator { bottom: 0 }
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: dialog.hostWindow.dp(5)
                Text { text: qsTr("Output / 1M"); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(11); font.weight: Font.Medium }
                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: dialog.hostWindow.dp(36)
                    radius: dialog.colors.cornerRadiusSmall
                    color: dialog.colors.inputBackground
                    border.width: outputPriceField.activeFocus ? 1 : 0
                    border.color: dialog.colors.inputBorderFocused

                    TextInput {
                        id: outputPriceField
                        anchors.fill: parent
                        anchors.leftMargin: dialog.hostWindow.dp(11)
                        anchors.rightMargin: dialog.hostWindow.dp(11)
                        color: dialog.colors.textPrimary
                        font.pixelSize: dialog.hostWindow.dp(11)
                        verticalAlignment: TextInput.AlignVCenter
                        selectByMouse: true
                        validator: DoubleValidator { bottom: 0 }
                    }
                }
            }
        }

        // L9-2: plain explanations of the two numbers above (always visible, not only a tooltip) and, in Add only, the next step to a permission.
        // None of them changes a value, a validation or a permission.
        Text {
            objectName: "modelContextHelpText"
            Layout.fillWidth: true
            text: qsTr("This is the configured context size, not a measured server setting. For a local server, check its configured context separately.")
            textFormat: Text.PlainText
            color: dialog.colors.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(10)
        }
        Text {
            objectName: "modelMaxOutputHelpText"
            Layout.fillWidth: true
            text: qsTr("This is the configured reply budget. Run roles and limits may change the requested budget. If the limit is reached, the reply can stop early.")
            textFormat: Text.PlainText
            color: dialog.colors.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(10)
        }
        Text {
            objectName: "modelAddAdmissionNextStep"
            Layout.fillWidth: true
            visible: !dialog.editMode
            text: qsTr("After saving, open Edit model and allow agent tools before using this model in a Run.")
            textFormat: Text.PlainText
            color: dialog.colors.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(10)
        }

        Text {
            visible: dialog.editMode
            text: qsTr("Agent tools")
            color: dialog.colors.textPrimary
            font.pixelSize: dialog.hostWindow.dp(11)
            font.weight: Font.Medium
        }
        // Only an EXISTING model has a permission: a new model starts without one, and it is allowed after it is saved and reopened.
        ModelAgentAdmissionPanel {
            id: admissionPanel
            objectName: "modelFormAdmissionPanel"
            visible: dialog.editMode
            Layout.fillWidth: true
            hostWindow: dialog.hostWindow
            colors: dialog.colors
            admission: dialog.admission
            runtimeAvailable: dialog.agentAdmissionAvailable
            apiModelIdEdited: dialog.editMode && modelIdField.text !== dialog.storedApiModelId
            onGrantRequested: dialog.agentAdmissionGrantRequested(dialog.editingModelId)
            onRevokeRequested: dialog.agentAdmissionRevokeRequested(dialog.editingModelId)
        }
    }
    }

    // The buttons are the footer, so a taller form scrolls above them and they always stay reachable.
    footer: Item {
        implicitHeight: buttonRow.implicitHeight + dialog.hostWindow.dp(20)

        RowLayout {
            id: buttonRow
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.leftMargin: dialog.hostWindow.dp(18)
            anchors.rightMargin: dialog.hostWindow.dp(18)
            anchors.topMargin: dialog.hostWindow.dp(4)
            spacing: dialog.hostWindow.dp(8)

            Item { Layout.fillWidth: true }

            ProviderActionButton {
                objectName: "modelCancelButton"
                text: qsTr("Cancel")
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: dialog.reject()
            }

            ProviderActionButton {
                objectName: "modelSaveButton"
                text: dialog.editMode ? qsTr("Save changes") : qsTr("Add model")
                primary: true
                enabled: modelIdField.text.trim().length > 0
                         && nameField.text.trim().length > 0
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: {
                    if (dialog.editMode) {
                        dialog.modelEditAccepted(dialog.editingModelId,
                                                  modelIdField.text.trim(),
                                                  nameField.text.trim(),
                                                  contextField.text.trim(),
                                                  maxOutputField.text.trim(),
                                                  inputPriceField.text.trim(),
                                                  outputPriceField.text.trim())
                    } else {
                        dialog.modelAccepted(dialog.providerId,
                                             modelIdField.text.trim(),
                                             nameField.text.trim(),
                                             contextField.text.trim(),
                                             maxOutputField.text.trim(),
                                             inputPriceField.text.trim(),
                                             outputPriceField.text.trim())
                    }
                    dialog.accept()
                }
            }
        }
    }
}
