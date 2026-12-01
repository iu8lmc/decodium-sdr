// SPDX-License-Identifier: GPL-3.0-or-later
// Pannello del Xiegu G7250: la rete del corpo radio, il CI-V e la scheda
// audio della USB del pannello.
//
// Niente qui è stato provato su un G7250 vero, e il pannello lo dice. Le
// cose che servono a chi lo prova per la prima volta sono in vista:
// l'indirizzo di rete (di fabbrica 192.168.3.199), lo scambio di I e Q se lo
// spettro esce specchiato, l'uscita audio verso la radio e il promemoria del
// DIG-ON, senza il quale la radio trasmette dal microfono.
//
// Tutto passa da `Session.nativeCommand("xiegu.…")` (§4.1).
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import DecodiumSdr

PanelFrame {
    id: root

    title: qsTr("XIEGU G7250")

    property int refresh: 0
    readonly property var status: {
        root.refresh
        return Session.nativeCommand("xiegu.status", {}) || ({})
    }
    readonly property var outputs: {
        root.refresh
        return root.visible ? (Session.nativeCommand("xiegu.outputs", {}) || []) : []
    }
    readonly property bool iqFlowing: root.status.iqFlowing === true
    readonly property bool catOpen: root.status.catOpen === true

    Timer {
        interval: 500
        repeat: true
        running: root.visible && Session.connected
        onTriggered: root.refresh++
    }

    function send(command, args) {
        const result = Session.nativeCommand(command, args || {})
        root.refresh++
        return result
    }
    function outputIndex(name) {
        for (let i = 0; i < root.outputs.length; ++i) {
            if (root.outputs[i].name === name)
                return i
        }
        return -1
    }

    component Caption: Text {
        font.pixelSize: Theme.fontSmall
        color: Theme.textSecondary
    }
    component Note: Text {
        Layout.fillWidth: true
        font.pixelSize: Theme.fontSmall
        color: Theme.textDisabled
        wrapMode: Text.WordWrap
    }
    component Section: Text {
        Layout.topMargin: Theme.spacing
        font.pixelSize: Theme.fontSmall
        font.bold: true
        color: Theme.textSecondary
    }

    Text {
        Layout.fillWidth: true
        text: root.status.radio || qsTr("Xiegu G7250")
        font.pixelSize: Theme.fontNormal
        color: root.catOpen ? Theme.textPrimary : Theme.textSecondary
        elide: Text.ElideRight
    }

    // ── Ricezione dalla rete ────────────────────────────────────────────
    Section { text: qsTr("RICEZIONE · RETE") }

    Text {
        Layout.fillWidth: true
        text: root.iqFlowing
              ? qsTr("in ricezione · %1 pacchetti").arg(root.status.iqPackets || 0)
              : (root.status.iqPackets > 0 ? qsTr("IQ fermo da %1 s").arg(Math.round((root.status.msSinceIq || 0) / 1000))
                                           : qsTr("nessun IQ ancora"))
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: root.iqFlowing ? Theme.success : Theme.warning
        elide: Text.ElideRight
    }

    Text {
        Layout.fillWidth: true
        visible: (root.status.iqForeign || 0) > 0 || (root.status.retunes || 0) > 0
        text: qsTr("%1 datagrammi da altri indirizzi · sintonia rimandata %2 volte")
                  .arg(root.status.iqForeign || 0)
                  .arg(root.status.retunes || 0)
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: Theme.textSecondary
        elide: Text.ElideRight
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.spacing

        Caption { text: qsTr("Indirizzo") }
        TextField {
            id: addressField
            Layout.fillWidth: true
            text: root.status.lanAddress || "192.168.3.199"
            placeholderText: "192.168.3.199"
            font.pixelSize: Theme.fontNormal
            font.family: Theme.monoFamily
            color: Theme.textPrimary
            placeholderTextColor: Theme.textDisabled
            selectByMouse: true
            onAccepted: root.send("xiegu.setAddress", { "address": text })
        }
        DsdrButton {
            implicitWidth: 72
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("APPLICA")
            onClicked: root.send("xiegu.setAddress", { "address": addressField.text })
        }
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.spacing

        DsdrButton {
            implicitWidth: 96
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("SCAMBIA I/Q")
            checkable: true
            checked: root.status.swapIq === true
            onToggled: root.send("xiegu.setSwapIq", { "swap": checked })
        }
        Note {
            text: qsTr("se una portante sopra la frequenza compare a sinistra")
        }
    }

    // ── Trasmissione ────────────────────────────────────────────────────
    Section { text: qsTr("TRASMISSIONE") }

    Text {
        Layout.fillWidth: true
        text: {
            if (!root.catOpen)
                return qsTr("CI-V non aperto: niente PTT")
            const parts = [qsTr("CI-V %1, %2 baud").arg(root.status.catPort || "—").arg(root.status.catBaud || 0)]
            if (root.status.ptt === true)
                parts.push(qsTr("IN TRASMISSIONE"))
            else if (root.status.pttKnown === true)
                parts.push(qsTr("in ricezione"))
            return parts.join(" · ")
        }
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: root.status.ptt === true ? Theme.danger : Theme.textSecondary
        elide: Text.ElideRight
    }

    GridLayout {
        Layout.fillWidth: true
        columns: 2
        columnSpacing: Theme.spacing
        rowSpacing: Theme.spacingTight

        Caption { text: qsTr("Uscita audio") }
        DsdrComboBox {
            Layout.fillWidth: true
            model: root.outputs.map(function (o) { return o.name })
            currentIndex: root.outputIndex(root.status.audioOutput || "")
            onActivated: function (index) {
                root.send("xiegu.setAudioOutput", { "id": root.outputs[index].id })
            }
        }
    }

    Note {
        text: qsTr("Sulla radio il DIG-ON deve essere acceso: senza, trasmette dal microfono e non dalla scheda audio USB.")
    }
    Note {
        text: qsTr("Non ancora provato su un G7250 vero: protocollo di rete ricostruito da altri, CI-V delle Icom. Il PTT si rilascia da sé dopo 6 s senza voce e dopo 2 minuti.")
    }
}
