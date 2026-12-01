// SPDX-License-Identifier: GPL-3.0-or-later
#include "hal/backends/xiegu/XieguBackend.h"

#include "audio/AudioOut.h"
#include "hal/HalLog.h"
#include "hal/backends/audiorig/CatController.h"
#include "hal/backends/audiorig/CatDriverFactory.h"
#include "hal/backends/xiegu/XieguLan.h"

#include <QAudioDevice>
#include <QElapsedTimer>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QSettings>
#include <QThread>

#include <cmath>

namespace dsdr::hal::xiegu {

namespace {

/// Abbastanza per qualche secondo di IQ a 48 kS/s: il consumatore può
/// fermarsi un momento, la radio no.
constexpr std::size_t kIqRingFloats = std::size_t{1} << 18;

/// La radio può rispondere alla lettura di stato con un valore vecchio subito
/// dopo un nostro PTT: per tanto il suo parere sul PTT non smentisce il nostro.
constexpr qint64 kPttGraceMs = 1500;
constexpr int kPttGuardTickMs = 250;
constexpr int kSilenceAfterOpenMs = 3000;

/// La velocità del CI-V del G7250: a 19200 non risponde.
constexpr int kDefaultCatBaud = 115200;

const QString kSettingsAddress = QStringLiteral("Xiegu/address");
const QString kSettingsSwapIq = QStringLiteral("Xiegu/swapIq");
const QString kSettingsAudioOutput = QStringLiteral("Xiegu/audioOutput");

qint64 monotonicMs()
{
    static QElapsedTimer clock = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    return clock.elapsed();
}

/// Il codec USB del pannello si presenta come «USB Audio Device». Non è una
/// certezza — una cuffia USB può chiamarsi allo stesso modo — e per questo
/// l'uscita resta scegliibile dal pannello.
QAudioDevice pickOutput(const QString &preferredId)
{
    const QList<QAudioDevice> outputs = dsdr::audio::AudioOut::outputs();
    if (!preferredId.isEmpty()) {
        for (const QAudioDevice &device : outputs) {
            if (QString::fromUtf8(device.id()) == preferredId)
                return device;
        }
    }
    for (const QAudioDevice &device : outputs) {
        const QString name = device.description();
        if (name.contains(QStringLiteral("USB Audio"), Qt::CaseInsensitive)
            || name.contains(QStringLiteral("G7250"), Qt::CaseInsensitive))
            return device;
    }
    return QAudioDevice();
}

QString configuredAddress()
{
    const QString env = qEnvironmentVariable("DSDR_XIEGU_ADDRESS").trimmed();
    if (!env.isEmpty())
        return env;
    return QSettings().value(kSettingsAddress, defaultRadioAddress()).toString();
}

bool configuredSwapIq()
{
    if (qEnvironmentVariableIsSet("DSDR_XIEGU_SWAP_IQ"))
        return qEnvironmentVariableIntValue("DSDR_XIEGU_SWAP_IQ") != 0;
    return QSettings().value(kSettingsSwapIq, false).toBool();
}

} // namespace

XieguBackend::XieguBackend(QObject *parent)
    : IRadioBackend(parent)
    , m_radioPort(kRadioCommandPort)
    , m_localPort(kLocalIqPort)
    , m_iqRing(std::make_unique<SampleRing>(kIqRingFloats))
    , m_playback(std::make_unique<dsdr::audio::AudioOut>())
{
    m_silence.setSingleShot(true);
    m_silence.setInterval(kSilenceAfterOpenMs);
    connect(&m_silence, &QTimer::timeout, this, &XieguBackend::onSilence);
    m_pttGuard.setInterval(kPttGuardTickMs);
    connect(&m_pttGuard, &QTimer::timeout, this, &XieguBackend::onPttGuard);
}

XieguBackend::~XieguBackend()
{
    close();
}

QString XieguBackend::displayName() const
{
    return m_radioModel.isEmpty() ? QStringLiteral("Xiegu G7250") : m_radioModel;
}

BackendCapabilities XieguBackend::capabilities() const
{
    BackendCapabilities caps;
    // Un VFO solo, quello della radio: più ricevitori virtuali sembrerebbero
    // indipendenti e si muoverebbero tutti con la stessa manopola.
    caps.maxRxChannels = 1;
    caps.coherentRx = false;
    caps.maxPanadapters = 1;
    caps.tx = TxSupport::Ptt;

    // IQ in ricezione, audio in trasmissione: la radio modula, e il client
    // scrive nel ring TX audio, non banda base.
    caps.demod = DspLocation::Client;
    caps.spectrum = DspLocation::Client;
    caps.agc = DspLocation::Client;
    caps.modulation = DspLocation::Device;

    caps.sampleRates = {kIqSampleRate};
    caps.defaultSampleRate = kIqSampleRate;
    caps.minFrequencyHz = kMinTuneHz;
    caps.maxFrequencyHz = kMaxTuneHz;
    caps.hasHardwareFilters = false;
    caps.hasPreamp = false;           // si comandano dalla radio
    caps.hasAttenuator = false;
    caps.adcBits = 16;                // quelli del flusso, non dell'ADC
    caps.maxGainReductionDb = 0.0;
    caps.remoteCapable = false;       // il CAT è una USB locale
    caps.multiClient = false;         // la porta 50001 e la seriale sono una
    caps.supportsRecording = true;
    caps.nativePanels = {QStringLiteral("XieguDevicePanel")};
    // Non c'è un modo di trovare un G7250 sulla rete senza sintonizzarlo:
    // la radio si dichiara, con la porta CI-V del pannello.
    caps.manualDeviceEntry = true;
    caps.vfoFollowsRadio = true;
    return caps;
}

void XieguBackend::setState(BackendState state)
{
    if (m_state == state)
        return;
    m_state = state;
    emit stateChanged(state);
}

void XieguBackend::reportError(BackendError::Code code, const QString &message, bool fatal)
{
    qCWarning(dsdrHal) << "xiegu:" << message;
    emit errorOccurred(BackendError{code, message, QString(), fatal});
    if (fatal)
        setState(BackendState::Error);
}

void XieguBackend::setLanPorts(quint16 radioPort, quint16 localPort)
{
    m_radioPort = radioPort;
    m_localPort = localPort;
}

void XieguBackend::setPttGuardTimes(int noVoiceMs, int maxTransmitMs)
{
    m_noVoiceMs = noVoiceMs;
    m_maxTransmitMs = maxTransmitMs;
}

// ── Rilevamento ─────────────────────────────────────────────────────────

void XieguBackend::startDiscovery()
{
    // Un G7250 sulla rete non si annuncia, e l'unico modo di sentirlo è
    // mandargli una sintonia: cioè spostare una radio che magari qualcuno sta
    // usando. Si dichiara, dal pannello o con le variabili d'ambiente.
    const QString address = qEnvironmentVariable("DSDR_XIEGU_ADDRESS").trimmed();
    if (!address.isEmpty()) {
        const QString port = qEnvironmentVariable("DSDR_XIEGU_CAT").trimmed();
        DeviceDescriptor device;
        device.backendId = backendId();
        device.deviceId = QStringLiteral("g7250@%1").arg(address);
        device.model = QStringLiteral("Xiegu G7250");
        device.displayName = port.isEmpty()
            ? tr("Xiegu G7250 · %1").arg(address)
            : tr("Xiegu G7250 · %1 · %2").arg(address, port);
        device.transport = QStringLiteral("udp");
        device.address = address;
        device.extra.insert(QStringLiteral("lanAddress"), address);
        device.extra.insert(QStringLiteral("catPort"), port);
        device.extra.insert(QStringLiteral("catBaud"), kDefaultCatBaud);
        emit deviceFound(device);
    }
    emit discoveryFinished();
}

void XieguBackend::stopDiscovery()
{
}

// ── Apertura e chiusura ─────────────────────────────────────────────────

void XieguBackend::open(const DeviceDescriptor &device)
{
    close();
    m_device = device;
    m_radioModel = device.model;
    m_radioAddress = device.extra.value(QStringLiteral("lanAddress")).toString().trimmed();
    if (m_radioAddress.isEmpty())
        m_radioAddress = configuredAddress();
    m_catPort = device.extra.value(QStringLiteral("catPort")).toString().trimmed();
    m_catBaud = device.extra.value(QStringLiteral("catBaud"), kDefaultCatBaud).toInt();
    m_swapIq = configuredSwapIq();
    setState(BackendState::Connecting);

    m_iqRing->clear();
    m_sequence = 0;
    m_lastPackets = 0;
    m_silenceReported = false;
    m_catOpen = false;
    m_catKnown = false;
    m_pttKnown = false;
    m_radioTransmitting = false;
    m_ptt = false;
    m_open = true;

    startLink();

    // Senza CAT la radio non si comanda: niente PTT, e il VFO lo decide il
    // client. Si riceve lo stesso dalla rete, ed è meglio di niente.
    if (m_catPort.isEmpty() && !m_catFactory) {
        reportError(BackendError::Code::NotFound,
                    tr("Nessuna porta CI-V: il G7250 si riceve dalla rete ma non si "
                       "comanda, e non trasmette."));
    } else {
        startCat();
    }

    // L'uscita verso il codec della radio: è la trasmissione. Si apre subito
    // e resta aperta, come in audiorig — aprirla al PTT costerebbe le prime
    // sillabe di ogni chiamata.
    const QString wanted = device.extra.value(QStringLiteral("audioOutput"),
                                              QSettings().value(kSettingsAudioOutput))
                               .toString();
    // «none»: nessuna uscita, voluto (le prove, o una stazione che trasmette
    // da un altro programma). Il ring TX esiste lo stesso.
    const QAudioDevice output = wanted == QLatin1String("none") ? QAudioDevice()
                                                                 : pickOutput(wanted);
    if (wanted == QLatin1String("none")) {
        qCInfo(dsdrHal) << "xiegu: nessuna uscita audio, per scelta";
    } else if (output.isNull()) {
        reportError(BackendError::Code::NotFound,
                    tr("Non trovo la scheda audio USB del G7250: la ricezione funziona, "
                       "la trasmissione no. Sceglila dal pannello."));
    } else if (!m_playback->start(output)) {
        reportError(BackendError::Code::NotFound, m_playback->errorString());
    }

    m_silence.start();
    setState(BackendState::Streaming);
}

void XieguBackend::close()
{
    m_silence.stop();
    m_pttGuard.stop();
    if (m_ptt) {
        m_ptt = false;
        emit pttChanged(false);
    }
    stopCat();
    stopLink();
    m_playback->stop();
    m_channels.clear();
    m_panadapters.clear();
    if (m_open) {
        m_open = false;
        setState(BackendState::Idle);
    }
}

void XieguBackend::startLink()
{
    stopLink();
    auto *link = new XieguLanLink;
    link->setIqHandler([this](const float *interleaved, std::size_t pairs) {
        onIq(interleaved, pairs);
    });
    auto *thread = new QThread;
    thread->setObjectName(QStringLiteral("dsdr-xiegu-lan"));
    link->moveToThread(thread);
    connect(thread, &QThread::finished, link, &QObject::deleteLater);
    connect(link, &XieguLanLink::failed, this, [this](const QString &message) {
        reportError(BackendError::Code::TransportError, message, true);
    });
    connect(link, &XieguLanLink::started, this, [this](quint16 port) { m_iqPort = port; });
    m_iqPort = 0;
    m_link = link;
    m_linkThread = thread;
    thread->start();
    QMetaObject::invokeMethod(link, [link, address = m_radioAddress, radioPort = m_radioPort,
                                     localPort = m_localPort, swap = m_swapIq] {
        link->start(address, radioPort, localPort, swap);
    }, Qt::QueuedConnection);
    if (m_centerHz.load() > 0)
        tuneLan(m_centerHz.load());
}

void XieguBackend::stopLink()
{
    QPointer<XieguLanLink> link = m_link;
    QPointer<QThread> thread = m_linkThread;
    m_link = nullptr;
    m_linkThread = nullptr;
    if (link) {
        disconnect(link, nullptr, this, nullptr);
        // Fermo e senza gestore prima che l'oggetto muoia: un datagramma in
        // arrivo non deve più scrivere nel ring di un backend chiuso.
        // Il contesto della chiamata è l'oggetto stesso: se muore prima, la
        // chiamata non parte. Dentro, un puntatore semplice basta.
        XieguLanLink *raw = link.data();
        QMetaObject::invokeMethod(raw, [raw] {
            raw->stop();
            raw->setIqHandler({});
        }, Qt::BlockingQueuedConnection);
    }
    if (thread) {
        thread->quit();
        thread->wait();
        delete thread;
    }
}

void XieguBackend::startCat()
{
    stopCat();
    std::unique_ptr<audiorig::ICatDriver> driver =
        m_catFactory ? m_catFactory() : audiorig::makeCatDriver(QStringLiteral("civ"));
    auto *controller = new audiorig::CatController(std::move(driver));
    auto *thread = new QThread;
    thread->setObjectName(QStringLiteral("dsdr-xiegu-cat"));
    controller->moveToThread(thread);
    connect(thread, &QThread::finished, controller, &QObject::deleteLater);
    connect(controller, &audiorig::CatController::stateRead, this, &XieguBackend::onCatState);
    connect(controller, &audiorig::CatController::lost, this, &XieguBackend::onCatLost);
    connect(controller, &audiorig::CatController::opened, this,
            [this](const QString &model, const QString &port, int baud) {
                m_catOpen = true;
                if (!model.isEmpty())
                    m_radioModel = model;
                qCInfo(dsdrHal) << "xiegu: CI-V aperto su" << port << baud << "baud —" << model;
                emit capabilitiesChanged();
            });
    m_cat = controller;
    m_catThread = thread;
    thread->start();
    QMetaObject::invokeMethod(controller, "open", Qt::QueuedConnection,
                              Q_ARG(QString, m_catPort), Q_ARG(int, m_catBaud),
                              Q_ARG(int, 8), Q_ARG(int, 0), Q_ARG(int, 1), Q_ARG(int, -1),
                              Q_ARG(bool, false), Q_ARG(bool, false), Q_ARG(int, 0));
}

void XieguBackend::stopCat()
{
    QPointer<audiorig::CatController> controller = m_cat;
    QPointer<QThread> thread = m_catThread;
    m_cat = nullptr;
    m_catThread = nullptr;
    m_catOpen = false;
    if (controller) {
        disconnect(controller, nullptr, this, nullptr);
        // Il PTT si lascia prima di chiudere, e si aspetta che sia partito:
        // una radio abbandonata in trasmissione è il difetto peggiore che
        // questo file possa avere.
        QMetaObject::invokeMethod(controller, "setPtt", Qt::BlockingQueuedConnection,
                                  Q_ARG(bool, false));
        QMetaObject::invokeMethod(controller, "close", Qt::BlockingQueuedConnection);
    }
    if (thread) {
        thread->quit();
        thread->wait();
        delete thread;
    }
}

// ── Piano dati RX ───────────────────────────────────────────────────────

void XieguBackend::tuneLan(qint64 hz)
{
    if (!m_link || hz <= 0)
        return;
    XieguLanLink *link = m_link.data();
    QMetaObject::invokeMethod(link, [link, hz] { link->tune(hz); }, Qt::QueuedConnection);
}

void XieguBackend::onIq(const float *interleaved, std::size_t pairs)
{
    // Nel thread del collegamento: produttore unico del ring IQ.
    const std::size_t samples = pairs * 2;
    if (m_iqRing->space() < samples)
        m_iqRing->discard(samples - m_iqRing->space());
    m_iqRing->write(interleaved, samples);

    IqFrame frame;
    frame.channel = kInvalidChannel;
    frame.sequence = m_sequence.fetch_add(1) + 1;
    frame.centerFrequencyHz = m_centerHz.load();
    frame.sampleRate = kIqSampleRate;
    frame.frameCount = static_cast<quint32>(pairs);
    emit iqFrameReady(frame);
}

void XieguBackend::onSilence()
{
    // Un puntatore solo, letto una volta: QPointer si rilegge a ogni `->`, e
    // GCC 16 vede (giustamente, in teoria) un nullo fra il controllo e l'uso.
    const XieguLanLink *link = m_link.data();
    if (!m_open || !link || link->packets() > 0)
        return;
    m_silenceReported = true;
    reportError(BackendError::Code::TransportError,
                tr("Nessun IQ dal G7250 su %1. Controlla che il corpo radio sia in rete a "
                   "quell'indirizzo (di fabbrica 192.168.3.199), che il firewall lasci "
                   "entrare UDP %2 e che il firmware sia almeno 1.0.1.")
                    .arg(m_radioAddress)
                    .arg(m_localPort));
}

// ── Frequenza, canali, modo ─────────────────────────────────────────────

void XieguBackend::setCenterFrequency(qint64 hz)
{
    if (hz <= 0)
        return;
    hz = clampTuneFrequency(hz);
    const bool changed = m_centerHz.exchange(hz) != hz;
    tuneLan(hz);
    if (m_cat && m_catOpen)
        QMetaObject::invokeMethod(m_cat, "setFrequency", Qt::QueuedConnection, Q_ARG(qint64, hz));
    if (changed)
        emit centerFrequencyChanged(hz);
}

void XieguBackend::setSampleRate(double rate)
{
    // Una sola velocità, quella della radio.
    Q_UNUSED(rate)
}

double XieguBackend::sampleRate() const
{
    return kIqSampleRate;
}

ChannelId XieguBackend::createRxChannel(const RxChannelConfig &config)
{
    if (m_channels.size() >= 1)
        return kInvalidChannel;
    RxChannelConfig synchronised = config;
    if (m_catKnown)
        synchronised.mode = m_radioMode;
    const ChannelId id = m_nextChannelId++;
    m_channels.insert(id, synchronised);
    return id;
}

void XieguBackend::destroyRxChannel(ChannelId channel)
{
    m_channels.remove(channel);
}

QList<ChannelId> XieguBackend::channels() const
{
    return m_channels.keys();
}

void XieguBackend::setFrequency(ChannelId channel, qint64 hz)
{
    auto it = m_channels.find(channel);
    if (it == m_channels.end() || hz <= 0)
        return;
    it->frequencyHz = hz;
    // Il VFO lo decide la radio: le si chiede, e quando il CAT conferma lo
    // spettro si centra lì.
    if (m_cat && m_catOpen)
        QMetaObject::invokeMethod(m_cat, "setFrequency", Qt::QueuedConnection, Q_ARG(qint64, hz));
    else
        setCenterFrequency(hz);
}

void XieguBackend::setDemod(ChannelId channel, DemodMode mode)
{
    auto it = m_channels.find(channel);
    if (it == m_channels.end())
        return;
    it->mode = mode;
    if (m_cat && m_catOpen)
        QMetaObject::invokeMethod(m_cat, "setMode", Qt::QueuedConnection,
                                  Q_ARG(int, static_cast<int>(mode)));
}

void XieguBackend::setFilter(ChannelId channel, int lowHz, int highHz)
{
    auto it = m_channels.find(channel);
    if (it == m_channels.end())
        return;
    it->filterLowHz = lowHz;
    it->filterHighHz = highHz;
}

PanId XieguBackend::createPanadapter(const PanConfig &config)
{
    if (m_panadapters.size() >= 1)
        return kInvalidPan;
    const PanId id = m_nextPanId++;
    m_panadapters.insert(id, config);
    return id;
}

void XieguBackend::destroyPanadapter(PanId pan)
{
    m_panadapters.remove(pan);
}

// ── CAT ─────────────────────────────────────────────────────────────────

void XieguBackend::onCatState(qint64 frequencyHz, int mode, bool transmitting, bool pttKnown,
                              int sMeterRaw, double signalDbm)
{
    m_sMeterRaw = sMeterRaw;
    m_signalDbm = signalDbm;
    m_pttKnown = pttKnown;

    if (pttKnown) {
        const bool fresh = monotonicMs() - m_pttChangedMs < kPttGraceMs;
        if (transmitting != m_radioTransmitting)
            m_radioTransmitting = transmitting;
        // La radio è tornata in ricezione da sé (o l'ha messa in trasmissione
        // il microfono): conta la radio, non quello che le avevamo chiesto.
        if (!fresh && transmitting != m_ptt) {
            if (m_ptt && !transmitting) {
                m_pttGuard.stop();
                m_playback->ring()->clear();
                qCWarning(dsdrHal) << "xiegu: la radio è tornata in ricezione da sé";
            }
            m_ptt = transmitting;
            emit pttChanged(transmitting);
        }
    }

    if (frequencyHz > 0) {
        m_catKnown = true;
        m_radioMode = static_cast<DemodMode>(mode);
        // Il VFO l'ha deciso la radio (o l'ha confermato): lo spettro si centra
        // lì, e il ricevitore lo segue.
        if (frequencyHz != m_centerHz.load()) {
            m_centerHz = frequencyHz;
            tuneLan(frequencyHz);
            emit centerFrequencyChanged(frequencyHz);
        }
        for (auto it = m_channels.begin(); it != m_channels.end(); ++it) {
            it->frequencyHz = frequencyHz;
            it->mode = m_radioMode;
        }
        emit receiverStateChanged(frequencyHz, m_radioMode);
    }

    MeterFrame meters;
    meters.channel = m_channels.isEmpty() ? kInvalidChannel : m_channels.begin().key();
    if (std::isfinite(signalDbm))
        meters.signalDbm = static_cast<float>(signalDbm);
    else if (sMeterRaw >= 0)
        meters.signalDbm = -127.0f + static_cast<float>(sMeterRaw) * (67.0f / 255.0f);
    emit meterUpdate(meters);
}

void XieguBackend::onCatLost(const QString &reason)
{
    const bool wasOpen = m_catOpen;
    m_catOpen = false;
    m_catKnown = false;
    m_pttKnown = false;
    if (m_ptt)
        releasePtt(tr("CAT perso durante la trasmissione"));
    reportError(BackendError::Code::TransportError,
                wasOpen ? tr("CI-V perso: la ricezione dalla rete continua, la trasmissione no — %1")
                              .arg(reason)
                        : tr("CI-V non aperto su %1: la ricezione dalla rete continua, la "
                             "trasmissione no — %2")
                              .arg(m_catPort, reason));
}

// ── Trasmissione ────────────────────────────────────────────────────────

void XieguBackend::setPtt(bool transmit)
{
    if (m_ptt == transmit)
        return;
    if (transmit && (!m_open || !m_cat || !m_catOpen)) {
        reportError(BackendError::Code::TransportError,
                    tr("PTT non disponibile: il CI-V del G7250 non è aperto."));
        return;
    }
    m_ptt = transmit;
    m_pttChangedMs = monotonicMs();
    if (transmit) {
        m_pttSinceMs = m_pttChangedMs;
        m_lastVoiceMs = m_pttChangedMs;
        m_pttGuard.start();
    } else {
        m_pttGuard.stop();
        // Si svuota rilasciando, non premendo: il primo blocco della chiamata
        // dopo il motore TX l'ha già scritto.
        m_playback->ring()->clear();
    }
    if (m_cat)
        QMetaObject::invokeMethod(m_cat, "setPtt", Qt::QueuedConnection, Q_ARG(bool, transmit));
    emit pttChanged(transmit);
}

void XieguBackend::releasePtt(const QString &why)
{
    if (!m_ptt)
        return;
    qCWarning(dsdrHal) << "xiegu: PTT rilasciato —" << why;
    setPtt(false);
    reportError(BackendError::Code::TransportError, tr("PTT rilasciato: %1.").arg(why));
}

void XieguBackend::onPttGuard()
{
    if (!m_ptt) {
        m_pttGuard.stop();
        return;
    }
    const qint64 now = monotonicMs();
    if (m_playback->ring()->available() > 0)
        m_lastVoiceMs = now;
    if (now - m_lastVoiceMs >= m_noVoiceMs) {
        releasePtt(tr("da %1 secondi non arrivava voce da trasmettere")
                       .arg(QString::number(m_noVoiceMs / 1000.0, 'f', 1)));
        return;
    }
    if (now - m_pttSinceMs >= m_maxTransmitMs)
        releasePtt(tr("trasmissione più lunga di %1 secondi").arg(m_maxTransmitMs / 1000));
}

void XieguBackend::setTxFrequency(qint64 hz)
{
    // Half-duplex con un VFO solo: si trasmette dove si riceve.
    setCenterFrequency(hz);
}

SampleRing *XieguBackend::txStream()
{
    // Il ring dell'uscita audio verso il codec della radio, non una copia.
    return m_playback->ring();
}

SampleRing *XieguBackend::iqStream(ChannelId channel) const
{
    Q_UNUSED(channel)
    return m_iqRing.get();
}

SampleRing *XieguBackend::audioStream(ChannelId channel) const
{
    Q_UNUSED(channel)
    return nullptr;   // si demodula l'IQ, non l'audio della radio
}

SampleRing *XieguBackend::spectrumStream(PanId pan) const
{
    Q_UNUSED(pan)
    return nullptr;
}

// ── Pannello e dichiarazione ────────────────────────────────────────────

QVariantMap XieguBackend::status() const
{
    QVariantMap s;
    s.insert(QStringLiteral("radio"), displayName());
    s.insert(QStringLiteral("lanAddress"), m_radioAddress.isEmpty() ? configuredAddress()
                                                                      : m_radioAddress);
    s.insert(QStringLiteral("catPort"), m_catPort);
    s.insert(QStringLiteral("catBaud"), m_catBaud);
    s.insert(QStringLiteral("catOpen"), m_catOpen);
    s.insert(QStringLiteral("catKnown"), m_catKnown);
    s.insert(QStringLiteral("pttKnown"), m_pttKnown);
    s.insert(QStringLiteral("radioTransmitting"), m_radioTransmitting);
    s.insert(QStringLiteral("ptt"), m_ptt);
    s.insert(QStringLiteral("swapIq"), m_swapIq);
    s.insert(QStringLiteral("iqPort"), m_iqPort);
    const XieguLanLink *link = m_link.data();
    const quint64 packets = link ? link->packets() : 0;
    const qint64 sinceIq = link ? link->msSinceLastPacket() : -1;
    s.insert(QStringLiteral("iqPackets"), QVariant::fromValue(packets));
    s.insert(QStringLiteral("iqForeign"), QVariant::fromValue(link ? link->foreignDatagrams() : 0));
    s.insert(QStringLiteral("iqOdd"), QVariant::fromValue(link ? link->oddDatagrams() : 0));
    s.insert(QStringLiteral("retunes"), QVariant::fromValue(link ? link->retunes() : 0));
    s.insert(QStringLiteral("msSinceIq"), sinceIq);
    s.insert(QStringLiteral("iqFlowing"), packets > 0 && sinceIq >= 0 && sinceIq < 1000);
    s.insert(QStringLiteral("audioOutput"), m_playback->deviceName());
    s.insert(QStringLiteral("txAudioActive"), m_playback->isActive());
    s.insert(QStringLiteral("txUnderruns"), QVariant::fromValue(m_playback->underrunCount()));
    s.insert(QStringLiteral("sMeterRaw"), m_sMeterRaw);
    return s;
}

QVariantList XieguBackend::serialPorts() const
{
    QVariantList ports;
    for (const QSerialPortInfo &info : QSerialPortInfo::availablePorts()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("port"), info.portName());
        entry.insert(QStringLiteral("description"), info.description());
        entry.insert(QStringLiteral("manufacturer"), info.manufacturer());
        entry.insert(QStringLiteral("serial"), info.serialNumber());
        QSerialPort probe(info);
        const bool free = probe.open(QIODevice::ReadWrite);
        if (free)
            probe.close();
        entry.insert(QStringLiteral("busy"), !free);
        ports.append(entry);
    }
    return ports;
}

