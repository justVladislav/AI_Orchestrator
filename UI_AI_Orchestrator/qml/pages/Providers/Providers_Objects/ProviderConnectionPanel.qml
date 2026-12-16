import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "ProviderDiscoveryText.js" as Discovery

// L1-6e (design sections 76.5 and 76.6): the connection-check panel of ONE provider (`providerId`).
//
// It only READS: `view` is a copy of connection.viewFor(providerId), replaced WHOLE by refresh(); refresh() is called imperatively (never by
// a binding that reads its own map) from the signals of the connection controller, from a change of the provider / the controller and from
// Component.onCompleted. It sends nothing: the buttons only EMIT signals; the page routes them to the one place that runs a command. No
// state machine, no epoch, no timer and no promise about time lives here. Every string that comes from the view or from the address is
// shown as Text.PlainText.
Rectangle {
    id: panel
    objectName: "providerConnectionPanel"

    required property var hostWindow
    required property var colors

    // The ProviderConnectionController (the bridge's providerConnection) or null.
    property var connection: null
    // The provider this panel shows; empty hides the panel and disables every action.
    property string providerId: ""
    // The page's provider snapshot (providerId / name), used only to NAME another provider.
    property var providersModel: []

    // The last fresh read (copied whole by refresh()).
    property var view: ({})
    property bool busy: false
    property string checkingProviderId: ""

    signal checkRequested(string providerId)
    signal cancelRequested()
    signal modelsRequested(string providerId)
    signal setKeyRequested(string providerId)

    readonly property string viewState: view && view.state !== undefined ? String(view.state) : ""
    readonly property string refusalCode: view && view.refusal && view.refusal.present === true ? String(view.refusal.code) : ""
    readonly property string errorCode: viewState === "error" && view.errorCode !== undefined ? String(view.errorCode) : ""
    readonly property bool hasProvider: providerId !== "" && viewState !== ""
    // 76.5: the formulas; cp is the provider of the cancellable intention (empty during a bare drain).
    readonly property bool cancelVisible: checkingProviderId !== ""
    readonly property bool cancelEnabled: checkingProviderId !== ""
    readonly property bool drainOnly: busy && checkingProviderId === "" && viewState !== "cancelling"
    readonly property bool checkEnabled: hasProvider && viewState !== "checking" && viewState !== "cancelling"
                                         && !Discovery.refusalBlocksCheck(refusalCode)
    readonly property bool modelsEnabled: hasProvider && viewState === "report" && view.listPublished === true

    function nameOf(id) {
        for (let i = 0; i < providersModel.length; ++i) {
            if (providersModel[i].providerId === id)
                return String(providersModel[i].name)
        }
        return qsTr("another provider")
    }

    function refresh() {
        if (connection === null || connection === undefined || providerId === "") {
            view = ({})
            busy = false
            checkingProviderId = ""
            return
        }
        view = connection.viewFor(providerId)
        busy = connection.busy
        checkingProviderId = connection.checkingProviderId
    }

    function mainText() {
        switch (viewState) {
        case "report":
            return view.safeMessage !== undefined ? String(view.safeMessage) : ""
        case "error":
            return view.errorText !== undefined ? String(view.errorText) : ""
        default:
            return Discovery.stateText(viewState)
        }
    }

    function checkButtonText() {
        if (viewState === "report")
            return qsTr("Check again")
        if (viewState === "error")
            return qsTr("Try again")
        return qsTr("Check connection")
    }

    function cancelButtonText() {
        return checkingProviderId === providerId ? qsTr("Cancel check") : qsTr("Cancel check of %1").arg(nameOf(checkingProviderId))
    }

    function checkNoteText() {
        if (checkingProviderId !== "" && checkingProviderId !== providerId)
            return qsTr("This will replace the running check of %1.").arg(nameOf(checkingProviderId))
        if (drainOnly)
            return qsTr("The previous check is still finishing; a new one will start after it.")
        return ""
    }

    onProviderIdChanged: refresh()
    onConnectionChanged: refresh()
    Component.onCompleted: refresh()

    Connections {
        target: panel.connection
        ignoreUnknownSignals: true
        function onViewChanged(changedId) {
            if (changedId === "" || changedId === panel.providerId)
                panel.refresh()
        }
        function onStateChanged() { panel.refresh() }
        function onProviderChanged() { panel.refresh() }
    }

    visible: providerId !== ""
    radius: colors.cornerRadiusSmall
    color: colors.inputBackground
    border.width: 1
    border.color: colors.border
    implicitHeight: content.implicitHeight + hostWindow.dp(24)
    Layout.fillWidth: true
    Layout.preferredHeight: implicitHeight

    ColumnLayout {
        id: content
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: panel.hostWindow.dp(12)
        spacing: panel.hostWindow.dp(8)

        Text {
            Layout.fillWidth: true
            text: qsTr("Connection check")
            textFormat: Text.PlainText
            color: panel.colors.textPrimary
            font.pixelSize: panel.hostWindow.dp(12)
            font.weight: Font.DemiBold
        }

        Text {
            objectName: "providerConnectionStateText"
            Layout.fillWidth: true
            text: panel.mainText()
            textFormat: Text.PlainText
            color: panel.viewState === "error" ? panel.colors.error : panel.colors.textPrimary
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(11)
        }

        Text {
            objectName: "providerConnectionErrorExtra"
            Layout.fillWidth: true
            visible: text.length > 0
            text: Discovery.errorExtraText(panel.errorCode)
            textFormat: Text.PlainText
            color: panel.colors.textSecondary
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(10)
        }

        // An admission refusal is independent of the state and is shown on its own line.
        Text {
            objectName: "providerConnectionRefusal"
            Layout.fillWidth: true
            visible: panel.refusalCode !== ""
            text: Discovery.refusalText(panel.refusalCode)
            textFormat: Text.PlainText
            color: panel.colors.warning
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(10)
        }

        GridLayout {
            objectName: "providerConnectionReport"
            Layout.fillWidth: true
            visible: panel.viewState === "report"
            columns: 2
            columnSpacing: panel.hostWindow.dp(14)
            rowSpacing: panel.hostWindow.dp(5)

            Text { text: qsTr("Reachability"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionReachability"; Layout.fillWidth: true; text: Discovery.reachabilityLabel(panel.view.reachability); textFormat: Text.PlainText; color: panel.colors.textPrimary; wrapMode: Text.WordWrap; font.pixelSize: panel.hostWindow.dp(10) }

            Text { text: qsTr("Protocol verdict"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionVerdict"; Layout.fillWidth: true; text: Discovery.verdictLabel(panel.view.verdict); textFormat: Text.PlainText; color: panel.colors.textPrimary; wrapMode: Text.WordWrap; font.pixelSize: panel.hostWindow.dp(10) }

            Text { text: qsTr("HTTP status"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionHttpStatus"; Layout.fillWidth: true; text: Discovery.httpStatusText(panel.view.httpStatus); textFormat: Text.PlainText; color: panel.colors.textPrimary; font.pixelSize: panel.hostWindow.dp(10) }

            Text { text: qsTr("Completeness"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionCompleteness"; Layout.fillWidth: true; text: Discovery.completenessText(panel.view.completenessKind, panel.view.completenessReason); textFormat: Text.PlainText; color: panel.colors.textPrimary; wrapMode: Text.WordWrap; font.pixelSize: panel.hostWindow.dp(10) }

            Text { text: qsTr("Models found"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionModelCount"; Layout.fillWidth: true; text: String(panel.view.modelCount); textFormat: Text.PlainText; color: panel.colors.textPrimary; font.pixelSize: panel.hostWindow.dp(10) }

            Text { visible: panel.view.hasCheckedUrl === true; text: qsTr("Checked address"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionCheckedUrl"; visible: panel.view.hasCheckedUrl === true; Layout.fillWidth: true; text: String(panel.view.checkedUrl); textFormat: Text.PlainText; color: panel.colors.textSecondary; elide: Text.ElideMiddle; maximumLineCount: 1; font.pixelSize: panel.hostWindow.dp(10) }

            Text { visible: panel.view.hasRedirectOrigin === true; text: qsTr("Redirected to"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionRedirectOrigin"; visible: panel.view.hasRedirectOrigin === true; Layout.fillWidth: true; text: String(panel.view.redirectOrigin); textFormat: Text.PlainText; color: panel.colors.textSecondary; elide: Text.ElideMiddle; maximumLineCount: 1; font.pixelSize: panel.hostWindow.dp(10) }

            Text { text: qsTr("Elapsed"); textFormat: Text.PlainText; color: panel.colors.textMuted; font.pixelSize: panel.hostWindow.dp(9) }
            Text { objectName: "providerConnectionElapsed"; Layout.fillWidth: true; text: qsTr("%1 ms (for reference only)").arg(panel.view.elapsedMs); textFormat: Text.PlainText; color: panel.colors.textSecondary; font.pixelSize: panel.hostWindow.dp(10) }
        }

        // L9-2: shown only with a READY report of this provider whose reachability token has a next step; any other state hides it.
        Text {
            objectName: "providerConnectionNextStep"
            Layout.fillWidth: true
            visible: panel.viewState === "report" && text.length > 0
            text: Discovery.reachabilityNextStep(panel.view.reachability)
            textFormat: Text.PlainText
            color: panel.colors.textSecondary
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(10)
        }

        Text {
            objectName: "providerConnectionLimitNote"
            Layout.fillWidth: true
            visible: panel.viewState === "report"
            text: Discovery.reportLimitText()
            textFormat: Text.PlainText
            color: panel.colors.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(9)
        }

        Text {
            objectName: "providerConnectionCheckNote"
            Layout.fillWidth: true
            visible: text.length > 0
            text: panel.checkNoteText()
            textFormat: Text.PlainText
            color: panel.colors.textSecondary
            wrapMode: Text.WordWrap
            font.pixelSize: panel.hostWindow.dp(10)
        }

        Flow {
            Layout.fillWidth: true
            spacing: panel.hostWindow.dp(8)

            ProviderActionButton {
                objectName: "providerConnectionCheckButton"
                text: panel.checkButtonText()
                primary: true
                enabled: panel.checkEnabled
                hostWindow: panel.hostWindow
                colors: panel.colors
                onClicked: panel.checkRequested(panel.providerId)
            }

            // The caption of this button carries the NAME of another provider (external data). The generic button renders its text with the
            // default AutoText, which would read a name such as "<b>x</b>" as markup, so the label is drawn HERE as an explicit PlainText, one
            // line, elided. The caption is deliberately NOT the button's `text`: AbstractButton reads `text` for a keyboard MNEMONIC ("&"), and
            // a name with "&" would become a shortcut and a warning. The full logical caption lives in `caption` and is the accessible name.
            // The width is capped to the panel so a long name cannot push the action out of the visible area.
            ProviderActionButton {
                id: cancelButton
                objectName: "providerConnectionCancelButton"
                readonly property string caption: panel.cancelButtonText()
                visible: panel.cancelVisible
                enabled: panel.cancelEnabled
                hostWindow: panel.hostWindow
                colors: panel.colors
                implicitWidth: Math.min(cancelLabel.implicitWidth + leftPadding + rightPadding, content.width)
                width: implicitWidth
                Accessible.name: caption
                onClicked: panel.cancelRequested()

                contentItem: Text {
                    id: cancelLabel
                    objectName: "providerConnectionCancelLabel"
                    text: cancelButton.caption
                    textFormat: Text.PlainText
                    elide: Text.ElideRight
                    maximumLineCount: 1
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    color: cancelButton.enabled ? panel.colors.textPrimary : panel.colors.textDisabled
                    font.pixelSize: panel.hostWindow.dp(11)
                    font.weight: Font.Medium
                }
            }

            ProviderActionButton {
                objectName: "providerConnectionModelsButton"
                text: qsTr("View models")
                enabled: panel.modelsEnabled
                hostWindow: panel.hostWindow
                colors: panel.colors
                onClicked: panel.modelsRequested(panel.providerId)
            }

            ProviderActionButton {
                objectName: "providerConnectionSetKeyButton"
                text: qsTr("Set key...")
                visible: Discovery.needsKey(panel.errorCode)
                hostWindow: panel.hostWindow
                colors: panel.colors
                onClicked: panel.setKeyRequested(panel.providerId)
            }
        }
    }
}
