import QtQuick
import QtQuick.Layouts

// L1-6d (design sections 76.4 and 84): the READ-ONLY display of one ready address advice (the map of ProviderAddressAdvisor.inspect).
// It parses nothing, calls no service and no command, keeps no state of the form and never writes the field: it projects `advice`.
// Every string that comes from the map or from the address is shown as Text.PlainText (never rich text); the sentences of the map are the
// closed fixed table of the C++ advisor, the lines below that are static strings chosen by the closed values of the map.
ColumnLayout {
    id: hint

    required property var hostWindow
    required property var colors

    // The map of the advisor (status, code, problem, addressClass, canonical, canonicalDiffers, pathEmpty, legacyInvalid, requirement,
    // saveAllowed, hintId, text), or null. null / an empty map / a map without a status shows nothing and raises no warning.
    property var advice: null

    readonly property bool hasAdvice: advice !== null && advice !== undefined && advice.status !== undefined
    readonly property string status: field("status")
    readonly property bool configurableKind: hasAdvice && status !== "not_applicable" && status !== "unknown_kind"
    readonly property bool showCanonical: hasAdvice && status === "valid" && advice.canonicalDiffers === true
                                          && String(advice.canonical).length > 0
    readonly property bool showPathEmpty: hasAdvice && advice.pathEmpty === true && (status === "valid" || status === "unchanged")

    function field(name) {
        return advice !== null && advice !== undefined && advice[name] !== undefined && advice[name] !== null
                ? String(advice[name]) : ""
    }

    function statusColor() {
        switch (status) {
        case "valid":
        case "unchanged":
            return colors.success
        case "empty":
        case "not_applicable":
            return colors.textSecondary
        case "invalid":
        case "policy_refused":
        case "unknown_kind":
            return colors.error
        default:
            return colors.textSecondary
        }
    }

    function legacyColor() {
        return advice !== null && advice !== undefined && advice.legacyInvalid === true ? colors.warning : statusColor()
    }

    // The key requirement is a closed value of the map; the sentence is chosen here and carries no input.
    function requirementText() {
        switch (field("requirement")) {
        case "required":
            return qsTr("A key is required; set it through the credential dialog.")
        case "optional":
            return qsTr("A key is optional for a local server; set it only if the server asks for one.")
        case "unknown":
            return qsTr("The key requirement is unknown for this provider type.")
        default:
            return ""
        }
    }

    visible: hasAdvice
    spacing: hostWindow.dp(4)

    Text {
        objectName: "providerAddressHintText"
        Layout.fillWidth: true
        text: hint.field("text")
        textFormat: Text.PlainText
        color: hint.legacyColor()
        wrapMode: Text.WordWrap
        font.pixelSize: hint.hostWindow.dp(11)
    }

    Text {
        objectName: "providerAddressLoopbackNote"
        Layout.fillWidth: true
        // The sentence of a refused address already says this; it is shown once.
        visible: hint.configurableKind && hint.status !== "policy_refused"
        text: qsTr("Only an address on this computer is accepted (localhost, 127.0.0.1 or [::1]).")
        textFormat: Text.PlainText
        color: hint.colors.textMuted
        wrapMode: Text.WordWrap
        font.pixelSize: hint.hostWindow.dp(10)
    }

    // L9-2: for an address the app accepts (a configurable kind) the server itself is the owner's to prepare. The line follows the same closed
    // projection as the loopback note above and says nothing about any particular address.
    Text {
        objectName: "providerAddressServerNote"
        Layout.fillWidth: true
        visible: hint.configurableKind
        text: qsTr("This app does not install or start the local server. Start it yourself (for example Ollama), then check the connection.")
        textFormat: Text.PlainText
        color: hint.colors.textMuted
        wrapMode: Text.WordWrap
        font.pixelSize: hint.hostWindow.dp(10)
    }

    RowLayout {
        Layout.fillWidth: true
        visible: hint.showCanonical
        spacing: hint.hostWindow.dp(6)

        Text {
            text: qsTr("Saved as:")
            textFormat: Text.PlainText
            color: hint.colors.textMuted
            font.pixelSize: hint.hostWindow.dp(10)
        }

        Text {
            objectName: "providerAddressCanonical"
            Layout.fillWidth: true
            text: hint.field("canonical")
            textFormat: Text.PlainText
            color: hint.colors.textPrimary
            wrapMode: Text.WrapAnywhere
            font.pixelSize: hint.hostWindow.dp(10)
        }
    }

    Text {
        objectName: "providerAddressPathEmpty"
        Layout.fillWidth: true
        visible: hint.showPathEmpty
        text: qsTr("The address has no path; OpenAI-compatible servers usually expose /v1.")
        textFormat: Text.PlainText
        color: hint.colors.textMuted
        wrapMode: Text.WordWrap
        font.pixelSize: hint.hostWindow.dp(10)
    }

    Text {
        objectName: "providerAddressRequirement"
        Layout.fillWidth: true
        visible: text.length > 0
        text: hint.requirementText()
        textFormat: Text.PlainText
        color: hint.colors.textSecondary
        wrapMode: Text.WordWrap
        font.pixelSize: hint.hostWindow.dp(10)
    }
}