QVariantList XieguBackend::audioOutputs() const
{
    QVariantList list;
    for (const QAudioDevice &device : dsdr::audio::AudioOut::outputs()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("id"), QString::fromUtf8(device.id()));
        entry.insert(QStringLiteral("name"), device.description());
        list.append(entry);
    }
    return list;
}

QVariant XieguBackend::nativeCommand(const QString &command, const QVariantMap &args)
{
    if (command == QLatin1String("device.serialPorts"))
        return serialPorts();
    if (command == QLatin1String("device.catDrivers")) {
        return QVariantList{QVariantMap{{QStringLiteral("id"), QStringLiteral("civ")},
                                        {QStringLiteral("label"),
                                         tr("Xiegu · CI-V (USB del pannello)")}}};
    }
    if (command == QLatin1String("device.catDefaults")) {
        return QVariantMap{{QStringLiteral("baud"), kDefaultCatBaud},
                           {QStringLiteral("dataBits"), 8},
                           {QStringLiteral("parity"), 0},
                           {QStringLiteral("stopBits"), 1},
                           {QStringLiteral("flowControl"), -1},
                           {QStringLiteral("dtr"), false},
                           {QStringLiteral("rts"), false}};
    }
    if (command == QLatin1String("device.manualEntryAction"))
        return tr("METTI IL G7250 NELL'ELENCO");
    if (command == QLatin1String("device.manualEntryHint")) {
        return tr("La porta è quella CI-V della USB del pannello (CH342), a 115200 baud. "
                  "L'indirizzo di rete del corpo radio si cambia dal pannello Xiegu: "
                  "ora è %1.")
            .arg(configuredAddress());
    }
    if (command == QLatin1String("device.declare")) {
        const QString port = args.value(QStringLiteral("port")).toString().trimmed();
        if (port.isEmpty())
            return false;
        const QString address = configuredAddress();
        DeviceDescriptor device;
        device.backendId = backendId();
        device.deviceId = QStringLiteral("g7250@%1|%2").arg(address, port);
        device.model = QStringLiteral("Xiegu G7250");
        device.displayName = tr("Xiegu G7250 · %1 · %2").arg(address, port);
        device.transport = QStringLiteral("udp");
        device.address = address;
        device.extra.insert(QStringLiteral("lanAddress"), address);
        device.extra.insert(QStringLiteral("catPort"), port);
        const int baud = args.value(QStringLiteral("baud"), 0).toInt();
        device.extra.insert(QStringLiteral("catBaud"), baud > 0 ? baud : kDefaultCatBaud);
        qCInfo(dsdrHal) << "xiegu: G7250 dichiarato" << address << port;
        emit deviceFound(device);
        return true;
    }

    if (command == QLatin1String("xiegu.status"))
        return status();
    if (command == QLatin1String("xiegu.outputs"))
        return audioOutputs();
    if (command == QLatin1String("xiegu.setAudioOutput")) {
        const QAudioDevice output = pickOutput(args.value(QStringLiteral("id")).toString());
        if (output.isNull())
            return false;
        m_playback->stop();
        const bool ok = m_playback->start(output);
        if (ok) {
            const QString id = QString::fromUtf8(output.id());
            m_device.extra.insert(QStringLiteral("audioOutput"), id);
            QSettings().setValue(kSettingsAudioOutput, id);
        }
        return ok;
    }
    if (command == QLatin1String("xiegu.setAddress")) {
        const QString address = args.value(QStringLiteral("address")).toString().trimmed();
        if (QHostAddress(address).isNull())
            return false;
        QSettings().setValue(kSettingsAddress, address);
        if (m_open && address != m_radioAddress) {
            m_radioAddress = address;
            m_device.extra.insert(QStringLiteral("lanAddress"), address);
            startLink();
            m_silenceReported = false;
            m_silence.start();
        }
        return true;
    }
    if (command == QLatin1String("xiegu.setSwapIq")) {
        m_swapIq = args.value(QStringLiteral("swap")).toBool();
        QSettings().setValue(kSettingsSwapIq, m_swapIq);
        if (XieguLanLink *link = m_link.data()) {
            QMetaObject::invokeMethod(link, [link, swap = m_swapIq] { link->setSwapIq(swap); },
                                      Qt::QueuedConnection);
        }
        return true;
    }
    return IRadioBackend::nativeCommand(command, args);
}

} // namespace dsdr::hal::xiegu
