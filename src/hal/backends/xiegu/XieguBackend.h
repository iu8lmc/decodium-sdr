// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — backend Xiegu G7250.
//
// Il G7250 parla con un PC per due strade, e il backend le usa tutte e due:
//
//   piano dati RX      LAN del corpo radio → IQ a 48 kS/s → ring IQ del seam
//   piano dati TX      ring TX del seam → scheda audio USB del pannello
//   piano di controllo CI-V sulla USB del pannello (CH342, 115200 baud)
//
// È lo stesso disegno del Flex: IQ in ricezione, audio in trasmissione, e la
// radio che modula. Il VFO della radio resta il riferimento (come per
// RTL-SDR + CAT): girare la manopola sposta lo spettro, e lo spettro si
// centra sul VFO con un comando di sintonia sulla rete.
//
// Niente di questo è stato provato su un G7250 vero: il protocollo di rete
// viene da chi l'ha visto funzionare, il CI-V dalle Icom e da una verifica su
// banco di altri (docs/backends/xiegu.md). Per questo la trasmissione ha le
// guardie del Flex: PTT rilasciato se non arriva voce, tetto alla durata, e
// il PTT che scende se la radio torna in ricezione o il CAT si perde.
#pragma once

#include "hal/IRadioBackend.h"
#include "hal/backends/audiorig/ICatDriver.h"

#include <QHash>
#include <QPointer>
#include <QTimer>

#include <atomic>
#include <functional>
#include <memory>

class QThread;

namespace dsdr::audio {
class AudioOut;
}

namespace dsdr::hal::audiorig {
class CatController;
}

namespace dsdr::hal::xiegu {

class XieguLanLink;

class XieguBackend final : public IRadioBackend
{
    Q_OBJECT

public:
    using CatDriverFactory = std::function<std::unique_ptr<audiorig::ICatDriver>()>;

    explicit XieguBackend(QObject *parent = nullptr);
    ~XieguBackend() override;

    QString backendId() const override { return QStringLiteral("xiegu"); }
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
    qint64 centerFrequency() const override { return m_centerHz.load(); }
    void setSampleRate(double rate) override;
    double sampleRate() const override;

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

    // ── Per le prove ────────────────────────────────────────────────────
    /// Il driver CAT da usare al posto del CI-V sulla seriale.
    void setCatDriverFactory(CatDriverFactory factory) { m_catFactory = std::move(factory); }
    /// Le porte UDP: quella della radio e quella locale (zero: una qualunque).
    void setLanPorts(quint16 radioPort, quint16 localPort);
    /// Le guardie del PTT, in millisecondi.
    void setPttGuardTimes(int noVoiceMs, int maxTransmitMs);

private slots:
    void onCatState(qint64 frequencyHz, int mode, bool transmitting, bool pttKnown,
                    int sMeterRaw, double signalDbm);
    void onCatLost(const QString &reason);
    void onPttGuard();
    void onSilence();

private:
    void setState(BackendState state);
    void reportError(BackendError::Code code, const QString &message, bool fatal = false);
    void startLink();
    void stopLink();
    void startCat();
    void stopCat();
    void tuneLan(qint64 hz);
    void releasePtt(const QString &why);
    void onIq(const float *interleaved, std::size_t pairs);
    QVariantMap status() const;
    QVariantList serialPorts() const;
    QVariantList audioOutputs() const;

    BackendState m_state = BackendState::Idle;
    bool m_open = false;
    DeviceDescriptor m_device;
    QString m_radioModel;
    QString m_radioAddress;
    QString m_catPort;
    int m_catBaud = 0;
    bool m_swapIq = false;
    quint16 m_radioPort = 0;
    quint16 m_localPort = 0;
    quint16 m_iqPort = 0;        ///< quella su cui il socket ascolta davvero

    // Piano dati RX.
    QPointer<QThread> m_linkThread;
    QPointer<XieguLanLink> m_link;
    std::unique_ptr<SampleRing> m_iqRing;
    std::atomic<qint64> m_centerHz{0};
    std::atomic<quint64> m_sequence{0};
    quint64 m_lastPackets = 0;
    QTimer m_silence;
    bool m_silenceReported = false;

    // Piano di controllo.
    CatDriverFactory m_catFactory;
    QPointer<QThread> m_catThread;
    QPointer<audiorig::CatController> m_cat;
    bool m_catOpen = false;
    bool m_catKnown = false;
    bool m_pttKnown = false;
    bool m_radioTransmitting = false;
    DemodMode m_radioMode = DemodMode::Usb;
    int m_sMeterRaw = -1;
    double m_signalDbm = 0.0;

    // Piano dati TX e PTT.
    std::unique_ptr<audio::AudioOut> m_playback;
    bool m_ptt = false;
    QTimer m_pttGuard;
    qint64 m_pttSinceMs = 0;
    qint64 m_lastVoiceMs = 0;
    qint64 m_pttChangedMs = -100000;
    int m_noVoiceMs = 6000;
    int m_maxTransmitMs = 120000;

    QHash<ChannelId, RxChannelConfig> m_channels;
    QHash<PanId, PanConfig> m_panadapters;
    ChannelId m_nextChannelId = 1;
    PanId m_nextPanId = 1;
};

} // namespace dsdr::hal::xiegu

namespace dsdr::hal {
using xiegu::XieguBackend;
}
