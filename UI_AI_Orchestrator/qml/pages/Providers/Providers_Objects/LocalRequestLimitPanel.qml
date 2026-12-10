import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// P2-2: the owner's limit of simultaneous local generation requests of ONE saved local provider - display and intent only.
//
// It is given a READY view map of the Backend (applicable, available, state, providerId, resourceKey, port, hasLimit, limit, canEdit, message) and the
// text of the last error that belongs to this provider. It never calls a controller, never parses an address, never derives a key and never compares a
// stored row: every text, the port and the enabled flags are functions of the map it is given. It only EMITS the explicit intent (saveRequested /
// clearRequested / reloadRequested); the page runs the single command, and the Backend checks the expected key once more before it writes.
//
// The draft (the mode and the number) lives here and is thrown away - back to the SAVED state - whenever the provider, its resource key or the saved
// limit changes. Showing, switching, editing and the number 1 never save anything; only the Save button does. Every property is optional with a safe
// default: a standalone panel that is given nothing is hidden and warns about nothing. All texts are plain text.
Rectangle {
    id: panel
    objectName: "localRequestLimitPanel"

    property var hostWindow: null
    property var colors: null
    // The Backend map of the shown provider; null/undefined/empty = nothing known (the panel stays hidden).
    property var limitView: null
    // The fixed sentence of the last failed command of THIS provider (or of a reload); "" = none.
    property string errorText: ""

    signal saveRequested(string providerId, string expectedResourceKey, string limitText)
    signal clearRequested(string providerId, string expectedResourceKey)
    signal reloadRequested()

    readonly property var info: limitView ? limitView : ({})
    readonly property bool applicable: info.applicable === true
    readonly property bool known: info.available === true
    readonly property bool canEdit: applicable && known && info.canEdit === true
    readonly property bool savedLimited: known && info.hasLimit === true
    readonly property int savedLimit: savedLimited ? Number(info.limit) : 0
    readonly property string providerId: info.providerId !== undefined && info.providerId !== null ? String(info.providerId) : ""
    readonly property string resourceKey: info.resourceKey !== undefined && info.resourceKey !== null ? String(info.resourceKey) : ""
    readonly property int port: info.port !== undefined && info.port !== null ? Number(info.port) : 0
    readonly property string stateText: info.message !== undefined && info.message !== null ? String(info.message) : ""
    // the draft
    property bool draftLimited: false
    property int draftValue: 1
    readonly property bool draftDiffers: draftLimited ? (!savedLimited || draftValue !== savedLimit) : savedLimited
    readonly property bool saveEnabled: canEdit && draftDiffers
    // a new provider, another key or another saved limit: the draft is the saved state again (an old number is never carried to another port)
    readonly property string identity: providerId + "|" + resourceKey + "|" + (savedLimited ? savedLimit : -1)
    // The identity the draft was last reset for. The page re-reads its provider list after every catalog change and the selection can be empty for a
    // moment in between: such an empty moment is not a change of provider, so the draft is kept when the same identity comes back.
    property string appliedIdentity: ""
    onIdentityChanged: {
        if (providerId.length > 0 && identity !== appliedIdentity) {
            appliedIdentity = identity
            resetDraft()
        }
    }
    Component.onCompleted: {
        appliedIdentity = identity
        resetDraft()
    }

    visible: applicable
    Layout.fillWidth: true
    Layout.preferredHeight: visible ? content.implicitHeight + dp(24) : 0
    implicitHeight: visible ? content.implicitHeight + dp(24) : 0
    radius: colors ? colors.cornerRadiusSmall : 0
    color: colors ? colors.inputBackground : "transparent"
    border.width: 1
    border.color: colors ? colors.border : "#808080"

    function dp(value) { return hostWindow ? hostWindow.dp(value) : value }
    function ink(secondary) {
        if (!colors) return "#888888"
        return secondary ? colors.textSecondary : colors.textPrimary
    }
    function resetDraft() {
        draftLimited = savedLimited
        draftValue = savedLimited ? savedLimit : 1
        noLimitRadio.checked = !draftLimited
        limitedRadio.checked = draftLimited
        limitSpin.value = draftValue
    }
    function requestSave() {
        if (!saveEnabled) return
        if (draftLimited) saveRequested(providerId, resourceKey, String(draftValue))
        else clearRequested(providerId, resourceKey)
    }

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: panel.dp(12)
        spacing: panel.dp(7)

        Text {
            objectName: "localLimitTitle"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: qsTr("Local request limit")
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.ink(false)
            font.pixelSize: panel.dp(13)
            font.weight: Font.DemiBold
        }

        Text {
            objectName: "localLimitStateText"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: panel.stateText
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.known ? panel.ink(false) : (panel.colors ? panel.colors.warning : "#888888")
            font.pixelSize: panel.dp(11)
            font.weight: Font.Medium
        }

        Text {
            objectName: "localLimitPortText"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: panel.port > 0
            text: qsTr("Local port: %1").arg(panel.port)
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.ink(true)
            font.pixelSize: panel.dp(10)
        }

        Text {
            objectName: "localLimitExplanation"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: qsTr("Shared by models and provider entries using this local port in this app. Other ports and apps have separate limits.")
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.ink(true)
            font.pixelSize: panel.dp(9)
        }

        ButtonGroup { id: modeGroup }

        RadioButton {
            id: noLimitRadio
            objectName: "localLimitModeNone"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            ButtonGroup.group: modeGroup
            text: qsTr("No additional limit")
            enabled: panel.canEdit
            font.pixelSize: panel.dp(11)
            onClicked: panel.draftLimited = false
        }

        RadioButton {
            id: limitedRadio
            objectName: "localLimitModeLimited"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            ButtonGroup.group: modeGroup
            text: qsTr("Limit simultaneous requests")
            enabled: panel.canEdit
            font.pixelSize: panel.dp(11)
            onClicked: panel.draftLimited = true
        }

        // On its own row (indented under the choice it belongs to), so that a narrow panel never has to fit the label and the number side by side.
        SpinBox {
            id: limitSpin
            objectName: "localLimitSpin"
            Layout.leftMargin: panel.dp(26)
            from: 1
            to: 32
            stepSize: 1
            editable: false
            enabled: panel.canEdit && panel.draftLimited
            font.pixelSize: panel.dp(11)
            onValueModified: panel.draftValue = value
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: panel.dp(8)

            Button {
                objectName: "localLimitSave"
                text: qsTr("Save")
                enabled: panel.saveEnabled
                font.pixelSize: panel.dp(11)
                onClicked: panel.requestSave()
            }

            Button {
                objectName: "localLimitReload"
                text: qsTr("Reload saved limits")
                enabled: panel.applicable
                font.pixelSize: panel.dp(11)
                onClicked: panel.reloadRequested()
            }
        }

        Text {
            objectName: "localLimitError"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            visible: panel.errorText.length > 0
            text: panel.errorText
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.colors ? panel.colors.error : "#aa0000"
            font.pixelSize: panel.dp(10)
        }

        Text {
            objectName: "localLimitNote"
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            text: qsTr("Lowering the limit does not stop requests that are already running. If you change the server address, the limit of the old port stays saved.")
            textFormat: Text.PlainText
            wrapMode: Text.WordWrap
            color: panel.ink(true)
            font.pixelSize: panel.dp(9)
        }
    }
}
