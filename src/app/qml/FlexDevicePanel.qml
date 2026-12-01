// SPDX-License-Identifier: GPL-3.0-or-later
// Pannello del FlexRadio: collegamento, ricezione, trasmissione, accordatore.
//
// I controlli e il Tuner Genius XL sono quelli di Decodium 4.0 (finestra
// FlexControlWindow, provata su una FLEX-8600), ridotti a ciò che serve a un
// client che demodula da sé: qui l'audio della slice non si ascolta, quindi
// filtri, AGC e riduzioni di rumore della slice non c'entrano. Restano quello
// che decide che cosa va in aria (modo della slice, antenne, potenze, profilo,
// livello DAX) e quello che decide che cosa arriva allo spettro (canale DAX
// IQ, il WNB del panadapter).
//
// Tutto passa da `Session.nativeCommand("flex.…")` (§4.1). Lo stato si
// rilegge mezzo secondo per volta finché il pannello è visibile: la radio
// cambia sotto le dita di SmartSDR, che gira quasi sempre accanto.
import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Layouts
import DecodiumSdr

PanelFrame {
    id: root

    title: qsTr("FLEXRADIO")

    property int refresh: 0
    readonly property var status: {
        root.refresh
        return Session.nativeCommand("flex.status", {}) || ({})
    }
    readonly property var controls: {
        root.refresh
        return Session.nativeCommand("flex.controls", {}) || ({})
    }
    readonly property var tuner: {
        root.refresh
        return Session.nativeCommand("flex.tuner", {}) || ({})
    }
    readonly property var slice: root.controls.slice || ({})
    readonly property var transmit: root.controls.transmit || ({})
    readonly property var atu: root.controls.atu || ({})
    readonly property var meters: root.controls.meters || ({})
    readonly property bool ready: root.status.connected === true
    readonly property bool sliceReady: root.controls.available === true

    Timer {
        interval: 500
        repeat: true
        running: root.visible && Session.connected
        onTriggered: root.refresh++
    }

    function listOf(text) {
        return String(text || "").split(",").filter(function (s) { return s.length > 0 })
    }
    function indexIn(list, value) {
        for (let i = 0; i < list.length; ++i) {
            if (String(list[i]) === String(value))
                return i
        }
        return -1
    }
    function send(command, args) {
        const result = Session.nativeCommand(command, args || {})
        root.refresh++
        return result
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
    component Value: Text {
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: Theme.textPrimary
        horizontalAlignment: Text.AlignRight
    }
    component Section: Text {
        Layout.topMargin: Theme.spacing
        font.pixelSize: Theme.fontSmall
        font.bold: true
        color: Theme.textSecondary
    }

    // ── Collegamento ─────────────────────────────────────────────────────
    Text {
        Layout.fillWidth: true
        text: root.status.status || qsTr("Non collegato")
        font.pixelSize: Theme.fontNormal
        color: root.ready ? Theme.textPrimary : Theme.textSecondary
        wrapMode: Text.WordWrap
    }

    Text {
        Layout.fillWidth: true
        visible: text.length > 0
        text: {
            const parts = []
            if (root.status.slice)
                parts.push(qsTr("slice %1").arg(root.status.slice))
            if (root.status.sliceFrequencyMhz > 0)
                parts.push(Number(root.status.sliceFrequencyMhz).toFixed(6) + " MHz")
            if (root.status.sliceMode)
                parts.push(root.status.sliceMode)
            if (root.status.boundStation)
                parts.push(qsTr("con %1").arg(root.status.boundStation))
            if (root.status.radioVersion)
                parts.push("SmartSDR " + root.status.radioVersion)
            return parts.join(" · ")
        }
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: Theme.textSecondary
        elide: Text.ElideRight
    }

    Text {
        Layout.fillWidth: true
        visible: (root.status.warning || "").length > 0
        text: root.status.warning || ""
        font.pixelSize: Theme.fontSmall
        color: Theme.warning
        wrapMode: Text.WordWrap
    }

    // ── Ricezione ────────────────────────────────────────────────────────
    Section { text: qsTr("RICEZIONE · DAX IQ") }

    Text {
        Layout.fillWidth: true
        text: qsTr("%1 · panadapter %2 · %3 pacchetti, %4 persi")
                  .arg(root.status.passo || "—")
                  .arg(root.status.panadapter || "—")
                  .arg(root.status.pacchetti || 0)
                  .arg(root.status.persi || 0)
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        color: Theme.textSecondary
        elide: Text.ElideRight
    }

    GridLayout {
        Layout.fillWidth: true
        columns: 2
        columnSpacing: Theme.spacing
        rowSpacing: Theme.spacingTight

        Caption { text: qsTr("Canale DAX IQ") }
        DsdrComboBox {
            Layout.fillWidth: true
            model: ["1", "2", "3", "4"]
            currentIndex: Math.max(0, (root.status.daxIqChannel || 1) - 1)
            onActivated: function (index) {
                root.send("flex.setDaxChannel", { "channel": index + 1 })
            }
        }

        Caption { text: qsTr("Slice") }
        DsdrComboBox {
            Layout.fillWidth: true
            readonly property var letters: ["", "A", "B", "C", "D", "E", "F", "G", "H"]
            model: [qsTr("quella attiva")].concat(letters.slice(1))
            currentIndex: Math.max(0, letters.indexOf(root.status.preferredSlice || ""))
            onActivated: function (index) {
                root.send("flex.setPreferredSlice", { "letter": letters[index] })
            }
        }

        Caption { text: qsTr("Antenna RX") }
        DsdrComboBox {
            Layout.fillWidth: true
            enabled: root.sliceReady
            readonly property var choices: root.listOf(root.slice.ant_list)
            model: choices
            currentIndex: root.indexIn(choices, root.slice.rxant)
            onActivated: function (index) {
                root.send("flex.controls.setSliceOption", { "key": "rxant", "value": choices[index] })
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.spacing

        DsdrButton {
            implicitWidth: 64
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: "WNB"
            checkable: true
            enabled: root.sliceReady
            checked: root.slice.wnb === 1 || root.slice.wnb === true
            onToggled: root.send("flex.controls.setSliceOption", { "key": "wnb", "value": checked })
        }
        DsdrSlider {
            Layout.fillWidth: true
            enabled: root.sliceReady
            from: 0; to: 100; stepSize: 1
            value: root.slice.wnb_level !== undefined ? root.slice.wnb_level : 50
            onMoved: root.send("flex.controls.setSliceOption", { "key": "wnb_level", "value": Math.round(value) })
        }
        Value {
            Layout.preferredWidth: 32
            text: root.slice.wnb_level !== undefined ? String(root.slice.wnb_level) : "—"
        }
    }

    Note {
        text: qsTr("Il WNB della radio pulisce l'IQ del panadapter dagli impulsi larghi; "
                   + "il resto della catena di ricezione è di DECODIUM SDR.")
    }

    // ── Trasmissione ─────────────────────────────────────────────────────
    Section { text: qsTr("TRASMISSIONE") }

    GridLayout {
        Layout.fillWidth: true
        columns: 3
        columnSpacing: Theme.spacing
        rowSpacing: Theme.spacingTight

        Caption { text: qsTr("Modo della slice") }
        DsdrComboBox {
            Layout.fillWidth: true
            Layout.columnSpan: 2
            enabled: root.sliceReady
            readonly property var choices: root.listOf(root.slice.mode_list)
            model: choices
            currentIndex: root.indexIn(choices, root.slice.mode)
            onActivated: function (index) {
                root.send("flex.controls.setSliceOption", { "key": "mode", "value": choices[index] })
            }
        }

        Caption { text: qsTr("Antenna TX") }
        DsdrComboBox {
            Layout.fillWidth: true
            Layout.columnSpan: 2
            enabled: root.sliceReady
            readonly property var choices: root.listOf(root.slice.tx_ant_list)
            model: choices
            currentIndex: root.indexIn(choices, root.slice.txant)
            onActivated: function (index) {
                root.send("flex.controls.setSliceOption", { "key": "txant", "value": choices[index] })
            }
        }

        Caption { text: qsTr("Potenza") }
        DsdrSlider {
            Layout.fillWidth: true
            enabled: root.ready
            from: 0; to: 100; stepSize: 1
            value: root.transmit.rfpower !== undefined ? root.transmit.rfpower : 0
            onMoved: root.send("flex.controls.setTransmitOption", { "key": "rfpower", "value": Math.round(value) })
        }
        Value {
            Layout.preferredWidth: 40
            text: root.transmit.rfpower !== undefined ? root.transmit.rfpower + " %" : "—"
        }

        Caption { text: qsTr("Potenza di accordo") }
        DsdrSlider {
            Layout.fillWidth: true
            enabled: root.ready
            from: 0; to: 100; stepSize: 1
            value: root.transmit.tunepower !== undefined ? root.transmit.tunepower : 0
            onMoved: root.send("flex.controls.setTransmitOption", { "key": "tunepower", "value": Math.round(value) })
        }
        Value {
            Layout.preferredWidth: 40
            text: root.transmit.tunepower !== undefined ? root.transmit.tunepower + " %" : "—"
        }

        Caption { text: qsTr("Livello DAX") }
        DsdrSlider {
            Layout.fillWidth: true
            enabled: root.ready
            from: 0; to: 100; stepSize: 1
            value: root.status.daxTxGain !== undefined ? root.status.daxTxGain : 50
            onMoved: root.send("flex.setDaxTxGain", { "gain": Math.round(value) })
        }
        Value {
            Layout.preferredWidth: 40
            text: (root.status.daxTxGain !== undefined ? root.status.daxTxGain : 50) + " %"
        }

        Caption { text: qsTr("Profilo TX") }
        DsdrComboBox {
            Layout.fillWidth: true
            Layout.columnSpan: 2
            enabled: root.ready && (root.controls.txProfiles || []).length > 0
            readonly property var choices: root.controls.txProfiles || []
            model: choices
            currentIndex: root.indexIn(choices, root.controls.txProfile)
            onActivated: function (index) {
                root.send("flex.controls.loadTxProfile", { "name": choices[index] })
            }
        }
    }

    Note {
        text: qsTr("Il livello DAX è quello della voce mandata alla radio (100 = fondo scala): "
                   + "abbassalo finché l'ALC si muove appena.")
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.spacingTight

        DsdrButton {
            implicitWidth: 96
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("COMPRESSORE")
            checkable: true
            enabled: root.ready
            checked: root.transmit.compander === 1 || root.transmit.compander === true
            onToggled: root.send("flex.controls.setTransmitOption", { "key": "compander", "value": checked })
        }
        DsdrButton {
            implicitWidth: 96
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("PROCESSORE")
            checkable: true
            enabled: root.ready
            checked: root.transmit.speech_processor_enable === 1 || root.transmit.speech_processor_enable === true
            onToggled: root.send("flex.controls.setTransmitOption",
                                 { "key": "speech_processor_enable", "value": checked })
        }
        Item { Layout.fillWidth: true }
    }

    // L'accordatore interno della radio.
    RowLayout {
        Layout.fillWidth: true
        spacing: Theme.spacingTight

        Caption { text: qsTr("ATU") }
        DsdrButton {
            implicitWidth: 72
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("ACCORDA")
            enabled: root.ready
            onClicked: root.send("flex.controls.atuStart", {})
        }
        DsdrButton {
            implicitWidth: 72
            implicitHeight: 24
            fontSize: Theme.fontSmall
            text: qsTr("BYPASS")
            enabled: root.ready
            onClicked: root.send("flex.controls.atuBypass", {})
        }
        Value {
            Layout.fillWidth: true
            text: root.atu.status !== undefined ? String(root.atu.status) : ""
            elide: Text.ElideRight
        }
    }

    // Le misure di trasmissione, mentre la radio trasmette.
    Text {
        Layout.fillWidth: true
        visible: root.status.radioInTrasmissione === true
        text: qsTr("IN ARIA · %1 W · ROS %2 · ALC %3")
                  .arg(root.meters.fwdW !== undefined ? Number(root.meters.fwdW).toFixed(1) : "—")
                  .arg(root.meters.swr !== undefined ? Number(root.meters.swr).toFixed(2) : "—")
                  .arg(root.meters.alc !== undefined ? Number(root.meters.alc).toFixed(1) : "—")
        font.pixelSize: Theme.fontSmall
        font.family: Theme.monoFamily
        font.bold: true
        color: Theme.danger
    }

    Text {
        Layout.fillWidth: true
        visible: (root.controls.lastError || "").length > 0
        text: root.controls.lastError || ""
        font.pixelSize: Theme.fontSmall
        color: Theme.danger
        wrapMode: Text.WordWrap

        TapHandler { onTapped: root.send("flex.controls.clearError", {}) }
    }

    // ── Tuner Genius XL ──────────────────────────────────────────────────
    Section {
        text: qsTr("TUNER GENIUS XL")
        visible: root.tuner.connected === true || root.tuner.searching === true
    }

    Text {
        Layout.fillWidth: true
        visible: root.tuner.searching === true && root.tuner.connected !== true
        text: qsTr("Cerco l'accordatore in rete (UDP 9010)…")
        font.pixelSize: Theme.fontSmall
        color: Theme.textDisabled
    }

    ColumnLayout {
        Layout.fillWidth: true
        spacing: Theme.spacingTight
        visible: root.tuner.connected === true

        Text {
            Layout.fillWidth: true
            text: [root.tuner.nickname, root.tuner.address, root.tuner.version]
                      .filter(function (s) { return s && String(s).length > 0 }).join(" · ")
            font.pixelSize: Theme.fontSmall
            font.family: Theme.monoFamily
            color: Theme.textSecondary
            elide: Text.ElideRight
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.spacingTight

            DsdrButton {
                implicitWidth: 80
                implicitHeight: 24
                fontSize: Theme.fontSmall
                text: root.tuner.operate === true ? qsTr("OPERATE") : qsTr("STANDBY")
                checkable: true
                checked: root.tuner.operate === true
                onToggled: root.send("flex.tuner.setOperate", { "on": checked })
            }
            DsdrButton {
                implicitWidth: 72
                implicitHeight: 24
                fontSize: Theme.fontSmall
                text: qsTr("BYPASS")
                checkable: true
                checked: root.tuner.bypass === true
                onToggled: root.send("flex.tuner.setBypass", { "on": checked })
            }
            DsdrButton {
                implicitWidth: 72
                implicitHeight: 24
                fontSize: Theme.fontSmall
                text: root.tuner.tuning === true ? qsTr("ACCORDO…") : qsTr("ACCORDA")
                enabled: root.tuner.tuning !== true
                onClicked: root.send("flex.tuner.autotune", {})
            }
            Item { Layout.fillWidth: true }
        }

        Text {
            Layout.fillWidth: true
            text: qsTr("%1 W · ROS %2")
                      .arg(Number(root.tuner.forwardWatts || 0).toFixed(1))
                      .arg(root.tuner.swrValid === true ? Number(root.tuner.swr).toFixed(2) : "—")
            font.pixelSize: Theme.fontSmall
            font.family: Theme.monoFamily
            color: Theme.textPrimary
        }

        Note {
            visible: root.tuner.operate === true
            text: qsTr("L'accordatore manda in trasmissione la radio per un attimo.")
        }

        Text {
            Layout.fillWidth: true
            visible: (root.tuner.error || "").length > 0
            text: root.tuner.error || ""
            font.pixelSize: Theme.fontSmall
            color: Theme.danger
            wrapMode: Text.WordWrap

            TapHandler { onTapped: root.send("flex.tuner.clearError", {}) }
        }
    }

    // ── Il registro ──────────────────────────────────────────────────────
    Note {
        visible: (root.status.registro || "").length > 0
        text: qsTr("Registro del dialogo con la radio: %1").arg(root.status.registro || "")
    }
}
