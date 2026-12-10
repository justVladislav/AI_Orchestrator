import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: dialog

    required property var hostWindow
    required property var colors

    property bool editMode: false
    property string providerId: ""
    // Edit only: the address text exactly as it was shown when the form was opened for THIS provider. It is set together
    // with the field in openForEdit and cleared by openForCreate, so it never carries over to another provider or to a
    // create form. A field that still equals it is an untouched address.
    property string originalBaseUrl: ""
    readonly property bool baseUrlUnchanged: editMode && baseUrlField.text === originalBaseUrl

    // L1-6d (design sections 76.4 and 84). OPTIONAL: a ProviderAddressAdvisor (the bridge's providerAddress). With null the form keeps
    // its earlier Save predicate, its earlier texts and its earlier submit byte for byte and shows neither the address hint nor the
    // Ollama preset. The advisor only HINTS: the decision of save stays in the C++ catalog controller and service.
    property var advisor: null
    // Edit only: the kind of the form as it was when it was opened for THIS provider (a snapshot, like originalBaseUrl); empty on create.
    property string originalKind: ""
    // true once the USER typed in the address field (TextInput.textEdited) or pressed the Ollama preset button. A programmatic load of
    // a snapshot or the automatic preset never sets it. Reset by every open.
    property bool addressTouched: false
    // true after the automatic preset was applied in this open: it happens at most once per open.
    property bool presetAutoApplied: false
    // true while openForCreate / openForEdit set the controls: no automatic preset may react to those intermediate changes.
    property bool initializing: false

    // One-to-one with the four items of the type combo (never parsed from the address or from a translated text).
    readonly property var kinds: ["openai", "openai_compatible", "anthropic", "local"]
    readonly property string currentKind: typeCombo.currentIndex >= 0 && typeCombo.currentIndex < kinds.length
                                          ? kinds[typeCombo.currentIndex] : ""

    // THE text the form sends to save: create trims it (JS String.trim()), edit sends the field exactly (NUL/Unicode included).
    // The same value goes to advisor.inspect and to providerAccepted.
    readonly property string submitText: editMode ? baseUrlField.text : baseUrlField.text.trim()

    // The advice is recomputed from the CURRENT kind, text, snapshot, mode and advisor; no copy of an older map is kept.
    readonly property var advice: advisor !== null && advisor !== undefined
                                  ? advisor.inspect(currentKind, submitText, originalKind, originalBaseUrl, editMode) : null

    readonly property bool nameOk: nameField.text.trim().length > 0
    readonly property bool textTrimmed: baseUrlField.text.trim().length > 0
    // Without an advisor: the earlier predicate. With one: the address part is the advisor's saveAllowed; D10 keeps a cloud kind from
    // being saved with an empty (create) or changed-to-empty address merely because C++ reports not_applicable.
    readonly property bool saveEnabled: advice === null
                                        ? nameOk && (baseUrlUnchanged || textTrimmed)
                                        : nameOk && advice.saveAllowed === true
                                          && (advice.status !== "not_applicable" || baseUrlUnchanged || textTrimmed)
    // L9-2: what the EMPTY address field shows as an example. It is only a display: it is never the value of the field and never saved. With
    // the advisor it follows the current kind (the Ollama preset for Local runtime); without one it is the earlier cloud example.
    readonly property string baseUrlPlaceholder: {
        if (advisor === null || advisor === undefined)
            return "https://api.example.com/v1"
        switch (currentKind) {
        case "local": return String(advisor.ollamaPreset)
        case "openai_compatible": return "http://localhost:<port>/v1"
        default: return "https://api.example.com/v1"
        }
    }
    readonly property bool presetAvailable: advisor !== null && advisor !== undefined
                                            && (currentKind === "local" || currentKind === "openai_compatible")

    signal providerAccepted(bool editMode,
                            string providerId,
                            string name,
                            string providerType,
                            string baseUrl,
                            string credential)

    anchors.centerIn: parent
    width: Math.min(parent ? parent.width - hostWindow.dp(32) : hostWindow.dp(540),
                    hostWindow.dp(540))
    // Taller content scrolls inside the dialog (the buttons below stay in view); a compact window never clips the dialog.
    height: Math.min(implicitHeight, parent ? parent.height - hostWindow.dp(32) : implicitHeight)
    modal: true
    standardButtons: Dialog.NoButton
    font.pixelSize: hostWindow.dp(12)

    // The explicit "Use Ollama address": a user edit (it marks the field touched); the advice is recomputed from the new text.
    function applyPreset() {
        if (advisor === null || advisor === undefined)
            return
        baseUrlField.text = advisor.ollamaPreset
        addressTouched = true
    }

    // Automatic preset: create + Local runtime + empty + untouched field, once per open. Never in edit, never during an open.
    function maybeAutoPreset() {
        if (initializing || editMode || advisor === null || advisor === undefined)
            return
        // The kind is read from the combo's index itself: this runs from currentIndexChanged, where the currentKind binding may not have
        // been re-evaluated yet.
        if (kinds[typeCombo.currentIndex] !== "local" || presetAutoApplied || addressTouched || baseUrlField.text.length !== 0)
            return
        presetAutoApplied = true
        baseUrlField.text = advisor.ollamaPreset
    }

    function openForCreate() {
        initializing = true
        addressTouched = false
        presetAutoApplied = false
        editMode = false
        providerId = ""
        originalBaseUrl = ""
        originalKind = ""
        nameField.clear()
        typeCombo.currentIndex = 0
        baseUrlField.clear()
        credentialField.clear()
        initializing = false
        open()
    }

    function openForEdit(providerData) {
        if (!providerData)
            return
        initializing = true
        addressTouched = false
        presetAutoApplied = false
        editMode = true
        providerId = providerData.providerId
        const shownBaseUrl = providerData.baseUrl !== undefined && providerData.baseUrl !== null
                ? String(providerData.baseUrl) : ""
        originalBaseUrl = shownBaseUrl
        nameField.text = providerData.name
        // A caller that knows the kind passes it; the older caller passes only the (display) type.
        let typeIndex = providerData.kind !== undefined && providerData.kind !== null
                ? kinds.indexOf(String(providerData.kind)) : -1
        if (typeIndex < 0)
            typeIndex = typeCombo.model.indexOf(providerData.type)
        typeCombo.currentIndex = Math.max(0, typeIndex)
        originalKind = kinds[typeCombo.currentIndex]
        baseUrlField.text = shownBaseUrl
        credentialField.clear()
        initializing = false
        open()
    }

    onOpened: nameField.forceActiveFocus()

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
            text: dialog.editMode ? qsTr("Edit provider") : qsTr("Add provider")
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
        objectName: "providerFormScroller"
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
            spacing: dialog.hostWindow.dp(11)

            Text {
                Layout.fillWidth: true
                text: dialog.advisor === null || dialog.advisor === undefined
                      ? qsTr("Configure persisted connection metadata. Secure credentials will be configured separately in a later stage.")
                      : qsTr("Configure persisted connection metadata. A key, when one is needed, is set in a separate credential dialog.")
                color: dialog.colors.textSecondary
                wrapMode: Text.WordWrap
                font.pixelSize: dialog.hostWindow.dp(11)
            }

            Text {
                text: qsTr("Display name")
                color: dialog.colors.textPrimary
                font.pixelSize: dialog.hostWindow.dp(11)
                font.weight: Font.Medium
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.hostWindow.dp(38)
                radius: dialog.colors.cornerRadiusSmall
                color: dialog.colors.inputBackground
                border.width: nameField.activeFocus ? 1 : 0
                border.color: dialog.colors.inputBorderFocused
                Text { anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); text: qsTr("Provider name"); visible: nameField.text.length === 0 && !nameField.activeFocus; color: dialog.colors.textMuted; font.pixelSize: dialog.hostWindow.dp(12); verticalAlignment: Text.AlignVCenter }
                TextInput { id: nameField; objectName: "providerNameField"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(12); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true }
            }

            Text {
                text: qsTr("Provider type")
                color: dialog.colors.textPrimary
                font.pixelSize: dialog.hostWindow.dp(11)
                font.weight: Font.Medium
            }

            ProviderComboBox {
                id: typeCombo
                objectName: "providerTypeCombo"
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.hostWindow.dp(38)
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                // Values map one-to-one to the provider kinds validated by the
                // current Backend catalog (dialog.kinds, in this order).
                model: ["OpenAI", "OpenAI-compatible", "Anthropic", qsTr("Local runtime")]
                onCurrentIndexChanged: dialog.maybeAutoPreset()
            }

            Text {
                text: qsTr("Base URL")
                color: dialog.colors.textPrimary
                font.pixelSize: dialog.hostWindow.dp(11)
                font.weight: Font.Medium
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.hostWindow.dp(38)
                radius: dialog.colors.cornerRadiusSmall
                color: dialog.colors.inputBackground
                border.width: baseUrlField.activeFocus ? 1 : 0
                border.color: dialog.colors.inputBorderFocused
                Text { objectName: "providerBaseUrlPlaceholder"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); text: dialog.baseUrlPlaceholder; textFormat: Text.PlainText; elide: Text.ElideRight; visible: baseUrlField.text.length === 0 && !baseUrlField.activeFocus; color: dialog.colors.textMuted; font.pixelSize: dialog.hostWindow.dp(12); verticalAlignment: Text.AlignVCenter }
                TextInput { id: baseUrlField; objectName: "providerBaseUrlField"; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(12); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true; onTextEdited: dialog.addressTouched = true }
            }

            ProviderActionButton {
                objectName: "providerUseOllamaButton"
                visible: dialog.presetAvailable
                text: qsTr("Use Ollama address")
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: dialog.applyPreset()
            }

            ProviderAddressHint {
                objectName: "providerAddressHint"
                Layout.fillWidth: true
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                advice: dialog.advice
            }

            Text {
                text: dialog.editMode ? qsTr("Replace credential (optional)") : qsTr("Credential")
                visible: false
                color: dialog.colors.textPrimary
                font.pixelSize: dialog.hostWindow.dp(11)
                font.weight: Font.Medium
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: dialog.hostWindow.dp(38)
                visible: false
                radius: dialog.colors.cornerRadiusSmall
                color: dialog.colors.inputBackground
                border.width: credentialField.activeFocus ? 1 : 0
                border.color: dialog.colors.inputBorderFocused
                Text { anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); text: dialog.editMode ? qsTr("Leave empty to keep the current credential") : qsTr("Enter API key or token"); visible: credentialField.text.length === 0 && !credentialField.activeFocus; color: dialog.colors.textMuted; font.pixelSize: dialog.hostWindow.dp(11); verticalAlignment: Text.AlignVCenter; elide: Text.ElideRight }
                TextInput { id: credentialField; enabled: false; anchors.fill: parent; anchors.leftMargin: dialog.hostWindow.dp(11); anchors.rightMargin: dialog.hostWindow.dp(11); echoMode: TextInput.Password; color: dialog.colors.textPrimary; font.pixelSize: dialog.hostWindow.dp(12); verticalAlignment: TextInput.AlignVCenter; selectByMouse: true }
            }

            Text {
                Layout.fillWidth: true
                // Only the fallback without an advisor keeps the earlier sentence; with an advisor the key requirement of the hint above
                // says where a key is set.
                visible: dialog.advisor === null || dialog.advisor === undefined
                text: qsTr("Credentials are disabled until a secure OS credential-store adapter is available. Secrets are never stored in the catalog database.")
                color: dialog.colors.warning
                wrapMode: Text.WordWrap
                font.pixelSize: dialog.hostWindow.dp(9)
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
            anchors.leftMargin: dialog.hostWindow.dp(12)
            anchors.rightMargin: dialog.hostWindow.dp(12)
            anchors.topMargin: dialog.hostWindow.dp(4)
            spacing: dialog.hostWindow.dp(8)

            Item { Layout.fillWidth: true }

            ProviderActionButton {
                objectName: "providerCancelButton"
                text: qsTr("Cancel")
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: dialog.reject()
            }

            ProviderActionButton {
                objectName: "providerSaveButton"
                text: dialog.editMode ? qsTr("Save changes") : qsTr("Add provider")
                primary: true
                // Without an advisor: an edit that leaves the address exactly as shown may be saved even when that legacy address is
                // empty or whitespace-only; a new provider or a changed address still needs a non-empty trimmed text. With an advisor:
                // see dialog.saveEnabled (the advisor's address decision plus D10 for the cloud kinds).
                enabled: dialog.saveEnabled
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: {
                    dialog.providerAccepted(dialog.editMode,
                                            dialog.providerId,
                                            nameField.text.trim(),
                                            String(typeCombo.currentText),
                                            // Edit: the address exactly as it is in the field (an untouched one is the shown
                                            // original, an edited one the new exact text) - never trimmed, so a whitespace-only
                                            // change cannot turn an edited address back into the stored one. Create trims as before.
                                            // This is dialog.submitText, the value the advisor was asked about.
                                            dialog.submitText,
                                            "")
                    credentialField.clear()
                    dialog.accept()
                }
            }
        }
    }
}
