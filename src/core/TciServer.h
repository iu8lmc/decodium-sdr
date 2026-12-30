// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — il server TCI.
//
// Fa di DECODIUM SDR quello che ExpertSDR è per i programmi di stazione: un
// indirizzo WebSocket a cui un logger o un programma dei modi digitali si
// collega per leggere e cambiare frequenza e modo, passare in trasmissione, e
// ricevere l'audio demodulato senza cavi virtuali. Vale per qualunque radio
// aperta qui dentro — è il server a parlare TCI, non la radio.
//
// Audio RX e TX a 48 kHz. Un solo client alla volta controlla il PTT.
// Flusso IQ non disponibile.
#pragma once

#include "common/Types.h"
#include "core/AudioMixTap.h"
#include "core/TciProtocol.h"
#include "dsp/SpscRing.h"

#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <memory>
#include <vector>

class QTcpServer;

namespace dsdr::core {

class TciWebSocket;

/// Quello che il server chiede alla sessione. È un'interfaccia perché le
/// prove possano mettere al suo posto una radio di cartone.
class TciRadio
{
public:
    struct State
    {
        bool running = false;        ///< c'è una radio aperta che sta consegnando
        bool canTransmit = false;
        bool transmitting = false;
        qint64 ddsHz = 0;            ///< centro del device
        qint64 vfoHz = 0;            ///< frequenza del ricevitore corrente
        DemodMode mode = DemodMode::Usb;
        int filterLowHz = 300;
        int filterHighHz = 2700;
        qint64 minHz = 0;
        qint64 maxHz = 0;            ///< zero: nessun limite dichiarato
        double sampleRate = 0.0;
        double signalDb = -140.0;
        int drivePercent = 0;
    };

    virtual ~TciRadio() = default;
    virtual State tciState() const = 0;
    virtual void tciSetVfo(qint64 hz) = 0;
    virtual void tciSetDds(qint64 hz) = 0;
    virtual void tciSetMode(DemodMode mode) = 0;
    virtual void tciSetFilter(int lowHz, int highHz) = 0;
    /// `false` se la richiesta è rifiutata (radio solo in ricezione).
    using TxBuffer = std::shared_ptr<dsp::SpscRing<float>>;
    virtual bool tciStartAudio(TxBuffer ring) = 0;
    virtual bool tciSetPtt(bool transmit) = 0;
    virtual void tciSetDrive(int percent) = 0;
};

class TciServer : public QObject, public AudioMixTap
{
    Q_OBJECT

public:
    static constexpr int kAudioRate = 48000;
    static constexpr int kMaxClients = 8;

    explicit TciServer(TciRadio *radio, QObject *parent = nullptr);
    ~TciServer() override;

    /// Apre le porte in elenco. Basta che se ne apra una perché il server sia
    /// in piedi: la seconda è una cortesia verso i client che hanno un altro
    /// predefinito (50001 è ExpertSDR3, 40001 è ExpertSDR2).
    bool start(const QHostAddress &address, const QList<quint16> &ports);
    void stop();

    bool isRunning() const { return !m_servers.isEmpty(); }
    QList<int> ports() const;
    int clientCount() const;

    /// Tap del thread DSP: mix stereo interlacciato a 48 kHz. Non blocca e
    /// non alloca; senza client in ascolto esce subito.
    void feedMix(const float *stereo, std::size_t frames) noexcept override;

public slots:
    /// Confronta lo stato della radio con l'ultimo annunciato e manda ai
    /// client quello che è cambiato.
    void syncState();

signals:
    void changed();

private:
    struct Client
    {
        TciWebSocket *socket = nullptr;
        bool audio = false;
        TciRadio::TxBuffer tx;
        qint64 lastAudioMs = 0;
        qint64 nextRequestMs = 0;
        bool keyed = false;           ///< ha chiesto lui la trasmissione
        tci::SampleType format = tci::SampleType::Float32;
        int channels = 2;
        int blockFrames = 2048;
        bool rxSensors = false;
        int sensorsMs = 500;
        qint64 lastSensorsMs = 0;
        std::vector<float> pending;   ///< stereo, in attesa di fare un blocco
    };

    enum Changed : unsigned {
        ChangedNone = 0,
        ChangedDds = 1u << 0,
        ChangedVfo = 1u << 1,
        ChangedMode = 1u << 2,
        ChangedFilter = 1u << 3,
        ChangedTrx = 1u << 4,
        ChangedPower = 1u << 5,
        ChangedDrive = 1u << 6,
    };

    void onNewConnection(QTcpServer *server);
    void onClientOpened(TciWebSocket *socket);
    void onClientClosed(TciWebSocket *socket);
    void onText(TciWebSocket *socket, const QString &text);
    void handleCommand(Client &client, const tci::Command &command);
    void sendGreeting(Client &client);
    unsigned broadcastChanges();
    void broadcast(const QString &line);
    void pumpAudio();
    void acceptAudio(Client &client, const QByteArray &frame);
    void stopAudioTx(Client &client);
    void tick();
    void updateTimers();
    void releasePttOf(const Client &client);
    Client *clientFor(TciWebSocket *socket);

    static QString ddsLine(const TciRadio::State &s);
    static QString vfoLine(const TciRadio::State &s);
    static QString ifLine(const TciRadio::State &s);
    static QString modeLine(const TciRadio::State &s);
    static QString filterLine(const TciRadio::State &s);
    static QString trxLine(const TciRadio::State &s);
    static QString driveLine(const TciRadio::State &s);
    static QString limitsLine(const TciRadio::State &s);

    TciRadio *m_radio = nullptr;
    QList<QTcpServer *> m_servers;
    QList<Client> m_clients;
    TciRadio::State m_last;
    bool m_haveLast = false;

    dsp::SpscRing<float> m_ring;
    std::atomic<bool> m_audioWanted{false};
    std::vector<float> m_scratch;
    QTimer m_audioTimer;
    QTimer m_tickTimer;
    QElapsedTimer m_clock;
};

} // namespace dsdr::core
