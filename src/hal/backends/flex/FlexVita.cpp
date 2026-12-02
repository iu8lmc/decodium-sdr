// SPDX-License-Identifier: GPL-3.0-or-later
//
// Origine: Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon),
// src/net/flex/FlexVita.cpp e FlexVitaStream.cpp (FlexTxPacer::buildPacket)
// al commit a28f0551 — GPL-3.0, stesso autore (IU8LMC). Provato su una
// FLEX-8600 vera fra il 28 e il 30/11/2026. La lettura dei campioni IQ è quella
// che DECODIUM SDR aveva già. Vedi FlexVita.h per le modifiche.
#include "hal/backends/flex/FlexVita.h"

#include <QtEndian>

#include <cmath>
#include <cstring>

namespace dsdr::hal::flex {

namespace {

// Parola d'intestazione (VITA 49.2 §5.1.1), big-endian sul filo:
//   31..28 tipo   27 C (class ID)   26 T (coda)   25..24 riservati
//   23..22 TSI    21..20 TSF        19..16 contatore   15..0 dimensione in parole
constexpr uint32_t kClassIdPresentBit = 1u << 27;
constexpr uint32_t kTrailerPresentBit = 1u << 26;

/// Intestazione, flusso, class ID, timestamp intero e frazionario.
constexpr int kDataHeaderBytes = 28;

uint32_t readU32(const uint8_t* p)
{
    return qFromBigEndian<quint32>(p);
}

} // namespace

bool parseVitaPacket(const uint8_t* data, int size, VitaPacket& out)
{
    if (!data || size < 4)
        return false;

    const uint32_t word0 = readU32(data);

    out = VitaPacket{};
    out.type        = static_cast<VitaPacketType>((word0 >> 28) & 0x0F);
    out.hasClassId  = (word0 & kClassIdPresentBit) != 0;
    out.hasTrailer  = (word0 & kTrailerPresentBit) != 0;
    out.tsi         = static_cast<Tsi>((word0 >> 22) & 0x03);
    out.tsf         = static_cast<Tsf>((word0 >> 20) & 0x03);
    out.packetCount = static_cast<uint8_t>((word0 >> 16) & 0x0F);
    out.sizeWords   = static_cast<uint16_t>(word0 & 0xFFFF);

    int offset = 4;

    if (out.hasStreamId()) {
        if (size < offset + 4)
            return false;
        out.streamId = readU32(data + offset);
        offset += 4;
    }

    if (out.hasClassId) {
        if (size < offset + 8)
            return false;
        // Parola 2: l'OUI nei 24 bit bassi. Parola 3: classe informativa sopra,
        // classe del pacchetto sotto.
        out.classId.oui              = readU32(data + offset) & 0x00FFFFFFu;
        const uint32_t classWord     = readU32(data + offset + 4);
        out.classId.informationClass = static_cast<uint16_t>(classWord >> 16);
        out.classId.packetClass      = static_cast<uint16_t>(classWord & 0xFFFFu);
        offset += 8;
    }

    if (out.tsi != Tsi::None) {
        if (size < offset + 4)
            return false;
        out.integerTimestamp = readU32(data + offset);
        offset += 4;
    }

    if (out.tsf != Tsf::None) {
        if (size < offset + 8)
            return false;
        out.fractionalTimestamp = (static_cast<uint64_t>(readU32(data + offset)) << 32)
                                | readU32(data + offset + 4);
        offset += 8;
    }

    int end = size;
    if (out.hasTrailer) {
        if (size < offset + 4)
            return false;
        end -= 4;
        out.trailer = readU32(data + end);
    }

    // La dimensione dichiarata comanda quando sta dentro il datagramma: uno
    // allungato dalla rete darebbe al decodificatore una coda di zeri. Una
    // dimensione più grande del datagramma vuol dire un pacchetto troncato, e
    // si rifiuta invece di leggere oltre.
    const int declared = static_cast<int>(out.sizeWords) * 4;
    if (declared > size)
        return false;
    if (declared >= offset && declared <= end)
        end = declared - (out.hasTrailer ? 4 : 0);

    if (end < offset)
        return false;

    out.payload       = data + offset;
    out.payloadOffset = offset;
    out.payloadBytes  = end - offset;
    return true;
}

std::size_t decodeIq(const VitaPacket& packet, float* out)
{
    if (!out || !packet.payload || !packet.isFlexSignalData())
        return 0;

    // Il formato lo dichiara il pacchetto. Un canale solo, o una precisione
    // diversa da trentadue bit, non è un flusso IQ e si salta: interpretarlo
    // lo stesso darebbe campioni plausibili e sbagliati, che è il modo
    // peggiore di essere rotti.
    if (!packet.isPair32())
        return 0;

    const int values = (packet.payloadBytes / 8) * 2;
    if (values < 2)
        return 0;

    const uint8_t* p = packet.payload;

    // Il DAX IQ (classi 0x02E3–0x02E6) è l'eccezione del protocollo: i float
    // viaggiano **little-endian** e in scala ±32768, non in ordine di rete e
    // non in ±1. Lo dicono FlexLib (VitaIFDataPacket: le classi «wide» si
    // copiano senza scambio e si moltiplicano per 1/32768, mentre l'audio
    // 0x03E3 si scambia) e AetherSDR (DaxIqModel: payload_endian=little).
    // Letti big-endian diventano numeri denormalizzati, cioè zero: spettro
    // piatto e nessun audio, senza un errore da nessuna parte.
    if (isDaxIqClass(packet.classId.packetClass)) {
        constexpr float kScale = 1.0f / 32768.0f;
        for (int i = 0; i < values; ++i) {
            const quint32 bits = qFromLittleEndian<quint32>(p + i * 4);
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            // Un NaN o un infinito avvelenerebbe tutta la catena DSP a valle.
            out[i] = std::isfinite(value) ? value * kScale : 0.0f;
        }
        return static_cast<std::size_t>(values / 2);
    }

    // Tutto il resto viaggia in ordine di rete: leggere com'è in memoria
    // funzionerebbe solo su una macchina big endian, e le nostre non lo sono.
    if (packet.isFloat()) {
        for (int i = 0; i < values; ++i) {
            const quint32 bits = qFromBigEndian<quint32>(p + i * 4);
            float value = 0.0f;
            std::memcpy(&value, &bits, sizeof(value));
            out[i] = value;
        }
    } else {
        // Interi in virgola fissa a 32 bit. È la forma che FlexLib stessa
        // aveva scambiato per virgola mobile: il risultato non è silenzio, ma
        // numeri assurdi elaborati diligentemente dal DSP — rumore che sembra
        // una banda.
        constexpr float kScale = 1.0f / 2147483648.0f;   // 2^31
        for (int i = 0; i < values; ++i) {
            const auto raw = static_cast<qint32>(qFromBigEndian<quint32>(p + i * 4));
            out[i] = static_cast<float>(raw) * kScale;
        }
    }

    return static_cast<std::size_t>(values / 2);
}

void buildFlexDataPacket(QByteArray&    out,
                         VitaPacketType type,
                         uint32_t       streamId,
                         FlexClass      packetClass,
                         const char*    payload,
                         int            payloadBytes,
                         uint8_t        packetCount,
                         uint64_t       sampleCount)
{
    const int packetBytes = kDataHeaderBytes + payloadBytes;
    const uint16_t sizeWords = static_cast<uint16_t>((packetBytes + 3) / 4);

    // Stessa misura del pacchetto prima: nessuna allocazione.
    out.resize(sizeWords * 4);
    auto* w = reinterpret_cast<uchar*>(out.data());

    const uint32_t word0 = (static_cast<uint32_t>(type) << 28)
                         | kClassIdPresentBit
                         | (static_cast<uint32_t>(Tsi::Other) << 22)
                         | (static_cast<uint32_t>(Tsf::SampleCount) << 20)
                         | (static_cast<uint32_t>(packetCount & 0x0F) << 16)
                         | sizeWords;

    qToBigEndian<quint32>(word0, w);
    qToBigEndian<quint32>(streamId, w + 4);
    qToBigEndian<quint32>(kFlexOui, w + 8);
    qToBigEndian<quint32>((static_cast<uint32_t>(kFlexInformationClass) << 16)
                              | static_cast<uint32_t>(packetClass),
                          w + 12);
    // Timestamp intero: nessuno (TSI=Other). Frazionario: il conteggio dei
    // campioni, su due parole.
    qToBigEndian<quint32>(0u, w + 16);
    qToBigEndian<quint32>(static_cast<quint32>(sampleCount >> 32), w + 20);
    qToBigEndian<quint32>(static_cast<quint32>(sampleCount & 0xFFFFFFFFull), w + 24);

    if (payloadBytes > 0)
        std::memcpy(out.data() + kDataHeaderBytes, payload, static_cast<size_t>(payloadBytes));
    // Il resto della parola, se il carico non è multiplo di quattro.
    for (int i = kDataHeaderBytes + payloadBytes; i < out.size(); ++i)
        out[i] = '\0';
}

QByteArray buildFlexDataPacket(VitaPacketType type,
                               uint32_t       streamId,
                               FlexClass      packetClass,
                               const char*    payload,
                               int            payloadBytes,
                               uint8_t        packetCount,
                               uint64_t       sampleCount)
{
    QByteArray out;
    buildFlexDataPacket(out, type, streamId, packetClass, payload, payloadBytes, packetCount,
                        sampleCount);
    return out;
}

void buildTxAudioPacket(QByteArray& out, QByteArray& scratch, quint32 streamId,
                        quint8 packetCount, quint64 sampleCount,
                        const float* samples, int count)
{
    if (!samples || count <= 0) {
        out.clear();
        return;
    }

    scratch.resize(count * 2 * static_cast<int>(sizeof(float)));
    auto* payload = reinterpret_cast<uchar*>(scratch.data());
    for (int i = 0; i < count; ++i) {
        // Big-endian, come tutto in un VITA-49: si passa per l'intero perché
        // i byte di un float non si scambiano altrimenti. Due canali uguali:
        // il flusso è stereo perché il formato lo è, e mandare la voce su un
        // canale solo darebbe metà livello.
        quint32 bits = 0;
        std::memcpy(&bits, &samples[i], sizeof bits);
        qToBigEndian<quint32>(bits, payload + i * 8);
        qToBigEndian<quint32>(bits, payload + i * 8 + 4);
    }
    buildFlexDataPacket(out, VitaPacketType::IfDataWithStream, streamId, FlexClass::DaxAudio,
                        scratch.constData(), scratch.size(), packetCount, sampleCount);
}

QByteArray buildTxAudioPacket(quint32 streamId, quint8 packetCount, quint64 sampleCount,
                              const float* samples, int count)
{
    QByteArray out;
    QByteArray scratch;
    buildTxAudioPacket(out, scratch, streamId, packetCount, sampleCount, samples, count);
    return out;
}

} // namespace dsdr::hal::flex
