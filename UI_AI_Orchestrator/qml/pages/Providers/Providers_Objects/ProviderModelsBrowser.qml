pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "ProviderDiscoveryText.js" as Discovery

// L1-6e (design sections 76.6 and 76.7): the READ-ONLY list of the models a connection check found, with their exact membership in the
// catalog. The page owns ONE instance. The dialog belongs to one provider (`providerId`): it reads browser.browse(providerId) when it is
// opened and again after every browseChanged(id | "") for that provider, and it forgets everything when it closes. The result is a copy
// replaced WHOLE; rows of an earlier read never survive an unavailable one. No selection, no import, no create, no enable, no copy: it
// sends nothing. Every string from the server or from the catalog is shown as Text.PlainText, one line, elided.
Dialog {
    id: dialog
    objectName: "providerModelsBrowser"

    required property var hostWindow
    required property var colors

    // The ProviderModelBrowser (the bridge's providerModels) or null.
    property var browser: null
    property string providerId: ""
    property string providerName: ""
    // The last fresh browse() map (replaced whole; empty while closed). NOT called `result`: Dialog already has a FINAL property of that name.
    property var listResult: ({})

    readonly property bool available: listResult && listResult.available === true
    readonly property var rows: available && listResult.rows !== undefined ? listResult.rows : []
    readonly property real overlayHeight: parent ? parent.height : hostWindow.dp(600)
    readonly property real maxListHeight: Math.max(hostWindow.dp(96), Math.floor(overlayHeight * 0.45))

    function refresh() {
        if (browser === null || browser === undefined || providerId === "") {
            listResult = ({})
            return
        }
        listResult = browser.browse(providerId)
    }

    // A change of an input of an OPEN list re-reads at once (a null / empty input removes the old map); a closed list keeps no map.
    function refreshIfOpen() {
        if (visible)
            refresh()
        else
            listResult = ({})
    }

    function openFor(id, name) {
        providerName = name
        providerId = id
        if (visible)
            refresh()
        else
            open()   // onAboutToShow reads the live state
    }

    onBrowserChanged: refreshIfOpen()
    onProviderIdChanged: refreshIfOpen()
    // Every opening reads the live state (also an open() that did not come through openFor).
    onAboutToShow: refresh()

    function bannerText() {
        if (!available)
            return Discovery.unavailableText(listResult && listResult.unavailableReason !== undefined ? listResult.unavailableReason : "")
        return Discovery.completenessText(listResult.completenessKind, listResult.completenessReason)
    }

    // The data is dropped on close: the next open reads the live state again.
    onClosed: listResult = ({})

    Connections {
        target: dialog.browser
        ignoreUnknownSignals: true
        function onBrowseChanged(changedId) {
            if (dialog.visible && (changedId === "" || changedId === dialog.providerId))
                dialog.refresh()
        }
    }

    anchors.centerIn: parent
    width: Math.min(parent ? parent.width - hostWindow.dp(32) : hostWindow.dp(560), hostWindow.dp(560))
    height: Math.min(implicitHeight, overlayHeight - hostWindow.dp(32))
    modal: true
    standardButtons: Dialog.NoButton
    font.pixelSize: hostWindow.dp(12)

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
            text: qsTr("Models found by the check")
            textFormat: Text.PlainText
            color: dialog.colors.textPrimary
            font.pixelSize: dialog.hostWindow.dp(15)
            font.weight: Font.DemiBold
            elide: Text.ElideRight
        }
    }

    contentItem: ColumnLayout {
        spacing: dialog.hostWindow.dp(8)

        Text {
            objectName: "providerModelsProvider"
            Layout.fillWidth: true
            text: dialog.providerName
            textFormat: Text.PlainText
            color: dialog.colors.textSecondary
            elide: Text.ElideRight
            maximumLineCount: 1
            font.pixelSize: dialog.hostWindow.dp(11)
        }

        Text {
            objectName: "providerModelsBanner"
            Layout.fillWidth: true
            text: dialog.bannerText()
            textFormat: Text.PlainText
            color: dialog.available ? dialog.colors.textPrimary : dialog.colors.warning
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(11)
        }

        Text {
            objectName: "providerModelsCatalogNote"
            Layout.fillWidth: true
            visible: dialog.available && dialog.listResult.catalogRead !== true
            text: qsTr("The catalog could not be read; membership is unknown.")
            textFormat: Text.PlainText
            color: dialog.colors.warning
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(10)
        }

        Text {
            objectName: "providerModelsEmpty"
            Layout.fillWidth: true
            visible: dialog.available && dialog.rows.length === 0
            text: qsTr("The server returned an empty model list.")
            textFormat: Text.PlainText
            color: dialog.colors.textSecondary
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(11)
        }

        ListView {
            id: modelsList
            objectName: "providerModelsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.minimumHeight: dialog.hostWindow.dp(48)
            Layout.preferredHeight: Math.min(contentHeight, dialog.maxListHeight)
            visible: dialog.rows.length > 0
            clip: true
            boundsBehavior: Flickable.StopAtBounds
            model: dialog.rows
            ScrollBar.vertical: ScrollBar { }

            delegate: Rectangle {
                id: row
                required property var modelData
                required property int index
                objectName: "providerModelRow"
                width: ListView.view ? ListView.view.width : 0
                height: dialog.hostWindow.dp(34)
                color: index % 2 === 0 ? "transparent" : dialog.colors.inputBackground

                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: dialog.hostWindow.dp(10)
                    anchors.rightMargin: dialog.hostWindow.dp(14)
                    spacing: dialog.hostWindow.dp(10)

                    Text {
                        objectName: "providerModelRowName"
                        Layout.fillWidth: true
                        text: String(row.modelData.display)
                        textFormat: Text.PlainText
                        color: dialog.colors.textPrimary
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        font.pixelSize: dialog.hostWindow.dp(11)
                    }

                    Text {
                        objectName: "providerModelRowOwner"
                        Layout.preferredWidth: dialog.hostWindow.dp(110)
                        visible: row.modelData.hasOwnedBy === true
                        text: row.modelData.hasOwnedBy === true ? String(row.modelData.ownedBy) : ""
                        textFormat: Text.PlainText
                        color: dialog.colors.textMuted
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        font.pixelSize: dialog.hostWindow.dp(10)
                    }

                    Text {
                        objectName: "providerModelRowMembership"
                        Layout.preferredWidth: dialog.hostWindow.dp(130)
                        text: Discovery.membershipLabel(row.modelData.membership, row.modelData.catalogEnabled)
                        textFormat: Text.PlainText
                        color: row.modelData.membership === "in_catalog" ? dialog.colors.success : dialog.colors.textSecondary
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        horizontalAlignment: Text.AlignRight
                        font.pixelSize: dialog.hostWindow.dp(10)
                    }
                }
            }
        }

        Text {
            objectName: "providerModelsLimitNote"
            Layout.fillWidth: true
            text: Discovery.browserLimitText()
            textFormat: Text.PlainText
            color: dialog.colors.textMuted
            wrapMode: Text.WordWrap
            font.pixelSize: dialog.hostWindow.dp(9)
        }

        RowLayout {
            Layout.fillWidth: true

            Item { Layout.fillWidth: true }

            ProviderActionButton {
                objectName: "providerModelsCloseButton"
                text: qsTr("Close")
                hostWindow: dialog.hostWindow
                colors: dialog.colors
                onClicked: dialog.close()
            }
        }
    }
}
