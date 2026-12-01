// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — il flusso IQ del Xiegu G7250 sulla porta di rete.
//
// Il corpo radio del G7250 ha una porta LAN che manda la banda base a un PC
// (il manuale la chiama «network baseband transmission», e Xiegu la usa con
// HDSDR e il suo ExtIO_G7250.dll). Xiegu non ne ha pubblicato il protocollo.
// Quello che segue viene da chi l'ha visto funzionare su una radio vera e da
// un'analisi del DLL di Xiegu, raccolti nel progetto MIT
// xiegu-g7250-open-control (vedi docs/backends/xiegu.md): qui non c'è una
// riga del suo codice, solo i fatti del protocollo.
//
//   - solo UDP. La radio ascolta i comandi sulla 50002 e manda l'IQ alla 50001
//     del PC; il suo indirizzo di fabbrica è 192.168.3.199;
//   - un comando solo, la sintonia: 14 byte, `AA 55 55 AA | 00 01 | Hz` con la
//     frequenza in un intero a 64 bit big-endian. Nessuna risposta;
//   - l'IQ arriva in datagrammi da 768 byte, 192 coppie di interi a 16 bit
//     (I poi Q), circa 250 al secondo: 48 kS/s. Little-endian;
//   - la rete non porta PTT, modo né CAT: quelli passano dalla USB (CI-V).
//
// Il verso di I e Q non è confermato: se lo spettro esce specchiato si
// scambiano (`swapIq`).
#pragma once

#include <QByteArray>
#include <QHostAddress>
#include <QObject>
#include <QString>

#include <atomic>
#include <cstddef>
#include <functional>
#include <vector>

class QTimer;
class QUdpSocket;

namespace dsdr::hal::xiegu {

constexpr quint16 kRadioCommandPort = 50002;
constexpr quint16 kLocalIqPort = 50001;
inline QString defaultRadioAddress() { return QStringLiteral("192.168.3.199"); }

constexpr int kTuneFrameBytes = 14;
constexpr int kIqPayloadBytes = 768;
constexpr int kIqPairsPerPacket = kIqPayloadBytes / 4;
constexpr double kIqSampleRate = 48000.0;

/// Il DLL di Xiegu non manda sintonie fuori da qui.
constexpr qint64 kMinTuneHz = 100'000;
constexpr qint64 kMaxTuneHz = 54'000'000;

qint64 clampTuneFrequency(qint64 hz);

/// Il comando di sintonia, 14 byte.
QByteArray buildTuneFrame(qint64 hz);

/// Il verso opposto, per la radio finta e per le prove. Falso se non è un
/// comando di sintonia.
bool parseTuneFrame(const QByteArray &frame, qint64 *hz);

/// Le coppie di interi a 16 bit little-endian in float interleaved (I, Q) su
/// ±1. Restituisce le coppie scritte in `out`, che deve averne posto per
/// `bytes / 4`. Un byte dispari in coda si ignora.
std::size_t decodeIqPayload(const char *data, std::size_t bytes, float *out, bool swapIq);

/// L'altro capo della rete: il socket UDP, su un thread suo.
///
/// Si crea nel thread del backend, si sposta in un thread proprio e da lì si
/// comanda solo con chiamate accodate (`start`, `tune`, `stop`). Il gestore
/// dell'IQ gira nel thread del collegamento, una volta per datagramma, con i
/// campioni già convertiti: niente allocazioni per pacchetto.
class XieguLanLink : public QObject
{
    Q_OBJECT

public:
    using IqHandler = std::function<void(const float *interleaved, std::size_t pairs)>;

    explicit XieguLanLink(QObject *parent = nullptr);
    ~XieguLanLink() override;

    /// Da chiamare prima di `start`, dal thread che crea il collegamento.
    void setIqHandler(IqHandler handler) { m_handler = std::move(handler); }

    quint64 packets() const { return m_packets.load(std::memory_order_relaxed); }
    /// Datagrammi da un indirizzo che non è la radio: scartati.
    quint64 foreignDatagrams() const { return m_foreign.load(std::memory_order_relaxed); }
    /// Datagrammi della radio che non sono IQ della misura attesa.
    quint64 oddDatagrams() const { return m_odd.load(std::memory_order_relaxed); }
    /// Quante volte la sintonia è stata rimandata perché l'IQ taceva.
    quint64 retunes() const { return m_retunes.load(std::memory_order_relaxed); }
    /// Millisecondi dall'ultimo IQ (−1 se non ne è mai arrivato).
    qint64 msSinceLastPacket() const;

public slots:
    /// Apre il socket sulla porta locale (zero: una qualunque, per le prove)
    /// e comincia ad ascoltare. La sintonia arriva con `tune`.
    void start(const QString &radioAddress, quint16 radioPort, quint16 localPort, bool swapIq);
    void stop();
    void tune(qint64 hz);
    void setSwapIq(bool swap) { m_swapIq = swap; }

signals:
    void started(quint16 localPort);
    void failed(const QString &message);

private slots:
    void onReadyRead();
    void onWatch();

private:
    void sendTune();

    IqHandler m_handler;
    QUdpSocket *m_socket = nullptr;
    QTimer *m_watch = nullptr;
    QHostAddress m_radio;
    quint16 m_radioPort = kRadioCommandPort;
    qint64 m_tunedHz = 0;
    bool m_swapIq = false;
    QByteArray m_datagram;
    std::vector<float> m_decoded;
    std::atomic<quint64> m_packets{0};
    std::atomic<quint64> m_foreign{0};
    std::atomic<quint64> m_odd{0};
    std::atomic<quint64> m_retunes{0};
    std::atomic<qint64> m_lastPacketMs{-1};
};

} // namespace dsdr::hal::xiegu
