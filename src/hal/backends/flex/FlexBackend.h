// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — backend FlexRadio serie 6000/8000 (RF-04).
//
// **Collegamento e gestione vengono da Decodium 4.0**, dove sono stati provati
// su una FLEX-8600 vera fra il 28 e il 30/11/2026
// (github.com/iu8lmc/Decodium-4.0-Core-Shannon, src/net/flex/FlexRadioLink.cpp
// al commit a28f0551 — GPL-3.0, stesso autore). Di là vengono:
//
//  - il canale di comando (`FlexApiClient`): ci si lega alla stazione GUI se
//    c'è (SmartSDR, Maestro) come client secondario, che non costa un posto
//    MultiFlex; con la radio libera si prende il ruolo GUI; ping ogni 5 s;
//  - la slice: si usa quella attiva o in trasmissione di SmartSDR (o quella
//    scelta dall'operatore), si segue quando cambia, si sintonizza con
//    `autopan=1` perché senza la slice esce dal panadapter e la radio smette
//    di dire la frequenza;
//  - la trasmissione DAX: flusso `dax_tx`, `stream set tx=1` per prenderla a un
//    altro programma DAX e renderla alla chiusura, `transmit set dax=1` solo
//    quando si trasmette e rimessa com'era alla chiusura, pacchetti IF Data
//    alla porta **4991** al ritmo della radio da un thread loro;
//  - il PTT: chi lo chiede per ultimo vince, il rilascio aspetta che la coda
//    sia uscita, una guardia lo rilascia se la voce smette di arrivare;
//  - l'uscita: `xmit 0` e i comandi di chiusura spinti in rete e confermati
//    dalla radio prima di andarsene, anche all'uscita del programma;
//  - il pannello dei controlli (`FlexRadioControls`), il Tuner Genius XL
//    (`TunerGeniusLink`) e il registro del dialogo (`FlexTrace`).
//
// **Quello che resta di DECODIUM SDR, e non è provato su una radio vera, è il
// flusso DAX IQ**: lo spettro e la demodulazione sono nostri, quindi dalla
// radio si prende l'IQ del panadapter e non l'audio della slice. La sequenza
// che lo apre è scritta nella forma dei flussi DAX provati (vedi
// FlexProtocol.h); se la radio rifiuta un passo si prova la forma precedente,
// e se dopo tre secondi non arriva niente il backend lo dice, nominando le due
// cause possibili.
#pragma once

#include "hal/IRadioBackend.h"
#include "hal/backends/flex/FlexApiClient.h"
#include "hal/backends/flex/FlexDiscovery.h"
#include "hal/backends/flex/FlexRadioControls.h"
#include "hal/backends/flex/FlexVitaStream.h"
#include "hal/backends/flex/TunerGeniusLink.h"

#include <QElapsedTimer>
#include <QHash>
#include <QHostAddress>
#include <QMap>
#include <QSet>
#include <QTimer>

#include <atomic>
#include <memory>
#include <vector>

namespace dsdr::hal::flex {

class FlexBackend : public IRadioBackend
{
    Q_OBJECT

public:
    explicit FlexBackend(QObject *parent = nullptr);
    ~FlexBackend() override;

    QString backendId() const override { return QStringLiteral("flex"); }
    QString displayName() const override;
    BackendCapabilities capabilities() const override;
    BackendState state() const override { return m_state; }

    void startDiscovery() override;
    void stopDiscovery() override;
    void open(const DeviceDescriptor &device) override;
    void close() override;
    bool isOpen() const override { return m_open; }
    DeviceDescriptor currentDevice() const override { return m_device; }

    void setCenterFrequency(qint64 hz) override;
    qint64 centerFrequency() const override { return m_centerHz; }
    void setSampleRate(double rate) override;
    double sampleRate() const override { return m_sampleRate; }

    ChannelId createRxChannel(const RxChannelConfig &config) override;
    void destroyRxChannel(ChannelId channel) override;
    QList<ChannelId> channels() const override;

    void setFrequency(ChannelId channel, qint64 hz) override;
    void setDemod(ChannelId channel, DemodMode mode) override;
    void setFilter(ChannelId channel, int lowHz, int highHz) override;

