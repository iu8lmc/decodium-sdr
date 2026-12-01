// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — SmartSDR: le righe che il backend compone e i numeri che
// legge.
//
// Le righe del canale di comando le legge e le scrive `FlexApiClient`, che
// viene da Decodium 4.0 ed è provato su una radio vera. Qui restano le cose
// che servono solo a DECODIUM SDR: il nome della radio da mostrare, gli
// identificativi dei flussi, e i comandi che aprono un flusso **DAX IQ**.
//
// ── Gli identificativi ───────────────────────────────────────────────────
//
// Un flusso (o un client) si nomina sempre in esadecimale: con lo "0x" nelle
// righe di stato ("stream 0x84000002"), **senza** nelle risposte ai comandi
// ("R15|0|84000002"). Letto in base 10 quel 84000002 diventava 0x0501BD02 e la
// radio buttava via tutti i pacchetti di trasmissione: è successo alla prima
// prova di Decodium 4.0 su una FLEX-8600, il 28/11/2026.
//
// ── Il flusso DAX IQ ─────────────────────────────────────────────────────
//
// **Questa sequenza non è stata provata su una radio vera.** Quello che è
// provato (Decodium 4.0, FLEX-8600) è la sintassi dei flussi DAX audio:
// `stream create type=dax_rx dax_channel=<n>`. Il DAX IQ si chiede nella
// stessa forma, che è quella di FlexLib dalla versione 3:
//
//   1. client udpport <porta>                         dove mandare i flussi
//   2. display pan set <pan> daxiq_channel=<n>        il canale sul panadapter
//   3. stream create type=dax_iq daxiq_channel=<n>    il flusso, verso di noi
//   4. stream set <flusso> daxiq_rate=<velocità>      24, 48, 96 o 192 kS/s
//
// Il panadapter è quello della slice che si usa (quella di SmartSDR, se c'è
// una stazione a cui legarsi), oppure uno nostro (`display panafall create`).
// Se la radio rifiuta un passo si prova una volta la forma che DECODIUM SDR
// usava prima, e il diario dice quale delle due è passata.
#pragma once

#include <QMap>
#include <QString>

namespace dsdr::hal::flex {

/// Il modello e quello che l'operatore ha scritto nella radio.
QString describeRadio(const QMap<QString, QString> &fields);

/// L'identificativo di un flusso o di un client, con o senza "0x": sempre
/// esadecimale. Zero se non si legge.
quint32 parseStreamId(const QString &text);

/// Come lo vuole la radio nei comandi: "0x" e otto cifre.
QString hexId(quint32 id);

QString commandUdpPort(quint16 port);

/// Il panadapter nostro, quando non ce n'è uno da usare.
QString commandCreatePanafall(int width, int height);
QString commandCreatePanadapterLegacy(int width, int height);

QString commandSetPanDaxIq(const QString &pan, int channel);
QString commandCreateDaxIqStream(int channel);
QString commandCreateDaxIqStreamLegacy(int channel, const QString &clientIp, quint16 port);
QString commandSetDaxIqRate(quint32 streamId, int sampleRate);
QString commandBindDaxIqLegacy(int channel, const QString &pan, int sampleRate,
                               quint32 clientHandle);

/// Il centro del panadapter. In **megahertz**: è l'unità della radio, e
/// mandargliela in hertz la manderebbe a sintonizzarsi quattordici milioni di
/// megahertz più in là.
QString commandPanCenter(const QString &pan, qint64 hz);

QString commandRemoveStream(quint32 streamId);

} // namespace dsdr::hal::flex
