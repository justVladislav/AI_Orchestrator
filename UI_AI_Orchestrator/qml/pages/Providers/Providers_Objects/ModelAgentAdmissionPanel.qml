import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// L4-h C1: the user's permission for application-validated agent tools on ONE model - display and intent only.
//
// It is given a READY admission map (the Backend's pure projection: available, state, allowed, requiresAdmission, canGrant, canRevoke,
// message) and the immutable readiness of the runtime composition. It never calls a controller, never evaluates a token, never parses an
// address and keeps no copy of the catalog: the checkbox state, the texts and the enabled flags are functions of the map it is given.
// It only EMITS the explicit intent (grantRequested / revokeRequested); the page owns the single command.
//
// Two shapes: the editable form of a saved model, and `compact` (read only, one line: the roster of New Run). All texts are plain text.
// Every property is optional with a safe default, so a standalone form that gives none of them shows "unavailable" and warns about nothing.
ColumnLayout {
    id: panel
    objectName: "modelAgentAdmissionPanel"

    property var hostWindow: null
    property var colors: null
    // The Backend map of this model; null/undefined/empty = nothing known.
    property var admission: null
    // The immutable readiness of the composition (false in the production composition).
    property bool runtimeAvailable: false
    // Compact, read-only summary instead of the editable control.
    property bool compact: false
    property bool readOnly: false
    // Form only: the model identifier field differs from the SAVED one. Granting is disabled until the change is saved and the model reopened.
    property bool apiModelIdEdited: false

    signal grantRequested()
    signal revokeRequested()

    readonly property var info: admission ? admission : ({})
    readonly property bool known: info.available === true
    readonly property string state: info.state !== undefined && info.state !== null ? String(info.state) : "unavailable"
    readonly property bool requiresAdmission: info.requiresAdmission === true
    readonly property bool canGrant: info.canGrant === true
    readonly property bool canRevoke: info.canRevoke === true
    readonly property bool admitted: state === "admitted"
    // A cloud model needs no permission (not_required): nothing to show except a leftover value that can be cleared.
    readonly property bool notRequired: state === "not_required"
    readonly property bool actionsOffered: runtimeAvailable && !readOnly && !compact
    readonly property bool grantEnabled: actionsOffered && known && canGrant && !apiModelIdEdited
    readonly property bool revokeEnabled: actionsOffered && canRevoke
    // The text of the compact line / the state line: the feature text while the composition is not ready, else the Backend's own message.
    // A model without any map (it vanished from the snapshot, or the catalog could not be read) is "unavailable": never a silent blank.
    readonly property string stateText: !runtimeAvailable
                                        ? qsTr("Local agent runs are not enabled in this build.")
                                        : (admission === null || admission === undefined
                                           ? qsTr("Agent tool permission is unavailable. Refresh the catalog.")
                                           : (info.message !== undefined && info.message !== null ? String(info.message) : ""))

    // Compact: shown only where there is something to say. A cloud model never adds noise; an empty/unknown map shows nothing.
    visible: compact ? (admission !== null && admission !== undefined && !notRequired && stateText.length > 0)
                     : true
    spacing: dp(5)
    Layout.fillWidth: true

    function dp(value) { return hostWindow ? hostWindow.dp(value) : value }
    function ink(secondary) {
        if (!colors) return "#888888"
        return secondary ? colors.textSecondary : colors.textPrimary
    }

    Text {
        objectName: "agentAdmissionStateText"
        Layout.fillWidth: true
        visible: panel.compact || !panel.notRequired || panel.canRevoke
        text: panel.compact ? panel.stateText : (panel.notRequired ? "" : panel.stateText)
        textFormat: Text.PlainText
        wrapMode: Text.WordWrap
        color: panel.ink(true)
        font.pixelSize: panel.dp(panel.compact ? 9 : 11)
    }

    // ---- editable form only --------------------------------------------------------------------------------------------------------
    CheckBox {
        id: allowCheck
        objectName: "agentAdmissionCheck"
        visible: !panel.compact && panel.runtimeAvailable && panel.requiresAdmission
        text: qsTr("Allow agent tools for this model")
        enabled: panel.admitted ? panel.revokeEnabled : panel.grantEnabled
        // Checked only from the re-read Backend state; a click never decides it.
        checked: panel.admitted
        font.pixelSize: panel.dp(11)
        onClicked: {
            const wantGrant = !panel.admitted
            // Restore the binding the click has just replaced: the state shown follows the next map, not this click.
            allowCheck.checked = Qt.binding(function () { return panel.admitted })
            if (wantGrant) panel.grantRequested()
            else panel.revokeRequested()
        }
    }

    Text {
        objectName: "agentAdmissionHintText"
        Layout.fillWidth: true
        visible: !panel.compact && panel.runtimeAvailable && panel.requiresAdmission && panel.apiModelIdEdited && !panel.admitted
        text: qsTr("Save the model changes, then reopen it to review agent tool permission.")
        textFormat: Text.PlainText
        wrapMode: Text.WordWrap
        color: panel.colors ? panel.colors.warning : "#888888"
        font.pixelSize: panel.dp(10)
    }

    // A stale, malformed or cloud leftover can be cleared without allowing anything.
    Button {
        objectName: "agentAdmissionClearButton"
        visible: !panel.compact && panel.runtimeAvailable && panel.canRevoke && !panel.admitted
        text: qsTr("Clear saved permission")
        enabled: panel.revokeEnabled
        font.pixelSize: panel.dp(10)
        onClicked: panel.revokeRequested()
    }

    Text {
        objectName: "agentAdmissionExplanation"
        Layout.fillWidth: true
        visible: !panel.compact && panel.runtimeAvailable && panel.requiresAdmission
        text: qsTr("The app validates tool arguments before execution. This does not confirm server tool support or schema enforcement. Invalid responses are rejected. Changing the model identifier or server address and changing it back restores the same permission unless it was cleared. Workspace limits, review and approval are unchanged. Revoking permission affects new sessions; cancel a running Run to stop it.")
        textFormat: Text.PlainText
        wrapMode: Text.WordWrap
        color: panel.ink(true)
        font.pixelSize: panel.dp(9)
    }
}