    PanId createPanadapter(const PanConfig &config) override;
    void destroyPanadapter(PanId pan) override;

    void setPtt(bool transmit) override;
    bool ptt() const override { return m_ptt; }
    void setTxFrequency(qint64 hz) override;
    SampleRing *txStream() override;

    SampleRing *iqStream(ChannelId channel = kInvalidChannel) const override;
    SampleRing *audioStream(ChannelId channel) const override;
    SampleRing *spectrumStream(PanId pan) const override;

    QVariant nativeCommand(const QString &command, const QVariantMap &args) override;

    /// All'uscita del programma: PTT giù, flussi chiusi, sorgente di
    /// trasmissione rimessa, tutto confermato dalla radio prima di andarsene.
    void shutdownNow();

    /// Per le prove: dopo quanto la guardia rilascia un PTT senza voce.
    void setPttGuardTimes(int noAudioMs) { m_guardNoAudioMs = noAudioMs; }

    /// Per le prove e per il laboratorio: la porta dati della radio, che su
    /// una radio vera è sempre la 4991.
    void setRadioDataPort(quint16 port) { m_radioDataPort = port; }

    /// I passi della sequenza che apre il flusso IQ, per il diario e per
    /// `flex.status`: quando su una radio vera qualcosa non torna, il primo
    /// passo che non ha risposto `0` dice dove guardare.
    enum class IqStep {
        Idle,
        CreatePan,      ///< `display panafall create` (solo senza un panadapter da usare)
        BindPan,        ///< `display pan set <pan> daxiq_channel=<n>`
        CreateStream,   ///< `stream create type=dax_iq daxiq_channel=<n>`
        SetRate,        ///< `stream set <flusso> daxiq_rate=<velocità>`
        Streaming,      ///< la sequenza è passata: si aspettano i pacchetti
    };
    Q_ENUM(IqStep)

private:
    struct SliceState {
        int     index{-1};
        QString letter;
        double  frequencyMhz{0.0};
        QString mode;
        QString pan;
        bool    transmitSlice{false};
        bool    active{false};
    };

    // Tutti i flussi DAX della radio, nostri e degli altri programmi.
    struct DaxStream {
        QString type;
        quint32 owner{0};
        int     channel{0};
        bool    tx{false};
    };

    void setState(BackendState state);
    void reportError(BackendError::Code code, const QString &message, bool fatal = false);
    void setStatusText(const QString &text);
    void setWarning(const QString &text);
    static QString stepName(IqStep step);

    // ── ricerca e collegamento ──────────────────────────────────────────
    void reportDiscoveredRadios();
    DeviceDescriptor descriptorFor(const RadioInfo &radio) const;
    void connectToRadio();
    void onApiConnected();
    void onApiDisconnected();
    void onStatus(const QString &object, const QMap<QString, QString> &kvs);
    void tearDown();

    // ── slice (da Decodium 4.0) ─────────────────────────────────────────
    void armSliceWatch();
    void watchBoundStation();
    void setUpOwnReceiver();
    void knockUntilSamples();
    bool belongsToAnotherStation(const QMap<QString, QString> &kvs) const;
    static bool hasPan(const QString &pan);
    bool adoptable(const QMap<QString, QString> &kvs) const;
    void adoptSlice(int index, const QMap<QString, QString> &kvs);
    void applySliceStatus(int index, const QMap<QString, QString> &kvs);
    void createOwnSlice();

    // ── flusso IQ ───────────────────────────────────────────────────────
    void startIq(const QString &pan);
    void sendIqStep(IqStep step);
    void onIqReply(IqStep step, int code, const QString &body);
    void onIqPacket(const VitaPacket &packet);
    void checkForSilence();
    void notePanStatus(const QString &pan, const QMap<QString, QString> &kvs);
    QString localAddressFor(const QHostAddress &radio) const;

