// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — i pacchetti VITA-49 di un FlexRadio.
//
// Origine: la lettura generica dell'intestazione, i codici di classe e la
// forma dei pacchetti di trasmissione vengono da Decodium 4.0
// (github.com/iu8lmc/Decodium-4.0-Core-Shannon, src/net/flex/FlexVita.h al
// commit a28f0551 — GPL-3.0, stesso autore), provati su una FLEX-8600 vera fra
// il 28 e il 30/11/2026. La lettura dei campioni IQ dal campo di bit della
// classe è quella che DECODIUM SDR aveva già (prima di questa revisione).
//
// Modifiche rispetto a Decodium 4.0: namespace dsdr::hal::flex; i codici di
// classe del DAX IQ; la lettura dei campioni IQ; la costruzione di un
// pacchetto dentro un buffer di chi chiama, perché a PTT premuto non si
// alloca (CONSTITUTION §5).
//
// Una parola d'intestazione da 32 bit, poi i campi facoltativi che dichiara,
// nell'ordine fisso dello standard: identificativo del flusso, class ID,
// timestamp intero, timestamp frazionario; poi il carico utile e una parola di
// coda facoltativa. Si legge lo standard, non "28 byte e poi i dati": un
// pacchetto che omette un campo, o un firmware che ne aggiunge uno, si legge lo
// stesso.
//
// Nei FlexRadio il class ID ha OUI 0x001C2D e classe informativa 0x534C; quello
// che distingue l'IQ dall'audio, dai meter e dalla scoperta è la classe del
// pacchetto. Il tipo di pacchetto conta anche lui: l'audio DAX e l'IQ viaggiano
// come IF Data (tipo 1), FFT, meter, Opus e scoperta come Extension Data
// (tipo 3).
//
// **Il codice di classe è anche un campo di bit**, e per i flussi di campioni
// lo si legge così invece di confrontarlo con una tabella: dice quanti bit per
// campione, quanti canali, e se sono in virgola mobile IEEE-754. Un flusso
// che dichiara un formato che non sappiamo leggere si salta e si dice, invece
// di consegnare campioni plausibili — cioè rumore che sembra una banda, che è
// il difetto che ha avuto FlexLib.
#pragma once

#include <QByteArray>

#include <cstddef>
#include <cstdint>

