// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/TciProtocol.h"

#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dsdr::core::tci {

QList<Command> parseCommands(const QString &text)
{
    QList<Command> out;
    const QStringList pieces = text.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    for (const QString &piece : pieces) {
        const QString trimmed = piece.trimmed();
        if (trimmed.isEmpty())
            continue;
        Command command;
        const int colon = trimmed.indexOf(QLatin1Char(':'));
        if (colon < 0) {
            command.name = trimmed.toLower();
        } else {
            command.name = trimmed.left(colon).trimmed().toLower();
            const QStringList args = trimmed.mid(colon + 1).split(QLatin1Char(','));
            for (const QString &arg : args)
                command.args.append(arg.trimmed());
        }
        if (!command.name.isEmpty())
            out.append(command);
    }
    return out;
}

bool parseBool(const QString &value, bool &out)
{
    if (value.compare(QLatin1String("true"), Qt::CaseInsensitive) == 0) {
        out = true;
        return true;
    }
    if (value.compare(QLatin1String("false"), Qt::CaseInsensitive) == 0) {
        out = false;
        return true;
    }
    return false;
}

QString modeName(DemodMode mode)
{
    switch (mode) {
    case DemodMode::Usb:  return QStringLiteral("USB");
    case DemodMode::Lsb:  return QStringLiteral("LSB");
    case DemodMode::Cw:
    case DemodMode::Cwr:  return QStringLiteral("CW");
    case DemodMode::Am:   return QStringLiteral("AM");
    case DemodMode::Sam:  return QStringLiteral("SAM");
    case DemodMode::Fm:   return QStringLiteral("WFM");
    case DemodMode::Nfm:  return QStringLiteral("NFM");
    case DemodMode::DigU: return QStringLiteral("DIGU");
    case DemodMode::DigL: return QStringLiteral("DIGL");
    case DemodMode::Iq:   return QStringLiteral("SPEC");
    case DemodMode::Dsb:  return QStringLiteral("DSB");
    }
    return QStringLiteral("USB");
}

bool modeFromName(const QString &name, DemodMode &mode)
{
    const QString upper = name.trimmed().toUpper();
    if (upper == QLatin1String("USB"))
        mode = DemodMode::Usb;
    else if (upper == QLatin1String("LSB"))
        mode = DemodMode::Lsb;
    else if (upper == QLatin1String("CW"))
        mode = DemodMode::Cw;
    else if (upper == QLatin1String("AM"))
        mode = DemodMode::Am;
    else if (upper == QLatin1String("SAM"))
        mode = DemodMode::Sam;
    else if (upper == QLatin1String("WFM"))
        mode = DemodMode::Fm;
    else if (upper == QLatin1String("NFM") || upper == QLatin1String("FM"))
        mode = DemodMode::Nfm;
    else if (upper == QLatin1String("DIGU"))
        mode = DemodMode::DigU;
    else if (upper == QLatin1String("DIGL"))
        mode = DemodMode::DigL;
    else if (upper == QLatin1String("SPEC"))
        mode = DemodMode::Iq;
    else if (upper == QLatin1String("DSB"))
        mode = DemodMode::Dsb;
    else
        return false;
    return true;
}

QString modulationsList()
{
    return QStringLiteral("AM,SAM,DSB,LSB,USB,CW,NFM,DIGL,DIGU,WFM,SPEC");
}

bool sampleTypeFromName(const QString &name, SampleType &type)
{
    const QString lower = name.trimmed().toLower();
    if (lower == QLatin1String("int16"))
        type = SampleType::Int16;
    else if (lower == QLatin1String("int24"))
        type = SampleType::Int24;
    else if (lower == QLatin1String("int32"))
        type = SampleType::Int32;
    else if (lower == QLatin1String("float32"))
        type = SampleType::Float32;
    else
        return false;
    return true;
}

QString sampleTypeName(SampleType type)
{
    switch (type) {
    case SampleType::Int16:   return QStringLiteral("int16");
    case SampleType::Int24:   return QStringLiteral("int24");
    case SampleType::Int32:   return QStringLiteral("int32");
    case SampleType::Float32: return QStringLiteral("float32");
    }
    return QStringLiteral("float32");
}

int bytesPerSample(SampleType type)
{
    switch (type) {
    case SampleType::Int16:   return 2;
    case SampleType::Int24:   return 3;
    case SampleType::Int32:   return 4;
    case SampleType::Float32: return 4;
    }
    return 4;
}

QByteArray streamFrame(quint32 receiver, quint32 sampleRate, SampleType format,
                       StreamType type, quint32 channels,
                       const float *samples, quint32 sampleCount)
{
    const int width = bytesPerSample(format);
    QByteArray frame(kStreamHeaderBytes + static_cast<int>(sampleCount) * width, '\0');
    auto *p = reinterpret_cast<uchar *>(frame.data());

    const quint32 header[8] = {
        receiver, sampleRate, static_cast<quint32>(format), 0u /* codec */,
        0u /* crc */, sampleCount, static_cast<quint32>(type), channels,
    };
    for (int i = 0; i < 8; ++i)
        qToLittleEndian<quint32>(header[i], p + i * 4);

    uchar *out = p + kStreamHeaderBytes;
    for (quint32 i = 0; i < sampleCount; ++i) {
        float value = samples ? samples[i] : 0.0f;
        if (!std::isfinite(value))
            value = 0.0f;
        switch (format) {
        case SampleType::Float32: {
            quint32 bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            qToLittleEndian<quint32>(bits, out);
            break;
        }
        case SampleType::Int16: {
            const double scaled = std::clamp(static_cast<double>(value), -1.0, 1.0) * 32767.0;
            qToLittleEndian<qint16>(static_cast<qint16>(std::lround(scaled)), out);
            break;
        }
        case SampleType::Int24: {
            const double scaled = std::clamp(static_cast<double>(value), -1.0, 1.0) * 8388607.0;
            const qint32 v = static_cast<qint32>(std::lround(scaled));
            out[0] = static_cast<uchar>(v & 0xFF);
            out[1] = static_cast<uchar>((v >> 8) & 0xFF);
            out[2] = static_cast<uchar>((v >> 16) & 0xFF);
            break;
        }
        case SampleType::Int32: {
            const double scaled = std::clamp(static_cast<double>(value), -1.0, 1.0) * 2147483647.0;
            qToLittleEndian<qint32>(static_cast<qint32>(std::llround(scaled)), out);
            break;
        }
        }
        out += width;
    }
    return frame;
}

} // namespace dsdr::core::tci
