// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — il TCI, la parte che non tocca la rete.
//
// Il TCI (Transceiver Control Interface) è il protocollo con cui ExpertSDR si
// lascia comandare dai programmi di stazione: testo su WebSocket per i
// comandi (`vfo:0,0,14074000;`), e blocchi binari con un'intestazione di 64
// byte per l'audio. Qui lo parliamo dal lato del **server**: sono i logger e
// i programmi dei modi digitali a collegarsi a noi, come farebbero con
// ExpertSDR.
//
// Scritto dai fatti del protocollo pubblico (documento «TCI Protocol» di
// Expert Electronics) e dal comportamento osservato dei client; nessun codice
// altrui copiato.
#pragma once

#include "common/Types.h"

#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

namespace dsdr::core::tci {

/// Un comando: `nome:arg1,arg2;`. Il nome è già in minuscolo.
struct Command
{
    QString name;
    QStringList args;
};

/// Spezza un messaggio di testo nei suoi comandi. Un messaggio ne può portare
/// più d'uno, separati da `;`. I comandi vuoti si saltano.
QList<Command> parseCommands(const QString &text);

/// `true`/`false`, senza badare alle maiuscole.
bool parseBool(const QString &value, bool &out);

/// Il nome TCI di un modo (`USB`, `DIGU`, `WFM`…).
QString modeName(DemodMode mode);
/// Il modo di un nome TCI, in qualsiasi cassa. `false` se non lo conosciamo.
bool modeFromName(const QString &name, DemodMode &mode);
/// L'elenco per `modulations_list`.
QString modulationsList();

enum class StreamType : quint32 {
    Iq = 0,
    RxAudio = 1,
    TxAudio = 2,
    TxChrono = 3,
    LineOut = 4,
};

enum class SampleType : quint32 {
    Int16 = 0,
    Int24 = 1,
    Int32 = 2,
    Float32 = 3,
};

/// Sedici interi a 32 bit, little-endian: ricevitore, frequenza di
/// campionamento, formato, codec, crc, lunghezza (in **campioni**, non in
/// frame), tipo, canali, e otto riservati.
constexpr int kStreamHeaderBytes = 64;

bool sampleTypeFromName(const QString &name, SampleType &type);
QString sampleTypeName(SampleType type);
int bytesPerSample(SampleType type);

/// Un blocco audio pronto da spedire. `samples` è interlacciato, ±1, e
/// `sampleCount` conta i campioni (frame × canali).
QByteArray streamFrame(quint32 receiver, quint32 sampleRate, SampleType format,
                       StreamType type, quint32 channels,
                       const float *samples, quint32 sampleCount);

} // namespace dsdr::core::tci