    // ── trasmissione (da Decodium 4.0) ──────────────────────────────────
    void createDaxTransmitStream();
    void claimDaxTransmit();
    void noteStreamStatus(const QString &object, const QMap<QString, QString> &kvs);
    void noteForeignDax(quint32 id);
    void keyUp();
    void sendPttOff();
    void checkPttGuard();
    void onTransmitWatchdog();
    void publishTxMeters();

    BackendState m_state = BackendState::Idle;
    bool m_open = false;
    bool m_ptt = false;

    DeviceDescriptor m_device;
    QHostAddress m_radioAddress;
    quint16 m_radioPort = 4992;
    quint16 m_radioDataPort = kVitaDataPort;
    qint64 m_centerHz = 14'100'000;
    double m_sampleRate = 192'000.0;

    QHash<ChannelId, RxChannelConfig> m_channels;
    QHash<PanId, PanConfig> m_panadapters;
    ChannelId m_nextChannelId = 1;
    PanId m_nextPanId = 1;

    FlexRadioControls m_controls{this};
    TunerGeniusLink   m_tuner{this};
    FlexApiClient     m_api;
    FlexDiscovery     m_discovery;
    QTimer            m_discoveryWindow;
    QSet<QString>     m_reportedRadios;
    FlexVitaStream    m_vita;

    std::unique_ptr<SampleRing> m_iqRing;
    std::unique_ptr<SampleRing> m_txRing;
    std::vector<float> m_decoded;
    quint64 m_sequence = 0;
    quint64 m_frames = 0;
    quint64 m_iqPackets = 0;

    bool m_wantConnected = false;
    bool m_everConnected = false;     ///< in questa apertura il canale si è aperto almeno una volta
    QTimer m_reconnect;
    QTimer m_sliceWatch;
    QTimer m_silenceTimer;
    QString m_statusText;
    QString m_warning;
    QElapsedTimer m_clock;

    // La slice in uso e quelle viste.
    SliceState m_slice;
    QMap<int, QMap<QString, QString>> m_knownSlices;
    QString m_preferredSlice;
    int m_createdSlice = -1;
    bool m_awaitingOwnSlice = false;
    bool m_sliceRequested = false;   ///< `slice create` già mandato in questo collegamento
    int m_ownReceiverPasses = 0;
    QTimer m_knockTimer;
    int m_knocks = 0;

    // Il flusso IQ.
    IqStep m_iqStep = IqStep::Idle;
    bool m_udpRegistered = false;     ///< la radio ha accettato `client udpport`
    QString m_pan;                    ///< il panadapter da cui viene l'IQ
    bool m_ownPan = false;            ///< creato da noi: lo si toglie alla chiusura
    int m_panDaxIqBefore = -1;        ///< il canale DAX IQ che il panadapter aveva prima
    QMap<QString, QMap<QString, QString>> m_knownPans;
    int m_daxIqChannel = 1;
    quint32 m_iqStreamId = 0;
    bool m_legacyIq = false;          ///< la radio ha voluto la forma precedente
    bool m_silenceReported = false;

    // La trasmissione.
    quint32 m_txStreamId = 0;
    bool m_txDaxEnabled = false;
    int m_txDaxBefore = -1;           ///< la sorgente di trasmissione prima di noi
    QHash<quint32, DaxStream> m_daxStreams;
    QSet<quint32> m_foreignDaxOwners; ///< già segnalati
    quint32 m_foreignTxBefore = 0;    ///< il flusso che trasmetteva prima di noi
    bool m_txClaimed = false;
    bool m_txClaimUnsupported = false;
    int m_daxTxGain = 50;
    qint64 m_txFrequencyHz = 0;
    bool m_radioTransmitting = false;
    bool m_sawRadioKeyed = false;
    std::atomic<bool> m_pttOffPending{false};
    QTimer m_pttOffGuard;
    QTimer m_pttGuard;
    QTimer m_txWatchdog;
    int m_guardNoAudioMs = 6000;
    qint64 m_pttOnMs = -1;
    QHash<int, quint16> m_levelMeterBySlice;
    qint64 m_lastMeterPublishMs = -1;
};

} // namespace dsdr::hal::flex

namespace dsdr::hal {
using flex::FlexBackend;
}