namespace dsdr::hal::flex {

enum class VitaPacketType : uint8_t {
    IfData             = 0,
    IfDataWithStream   = 1,
    ExtData            = 2,
    ExtDataWithStream  = 3,
    IfContext          = 4,
    ExtContext         = 5,
    Command            = 6,
    ExtCommand         = 7,
};

enum class Tsi : uint8_t { None = 0, Utc = 1, Gps = 2, Other = 3 };
enum class Tsf : uint8_t { None = 0, SampleCount = 1, RealTime = 2, FreeRunning = 3 };

inline constexpr uint32_t kFlexOui = 0x00001C2D;
inline constexpr uint16_t kFlexInformationClass = 0x534C;

/// La porta della radio a cui un client manda i suoi pacchetti dati.
///
/// **4991**, non 4993 e non 4992: la 4992 è quella dei comandi in TCP e
/// dell'annuncio in UDP, e un pacchetto mandato lì parte senza errori e
/// nessuno lo ascolta. È la porta su cui la FLEX-8600 della prova di
/// Decodium 4.0 ha suonato l'audio di trasmissione; prima di questa revisione
/// DECODIUM SDR mandava alla 4993.
inline constexpr quint16 kVitaDataPort = 4991;

// La classe del pacchetto: dice che cosa porta il carico utile.
enum class FlexClass : uint16_t {
    Unknown            = 0x0000,
    // float32 coppie I/Q **little-endian** in scala ±32768, una classe per
    // velocità (vedi decodeIq).
    DaxIq24k           = 0x02E3,
    DaxIq48k           = 0x02E4,
    DaxIq96k           = 0x02E5,
    DaxIq192k          = 0x02E6,
    // int16 mono big-endian a 24 kHz: DAX "a banda ridotta", chiesto con
    // `client set send_reduced_bw_dax=1`.
    DaxAudioReducedBw  = 0x0123,
    // float32 stereo big-endian a 24 kHz: l'audio DAX non compresso, in
    // ricezione e in trasmissione.
    DaxAudio           = 0x03E3,
    Meter              = 0x8002,   // coppie (uint16 id, int16 valore)
    Fft                = 0x8003,
    Waterfall          = 0x8004,
    Opus               = 0x8005,
    Discovery          = 0xFFFF,   // annuncio della radio, testo ASCII chiave=valore
};

/// Il campo di bit del codice di classe, per i flussi di campioni.
///
/// Letto sui codici che FlexLib pubblica — 0x02E3…0x02E6 il DAX IQ a 24, 48,
/// 96 e 192 kS/s, 0x03E3 l'audio DAX, 0x0123 l'audio a banda ridotta — che
/// lo rispettano tutti:
///
///   bit 9      1 = virgola mobile IEEE-754, 0 = interi
///   bit 8..7   01 = complesso (I e Q), 10 = un canale, 11 = due canali reali
///   bit 6..5   11 = 32 bit, 01 = 16 bit
///   bit 4..0   la velocità: 3 = 24 kS/s, 4 = 48, 5 = 96, 6 = 192
///
/// Prima di questa revisione DECODIUM SDR leggeva «due canali» come 11 e
/// basta: avrebbe scartato come illeggibile ogni pacchetto IQ vero (01), e
/// mandava l'audio di trasmissione con un codice (0x03E0) senza velocità. Lo
/// hanno scoperto le prove portate da Decodium 4.0, con i codici veri.
inline constexpr quint16 kClassBitsPerSampleMask = 0x3 << 5;
inline constexpr quint16 kClassBitsPerSample32 = 0x3 << 5;
inline constexpr quint16 kClassChannelsMask = 0x3 << 7;
inline constexpr quint16 kClassChannelsComplex = 0x1 << 7;  ///< I e Q
inline constexpr quint16 kClassChannelsMono = 0x2 << 7;
inline constexpr quint16 kClassChannelsStereo = 0x3 << 7;   ///< due canali reali
inline constexpr quint16 kClassIeee754 = 0x1 << 9;
inline constexpr quint16 kClassRateMask = 0x1F;

/// La velocità dichiarata dal codice di classe, zero se non è una di quelle
/// note.
inline double classSampleRate(quint16 packetClass)
{
    switch (packetClass & kClassRateMask) {
    case 3: return 24000.0;
    case 4: return 48000.0;
    case 5: return 96000.0;
    case 6: return 192000.0;
    default: return 0.0;
    }
}

struct VitaClassId {
    uint32_t oui{0};
    uint16_t informationClass{0};
    uint16_t packetClass{0};

    bool isFlex() const { return oui == kFlexOui && informationClass == kFlexInformationClass; }
    FlexClass flexClass() const { return static_cast<FlexClass>(packetClass); }
};

// Un pacchetto letto. `payload` punta dentro il buffer di chi chiama: vale
// finché vale il datagramma.
struct VitaPacket {
    VitaPacketType type{VitaPacketType::ExtDataWithStream};
    bool           hasClassId{false};
    bool           hasTrailer{false};
    Tsi            tsi{Tsi::None};
    Tsf            tsf{Tsf::None};
    uint8_t        packetCount{0};    // contatore modulo 16
    uint16_t       sizeWords{0};      // pacchetto intero, in parole da 32 bit

    uint32_t       streamId{0};
    VitaClassId    classId;
    uint32_t       integerTimestamp{0};
    uint64_t       fractionalTimestamp{0};

    const uint8_t* payload{nullptr};
    int            payloadOffset{0};  // dove comincia il carico, dall'inizio del datagramma
    int            payloadBytes{0};
    uint32_t       trailer{0};

    bool hasStreamId() const
    {
        return type == VitaPacketType::IfDataWithStream
            || type == VitaPacketType::ExtDataWithStream
            || type >= VitaPacketType::IfContext;
    }

    /// Coppie di valori a 32 bit: due per campione, trentadue bit ciascuno.
    /// È la forma di un flusso IQ (complesso) e dell'audio DAX (stereo),
    /// qualunque sia il modo di scrivere i numeri.
    bool isPair32() const noexcept
    {
        const quint16 c = classId.packetClass;
        const quint16 channels = c & kClassChannelsMask;
        return (c & kClassBitsPerSampleMask) == kClassBitsPerSample32
            && (channels == kClassChannelsComplex || channels == kClassChannelsStereo);
    }

