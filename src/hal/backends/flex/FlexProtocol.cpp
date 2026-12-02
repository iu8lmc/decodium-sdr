// SPDX-License-Identifier: GPL-3.0-or-later
//
// parseStreamId e hexId vengono da Decodium 4.0
// (github.com/iu8lmc/Decodium-4.0-Core-Shannon, src/net/flex/FlexRadioLink.cpp
// al commit a28f0551 — GPL-3.0, stesso autore), provati su una FLEX-8600.
#include "hal/backends/flex/FlexProtocol.h"

#include <QStringList>

namespace dsdr::hal::flex {

QString describeRadio(const QMap<QString, QString> &fields)
{
    const QString model = fields.value(QStringLiteral("model"));
    const QString nickname = fields.value(QStringLiteral("nickname"));
    const QString callsign = fields.value(QStringLiteral("callsign"));

    QStringList parts;
    if (!model.isEmpty())
        parts << model;
    // Il soprannome e il nominativo sono quelli che l'operatore ha scritto
    // nella radio: in una stazione con due Flex sono l'unico modo di sapere
    // quale delle due si sta guardando.
    if (!nickname.isEmpty() && nickname != model)
        parts << nickname;
    if (!callsign.isEmpty())
        parts << callsign;
    return parts.join(QStringLiteral(" · "));
}

quint32 parseStreamId(const QString &text)
{
    QString token = text.trimmed().section(QLatin1Char(' '), 0, 0);
    // "0x40000000,0x42000000": il primo è quello che si è chiesto.
    token = token.section(QLatin1Char(','), 0, 0);
    // "pan=0x40000001 waterfall=0x42000001": la forma con il nome davanti.
    if (token.contains(QLatin1Char('=')))
        token = token.section(QLatin1Char('='), 1);
    if (token.startsWith(QLatin1String("0x"), Qt::CaseInsensitive))
        token = token.mid(2);
    bool ok = false;
    const quint32 id = token.toUInt(&ok, 16);
    return ok ? id : 0;
}

QString hexId(quint32 id)
{
    return QStringLiteral("0x%1").arg(id, 8, 16, QLatin1Char('0'));
}

QString commandUdpPort(quint16 port)
{
    return QStringLiteral("client udpport %1").arg(port);
}

QString commandCreatePanafall(int width, int height)
{
    return QStringLiteral("display panafall create x=%1 y=%2").arg(width).arg(height);
}

QString commandCreatePanadapterLegacy(int width, int height)
{
    return QStringLiteral("display pan create x=%1 y=%2").arg(width).arg(height);
}

QString commandSetPanDaxIq(const QString &pan, int channel)
{
    return QStringLiteral("display pan set %1 daxiq_channel=%2").arg(pan).arg(channel);
}

QString commandCreateDaxIqStream(int channel)
{
    return QStringLiteral("stream create type=dax_iq daxiq_channel=%1").arg(channel);
}

QString commandCreateDaxIqStreamLegacy(int channel, const QString &clientIp, quint16 port)
{
    // L'indirizzo si dice per esteso: su una macchina con più schede di rete
    // la radio non può indovinare su quale si vogliano ricevere i campioni.
    return QStringLiteral("stream create daxiq=%1 ip=%2 port=%3")
        .arg(channel).arg(clientIp).arg(port);
}

QString commandSetDaxIqRate(quint32 streamId, int sampleRate)
{
    return QStringLiteral("stream set %1 daxiq_rate=%2").arg(hexId(streamId)).arg(sampleRate);
}

QString commandBindDaxIqLegacy(int channel, const QString &pan, int sampleRate,
                               quint32 clientHandle)
{
    return QStringLiteral("dax iq s %1 pan=%2 daxiq_rate=%3 client_handle=%4")
        .arg(channel).arg(pan).arg(sampleRate).arg(hexId(clientHandle));
}

QString commandPanCenter(const QString &pan, qint64 hz)
{
    return QStringLiteral("display pan set %1 center=%2")
        .arg(pan)
        .arg(static_cast<double>(hz) / 1e6, 0, 'f', 6);
}

QString commandRemoveStream(quint32 streamId)
{
    return QStringLiteral("stream remove %1").arg(hexId(streamId));
}

} // namespace dsdr::hal::flex