    /// I e Q: un flusso IQ, non due canali di audio.
    bool isComplex() const noexcept
    {
        return (classId.packetClass & kClassChannelsMask) == kClassChannelsComplex;
    }

    /// Virgola mobile IEEE-754, invece che interi in virgola fissa.
    ///
    /// Non è una curiosità: **FlexLib stessa ha avuto questo difetto**,
    /// trattando come float un flusso che la radio mandava in virgola fissa.
    /// Il bit c'è apposta: si legge, non si presume.
    bool isFloat() const noexcept { return (classId.packetClass & kClassIeee754) != 0; }
    bool isFloatPair() const noexcept { return isPair32() && isFloat(); }

    /// Un pacchetto di campioni di una radio FlexRadio: dati con flusso e
    /// class ID del costruttore. Sulla stessa porta può arrivare di tutto.
    bool isFlexSignalData() const noexcept
    {
        return type == VitaPacketType::IfDataWithStream && hasClassId && classId.isFlex();
    }
};

/// Le quattro classi del DAX IQ.
constexpr bool isDaxIqClass(quint16 packetClass) noexcept
{
    return packetClass >= 0x02E3 && packetClass <= 0x02E6;
}

// Falso se il buffer è corto o l'intestazione dichiara più di quello che c'è.
bool parseVitaPacket(const uint8_t* data, int size, VitaPacket& out);
inline bool parseVitaPacket(const QByteArray& data, VitaPacket& out)
{
    return parseVitaPacket(reinterpret_cast<const uint8_t*>(data.constData()), data.size(), out);
}

/// Le coppie IQ di un pacchetto in float normalizzati, interleaved I,Q.
/// Restituisce il numero di coppie scritte, zero se il pacchetto non porta un
/// formato che sappiamo leggere (non FlexRadio, un canale solo, una precisione
/// diversa da trentadue bit).
///
/// `out` deve avere spazio per `packet.payloadBytes / 4` float.
std::size_t decodeIq(const VitaPacket& packet, float* out);

// Un pacchetto dati con flusso e class ID FlexRadio, TSI=Other e
// TSF=SampleCount: la forma che mandano i client della radio. Per l'audio DAX
// il tipo è IfDataWithStream, come in FlexLib e nDAX; il carico va così com'è.
//
// `sampleCount` è il timestamp frazionario: il numero d'ordine del primo
// campione del pacchetto dentro il flusso.
//
// La forma con `out` riusa il buffer di chi chiama: con la stessa misura non
// rialloca, ed è quella del percorso caldo.
void buildFlexDataPacket(QByteArray&    out,
                         VitaPacketType type,
                         uint32_t       streamId,
                         FlexClass      packetClass,
                         const char*    payload,
                         int            payloadBytes,
                         uint8_t        packetCount,
                         uint64_t       sampleCount = 0);
QByteArray buildFlexDataPacket(VitaPacketType type,
                               uint32_t       streamId,
                               FlexClass      packetClass,
                               const char*    payload,
                               int            payloadBytes,
                               uint8_t        packetCount,
                               uint64_t       sampleCount = 0);

// ── L'audio di trasmissione ──────────────────────────────────────────────

/// La frequenza dell'audio DAX di trasmissione.
inline constexpr int kTxAudioRate = 24000;

/// Quanti campioni stanno in un pacchetto di audio di trasmissione: 128, cioè
/// 5,33 ms a 24 kHz — quelli che mandano FlexLib e nDAX.
inline constexpr int kTxAudioSamplesPerPacket = 128;

/// Il pacchetto DAX di trasmissione: campioni mono **duplicati** sui due
/// canali, float32 big-endian, tipo IF Data con flusso, classe DaxAudio
/// (0x03E3), timestamp a conteggio di campioni. È la forma che nDAX manda e
/// che la FLEX-8600 ha suonato. `scratch` è il buffer del carico, riusato.
///
/// `count` zero o `samples` nullo non producono un pacchetto: `out` resta
/// vuoto.
void buildTxAudioPacket(QByteArray& out, QByteArray& scratch, quint32 streamId,
                        quint8 packetCount, quint64 sampleCount,
                        const float* samples, int count);

/// La forma comoda, per i test e per chi ne costruisce uno solo.
QByteArray buildTxAudioPacket(quint32 streamId, quint8 packetCount, quint64 sampleCount,
                              const float* samples, int count);

} // namespace dsdr::hal::flex
