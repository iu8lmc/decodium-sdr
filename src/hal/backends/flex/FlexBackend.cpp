// SPDX-License-Identifier: GPL-3.0-or-later
//
// Collegamento, slice, trasmissione DAX, PTT e chiusura: adattati da
// Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon,
// src/net/flex/FlexRadioLink.cpp al commit a28f0551 — GPL-3.0, stesso autore),
// provati su una FLEX-8600 vera. Il flusso DAX IQ è di DECODIUM SDR e non è
// provato su una radio vera. Vedi FlexBackend.h.
#include "hal/backends/flex/FlexBackend.h"

#include "hal/HalLog.h"
#include "hal/backends/flex/FlexProtocol.h"
#include "hal/backends/flex/FlexTrace.h"

#include <QCoreApplication>
#include <QNetworkInterface>
#include <QSettings>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace dsdr::hal::flex {

namespace {

/// Capienza del ring IQ: circa mezzo secondo a 192 kS/s, coppie I/Q.
constexpr std::size_t kIqRingFloats = 192000;

/// Il carico più grande che si decodifica: un datagramma da 16 KB.
constexpr std::size_t kMaxDecodedFloats = 16 * 1024 / 4;

/// Le velocità di un flusso DAX IQ. Non sono libere: chiederne una fuori
/// elenco fa nascere il flusso a 48 kS/s senza dirlo.
constexpr double kSampleRates[] = {24000.0, 48000.0, 96000.0, 192000.0};

/// Quanto si aspetta un pacchetto IQ prima di dire che non arriva niente.
constexpr int kSilenceMs = 3000;

/// Il panadapter che si crea quando non ce n'è uno da usare. La radio usa le
/// misure per decidere quanti punti mandare; lo spettro lo calcoliamo noi
/// dall'IQ, ma il panadapter serve lo stesso: è l'oggetto a cui il DAX IQ si
/// lega.
constexpr int kPanWidth = 800;
constexpr int kPanHeight = 200;

/// Capienza del ring di trasmissione: un quinto di secondo a 48 kHz. Più
/// lungo vorrebbe dire una voce che arriva in aria in ritardo.
constexpr std::size_t kTxRingFrames = 9600;

/// Il guinzaglio del PTT, in secondi. Se il canale di comando cade mentre si è
/// in aria, o il programma si impianta, nessuno manderebbe più `xmit 0`. Due
/// minuti sono più di qualunque chiamata e meno di qualunque danno.
constexpr int kTransmitWatchdogSeconds = 120;

constexpr int kSliceWatchMs = 4000;
constexpr quint16 kRadioVitaSourcePort = 4993;
constexpr int kKnockMs = 500;
constexpr int kMaxKnocks = 20;
// Da soli sulla radio: quanto si aspetta quello che la radio ha da dire prima
// di aprirsi il ricevitore, e quante volte si ripassa a controllare.
constexpr int kOwnReceiverMs = 800;
constexpr int kOwnReceiverMaxPasses = 6;
constexpr int kReconnectMs = 5000;

quint64 nowNs()
{
    return static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

QString settingsKey(const char *name)
{
    return QStringLiteral("FlexRadio/") + QLatin1String(name);
}

} // namespace

FlexBackend::FlexBackend(QObject *parent)
    : IRadioBackend(parent)
    , m_iqRing(std::make_unique<SampleRing>(kIqRingFloats))
    , m_txRing(std::make_unique<SampleRing>(kTxRingFrames))
{
    m_decoded.resize(kMaxDecodedFloats);
    m_clock.start();

    QSettings settings;
    m_daxIqChannel   = std::clamp(settings.value(settingsKey("daxIqChannel"), 1).toInt(), 1, 4);
    m_preferredSlice = settings.value(settingsKey("slice")).toString().trimmed().toUpper();
    m_daxTxGain      = std::clamp(settings.value(settingsKey("daxTxGain"), 50).toInt(), 0, 100);

    m_api.setStationName(QStringLiteral("DecodiumSDR"));
    // I panadapter e i flussi DAX IQ servono a noi, non a Decodium 4.0.
    m_api.setExtraSubscriptions({QStringLiteral("pan all"), QStringLiteral("daxiq all")});

    // I comandi del pannello escono dalla stessa connessione di tutti gli altri.
    m_controls.setSender([this](const QString &command, FlexRadioControls::Reply reply) {
        if (m_api.isConnected())
            m_api.send(command, std::move(reply));
    });

    connect(&m_api, &FlexApiClient::connected, this, &FlexBackend::onApiConnected);
    connect(&m_api, &FlexApiClient::disconnected, this, &FlexBackend::onApiDisconnected);
    connect(&m_api, &FlexApiClient::statusReceived, this, &FlexBackend::onStatus);
    connect(&m_api, &FlexApiClient::boundToStation, this, [this](const QString &station) {
        setStatusText(tr("In condivisione con %1").arg(station));
    });
    connect(&m_api, &FlexApiClient::errorOccurred, this, [this](const QString &message) {
        setStatusText(tr("FlexRadio: %1").arg(message));
        // Il primo collegamento che non riesce è un errore: l'indirizzo è
        // sbagliato o la radio è spenta, e riprovare in silenzio lascerebbe
        // l'operatore ad aspettare. Una radio persa dopo, invece, si riprova.
        if (m_wantConnected && !m_everConnected) {
            m_wantConnected = false;
            m_open = false;
            m_reconnect.stop();
            reportError(BackendError::Code::TransportError,
                        tr("Canale di comando non aperto: %1").arg(message), true);
        }
    });
    connect(&m_api, &FlexApiClient::radioMessage, this, [this](const QString &text, bool isError) {
        traceNote(QStringLiteral("messaggio della radio: %1").arg(text));
        if (isError)
            setStatusText(tr("FlexRadio: %1").arg(text));
    });

    m_vita.setIqHandler([this](const VitaPacket &packet) { onIqPacket(packet); });
    connect(&m_vita, &FlexVitaStream::metersReceived, this,
            [this](const QHash<quint16, qint16> &meters) {
                m_controls.applyMeterValues(meters);
                publishTxMeters();
            });
    connect(&m_vita, &FlexVitaStream::errorOccurred, this, [this](const QString &message) {
        reportError(BackendError::Code::PermissionDenied, message);
    });

    // La coda di trasmissione si è svuotata: se il PTT aspettava solo quello,
    // si rilascia. Arriva dal thread della trasmissione.
    m_vita.pacer().setDrainedCallback([this] {
        if (!m_pttOffPending.load())
            return;
        QMetaObject::invokeMethod(this, [this] {
            // Un istante di margine: l'ultimo pacchetto è appena partito e la
            // radio lo deve ancora suonare.
            QTimer::singleShot(40, this, [this] {
                if (m_pttOffPending.load())
                    sendPttOff();
            });
        }, Qt::QueuedConnection);
    });

    m_pttGuard.setInterval(250);
    connect(&m_pttGuard, &QTimer::timeout, this, &FlexBackend::checkPttGuard);

    m_pttOffGuard.setSingleShot(true);
    m_pttOffGuard.setInterval(1500);
    connect(&m_pttOffGuard, &QTimer::timeout, this, [this] {
        if (m_pttOffPending.load()) {
            traceNote(QStringLiteral("la coda di trasmissione non si e' svuotata: rilascio il PTT"));
            sendPttOff();
        }
    });

    m_txWatchdog.setSingleShot(true);
    m_txWatchdog.setInterval(kTransmitWatchdogSeconds * 1000);
    connect(&m_txWatchdog, &QTimer::timeout, this, &FlexBackend::onTransmitWatchdog);

    m_silenceTimer.setSingleShot(true);
    m_silenceTimer.setInterval(kSilenceMs);
    connect(&m_silenceTimer, &QTimer::timeout, this, &FlexBackend::checkForSilence);

    m_knockTimer.setInterval(kKnockMs);
    connect(&m_knockTimer, &QTimer::timeout, this, [this] {
        if (m_iqPackets > 0 || ++m_knocks > kMaxKnocks || !m_api.isConnected()) {
            m_knockTimer.stop();
            return;
        }
        m_vita.knock(m_radioPort);
        m_vita.knock(kRadioVitaSourcePort);
    });
    m_sliceWatch.setSingleShot(true);
    m_sliceWatch.setInterval(kSliceWatchMs);

    connect(&m_discovery, &FlexDiscovery::radiosChanged, this, &FlexBackend::reportDiscoveredRadios);
    connect(&m_discovery, &FlexDiscovery::errorOccurred, this, [this](const QString &message) {
        reportError(BackendError::Code::PermissionDenied, message);
    });
    m_discoveryWindow.setSingleShot(true);
    m_discoveryWindow.setInterval(2500);
    connect(&m_discoveryWindow, &QTimer::timeout, this, [this] {
        reportDiscoveredRadios();
        m_discovery.stop();
        emit discoveryFinished();
    });

    m_reconnect.setInterval(kReconnectMs);
    connect(&m_reconnect, &QTimer::timeout, this, [this] {
        if (!m_wantConnected) {
            m_reconnect.stop();
            return;
        }
        if (m_api.state() == LinkState::Disconnected || m_api.state() == LinkState::Failed) {
            traceNote(QStringLiteral("riprovo il collegamento"));
            connectToRadio();
        }
    });

    // All'uscita del programma, finché c'è ancora il ciclo degli eventi: il
    // distruttore può arrivare tardi, o non arrivare affatto.
    if (auto *app = QCoreApplication::instance())
        connect(app, &QCoreApplication::aboutToQuit, this, &FlexBackend::shutdownNow);

    m_statusText = tr("Non collegato");
}

FlexBackend::~FlexBackend()
{
    shutdownNow();
    m_tuner.stop();
    m_vita.stop();
}

QString FlexBackend::displayName() const
{
    return m_device.displayName.isEmpty() ? QStringLiteral("FlexRadio") : m_device.displayName;
}

BackendCapabilities FlexBackend::capabilities() const
{
    BackendCapabilities caps;

    // Un Flex demodula a bordo, ma qui prendiamo l'IQ: la demodulazione è
    // nostra, e con essa tutta la catena della SPEC-003.
    caps.maxRxChannels = 4;
    caps.coherentRx = true;
    caps.maxPanadapters = 1;
    // PTT sul canale di comando e voce DAX verso la porta dati della radio.
    // Mezzo duplex, come la radio.
    caps.tx = TxSupport::Ptt;

    caps.demod = DspLocation::Client;
    caps.modulation = DspLocation::Device;
    caps.agc = DspLocation::Client;
    caps.spectrum = DspLocation::Client;

    for (const double rate : kSampleRates)
        caps.sampleRates.append(rate);
    caps.defaultSampleRate = 192000.0;

    caps.minFrequencyHz = 30'000;
    caps.maxFrequencyHz = 54'000'000;
    caps.hasHardwareFilters = true;
    caps.hasPreamp = true;
    caps.hasAttenuator = true;
    caps.adcBits = 16;
    caps.multiClient = true;      // SmartSDR gira quasi sempre accanto
    caps.remoteCapable = true;
    caps.supportsRecording = true;
    // Collegamento, slice, controlli della radio e Tuner Genius XL.
    caps.nativePanels << QStringLiteral("FlexDevicePanel");
    return caps;
}

void FlexBackend::setState(BackendState state)
{
    if (m_state == state)
        return;
    m_state = state;
    emit stateChanged(state);
}

void FlexBackend::reportError(BackendError::Code code, const QString &message, bool fatal)
{
    qCWarning(dsdrHal) << "flex:" << message;
    traceNote(QStringLiteral("errore: %1").arg(message));
    emit errorOccurred(BackendError{code, message, QString(), fatal});
    if (fatal)
        setState(BackendState::Error);
}

void FlexBackend::setStatusText(const QString &text)
{
    if (m_statusText == text)
        return;
    m_statusText = text;
    qCInfo(dsdrHal) << "flex:" << text;
    traceNote(QStringLiteral("stato: %1").arg(text));
}

void FlexBackend::setWarning(const QString &text)
{
    if (m_warning == text)
        return;
    m_warning = text;
    if (!text.isEmpty())
        traceNote(QStringLiteral("avviso: %1").arg(text));
}

QString FlexBackend::stepName(IqStep step)
{
    switch (step) {
    case IqStep::CreatePan:    return tr("creazione del panadapter");
    case IqStep::BindPan:      return tr("assegnazione del canale DAX IQ al panadapter");
    case IqStep::CreateStream: return tr("creazione del flusso DAX IQ");
    case IqStep::SetRate:      return tr("scelta della velocità del flusso DAX IQ");
    case IqStep::Streaming:    return tr("attesa dei campioni");
    case IqStep::Idle:         break;
    }
    return tr("nessun passo");
}

// ── Ricerca ──────────────────────────────────────────────────────────────
//
// Come in Decodium 4.0: ogni radio SmartSDR si annuncia una volta al secondo
// su UDP 4992, e basta ascoltare. Prima di questa revisione il backend non
// cercava niente, e un Flex trovato dal RadioScout restava «riconosciuto, non
// apribile»: non c'era un device da scegliere.
//
// Due variabili d'ambiente:
//  - DSDR_FLEX_NO_DISCOVERY: non ascolta. La conformance suite apre il primo
//    device di ogni backend e ci prova il PTT: nessuno deve poter mandare in
//    aria il Flex di casa lanciando i test (vale lo stesso per l'audiorig).
//  - DSDR_FLEX_ADDRESS: una radio che gli annunci non raggiungono (VPN, rete
//    di stazione instradata) o una radio simulata, come "indirizzo[:porta]".
void FlexBackend::startDiscovery()
{
    m_reportedRadios.clear();
    const QString manual = qEnvironmentVariable("DSDR_FLEX_ADDRESS").trimmed();
    if (!manual.isEmpty()) {
        QTimer::singleShot(0, this, [this, manual] {
            RadioInfo radio;
            radio.model = QStringLiteral("FlexRadio");
            radio.serial = QStringLiteral("manuale@") + manual;
            DeviceDescriptor device = descriptorFor(radio);
            device.address = manual;
            device.displayName = tr("FlexRadio a %1").arg(manual);
            emit deviceFound(device);
        });
    }
    if (qEnvironmentVariableIsSet("DSDR_FLEX_NO_DISCOVERY")) {
        QTimer::singleShot(0, this, [this] { emit discoveryFinished(); });
        return;
    }
    if (!m_discovery.start()) {
        QTimer::singleShot(0, this, [this] { emit discoveryFinished(); });
        return;
    }
    // Gli annunci arrivano una volta al secondo: due e mezzo bastano a sentire
    // tutte le radio accese.
    m_discoveryWindow.start();
    // Quelle già sentite da una ricerca precedente si dicono subito, ma non
    // dentro questa chiamata: la ricerca non consegna nulla in modo sincrono.
    QTimer::singleShot(0, this, &FlexBackend::reportDiscoveredRadios);
}

void FlexBackend::stopDiscovery()
{
    m_discoveryWindow.stop();
    m_discovery.stop();
}

DeviceDescriptor FlexBackend::descriptorFor(const RadioInfo &radio) const
{
    DeviceDescriptor device;
    device.backendId = backendId();
    device.deviceId = radio.serial;
    device.model = radio.model;
    device.serial = radio.serial;
    device.transport = QStringLiteral("tcp");
    device.address = radio.port == 4992
        ? radio.address.toString()
        : QStringLiteral("%1:%2").arg(radio.address.toString()).arg(radio.port);
    QString name = radio.displayName();
    if (!radio.model.isEmpty() && !name.startsWith(radio.model))
        name = radio.model + QStringLiteral(" · ") + name;
    device.displayName = name;
    device.extra.insert(QStringLiteral("firmware"), radio.version);
    device.extra.insert(QStringLiteral("callsign"), radio.callsign);
    device.extra.insert(QStringLiteral("inUse"), radio.inUse);
    // Le stazioni GUI già collegate (SmartSDR, Maestro): ci si legherà a loro.
    device.extra.insert(QStringLiteral("guiClients"), radio.guiClients.join(QStringLiteral(", ")));
    return device;
}

void FlexBackend::reportDiscoveredRadios()
{
    for (const RadioInfo &radio : m_discovery.radios()) {
        if (m_reportedRadios.contains(radio.serial))
            continue;
        m_reportedRadios.insert(radio.serial);
        qCInfo(dsdrHal) << "flex: trovata" << radio.model << radio.serial << "su" << radio.address;
        emit deviceFound(descriptorFor(radio));
    }
}

// ── Collegamento ─────────────────────────────────────────────────────────

void FlexBackend::open(const DeviceDescriptor &device)
{
    close();

    // "indirizzo" o "indirizzo:porta": la porta diversa dalla 4992 serve a una
    // radio simulata o dietro un inoltro.
    QString host = device.address.trimmed();
    quint16 port = 4992;
    const int colon = host.lastIndexOf(QLatin1Char(':'));
    if (colon > 0) {
        bool ok = false;
        const uint p = host.mid(colon + 1).toUInt(&ok);
        if (ok && p > 0 && p < 65536) {
            port = static_cast<quint16>(p);
            host = host.left(colon);
        }
    }
    const QHostAddress address(host);
    if (address.isNull() || address.protocol() != QAbstractSocket::IPv4Protocol) {
        reportError(BackendError::Code::NotFound,
                    tr("Indirizzo non valido: %1").arg(device.address), true);
        return;
    }

    // Gli annunci della radio dicono chi è collegato. Se non c'è nessuna
    // stazione GUI (SmartSDR, Maestro) non serve aspettare di vederne una: ci
    // si registra subito da soli. Senza annuncio (indirizzo dichiarato a mano)
    // si guarda, come prima.
    const bool announced = device.extra.contains(QStringLiteral("guiClients"));
    const bool alone = announced
        && device.extra.value(QStringLiteral("guiClients")).toString().trimmed().isEmpty();
    m_api.setRole(alone ? FlexApiClient::Role::Gui : FlexApiClient::Role::Auto);
    m_sliceRequested = false;
    m_ownReceiverPasses = 0;

    m_device = device;
    m_radioAddress = address;
    m_radioPort = port;
    m_wantConnected = true;
    m_everConnected = false;
    // Aperto da subito, come gli altri backend di rete: il core lo chiede appena
    // `open()` ritorna, e la stretta di mano finisce dopo. Se il primo
    // collegamento non riesce, lo si dice con un errore fatale.
    m_open = true;
    m_iqRing->clear();
    m_frames = 0;
    m_iqPackets = 0;
    setWarning(QString());
    setState(BackendState::Connecting);
    setStatusText(tr("Collegamento a %1...").arg(displayName()));
    m_reconnect.start();
    connectToRadio();
}

void FlexBackend::connectToRadio()
{
    m_api.connectToHost(m_radioAddress, m_radioPort);
}

void FlexBackend::onApiConnected()
{
    m_open = true;
    m_everConnected = true;
    setState(BackendState::Ready);
    setStatusText(m_api.boundTo().isEmpty()
                      ? tr("Collegato a %1").arg(displayName())
                      : tr("In condivisione con %1").arg(m_api.boundTo()));

    // I dati vanno e vengono dalla 4991, non dalla porta dei comandi. La
    // socket la sceglie il sistema: una porta fissa litigherebbe con SmartSDR.
    m_vita.setRadioEndpoint(m_radioAddress, m_radioDataPort, m_txRing.get());
    if (!m_vita.start()) {
        reportError(BackendError::Code::PermissionDenied,
                    tr("Non riesco ad aprire una porta UDP per i campioni."), true);
        return;
    }
    m_vita.pacer().setGain(static_cast<float>(m_daxTxGain) / 100.0f);
    qCInfo(dsdrHal) << "flex: porta UDP locale" << m_vita.boundPort();

    m_api.send(commandUdpPort(m_vita.boundPort()), [this](int code, const QString &) {
        if (code != 0) {
            reportError(BackendError::Code::ProtocolError,
                        tr("La radio ha rifiutato la porta UDP (codice 0x%1).").arg(code, 0, 16), true);
            return;
        }
        m_udpRegistered = true;
        knockUntilSamples();
        createDaxTransmitStream();
        if (m_slice.index >= 0 && hasPan(m_slice.pan))
            startIq(m_slice.pan);
    });

    armSliceWatch();
    // Con un FlexRadio in rete si cerca anche il Tuner Genius XL della stazione.
    m_tuner.start();
}

// Finché non arriva un campione si bussa alla radio dalla porta dati, una
// volta ogni mezzo secondo per dieci secondi: alla porta dei comandi (4992) e
// a quella da cui le FLEX-8000 mandano il VITA-49 (4993). Vedi
// FlexVitaStream::knock.
void FlexBackend::knockUntilSamples()
{
    m_knocks = 0;
    m_knockTimer.start();
    m_vita.knock(m_radioPort);
    m_vita.knock(kRadioVitaSourcePort);
}

void FlexBackend::onApiDisconnected()
{
    m_knockTimer.stop();
    m_tuner.stop();
    m_vita.stop();
    if (m_ptt) {
        // Il canale è caduto mentre si trasmetteva: il `xmit 0` non
        // arriverebbe mai. Si smette subito di mandare voce.
        m_ptt = false;
        qCWarning(dsdrHal) << "flex: PTT rilasciato, il canale di comando è caduto";
        emit pttChanged(false);
    }
    m_pttGuard.stop();
    m_pttOffGuard.stop();
    m_txWatchdog.stop();
    m_pttOffPending = false;
    m_sliceWatch.stop();
    m_silenceTimer.stop();

    m_slice = SliceState{};
    m_knownSlices.clear();
    m_knownPans.clear();
    m_createdSlice = -1;
    m_awaitingOwnSlice = false;
    m_sliceRequested = false;
    m_ownReceiverPasses = 0;
    m_iqStep = IqStep::Idle;
    m_udpRegistered = false;
    m_pan.clear();
    m_ownPan = false;
    m_panDaxIqBefore = -1;
    m_iqStreamId = 0;
    m_legacyIq = false;
    m_txStreamId = 0;
    m_txDaxEnabled = false;
    m_txClaimed = false;
    m_foreignTxBefore = 0;
    m_daxStreams.clear();
    m_foreignDaxOwners.clear();
    m_levelMeterBySlice.clear();
    m_radioTransmitting = false;
    m_controls.reset();

    if (m_wantConnected) {
        setState(BackendState::Connecting);
        setStatusText(tr("Collegamento con %1 perso, riprovo...").arg(displayName()));
        reportError(BackendError::Code::TransportError,
                    tr("Il FlexRadio ha chiuso il canale di comando: riprovo ogni %1 secondi.")
                        .arg(kReconnectMs / 1000));
    } else if (m_state != BackendState::Error) {
        m_open = false;
        setState(BackendState::Idle);
        setStatusText(tr("Non collegato"));
    } else {
        // Il primo collegamento è fallito e l'errore è già stato dato. Su
        // macOS il socket rifiutato si chiude anche con «disconnected», e
        // passare a Idle cancellava l'errore che l'interfaccia deve vedere.
        m_open = false;
    }
}

void FlexBackend::close()
{
    m_wantConnected = false;
    m_reconnect.stop();
    m_sliceWatch.stop();
    m_knockTimer.stop();
    m_silenceTimer.stop();
    m_pttGuard.stop();
    m_txWatchdog.stop();

    if (m_api.isConnected()) {
        // Prima di ogni altra cosa: se si stava trasmettendo, si smette.
        // Chiudere lasciando la radio in aria è il difetto peggiore che questo
        // file possa avere.
        if (m_ptt || m_pttOffPending.load()) {
            m_vita.pacer().endTransmission(0);
            sendPttOff();
        }
        tearDown();
        m_api.closeAfterReplies(500);
    } else {
        m_api.disconnectFromRadio();
    }
    if (m_ptt) {
        m_ptt = false;
        emit pttChanged(false);
    }
    m_tuner.stop();
    m_vita.stop();
    m_slice = SliceState{};
    m_knownSlices.clear();
    m_knownPans.clear();
    m_controls.reset();
    m_iqStep = IqStep::Idle;
    m_udpRegistered = false;
    m_pan.clear();
    m_open = false;
    m_channels.clear();
    m_panadapters.clear();
    setState(BackendState::Idle);
    setStatusText(tr("Non collegato"));
}

void FlexBackend::shutdownNow()
{
    if (!m_api.isConnected())
        return;
    // Il PTT prima di tutto: un programma che esce in trasmissione lascerebbe
    // la radio a trasmettere finché non scatta il suo timeout.
    m_vita.pacer().endTransmission(0);
    const FlexApiClient::Reply ack = [](int, const QString &) {};
    if (m_ptt || m_pttOffPending.load() || m_radioTransmitting) {
        traceNote(QStringLiteral("uscita durante la trasmissione: rilascio il PTT"));
        m_api.send(QStringLiteral("xmit 0"), ack);
        m_ptt = false;
        m_pttOffPending = false;
        // Prima di tutto il resto: che la radio l'abbia letto.
        m_api.waitForReplies(400);
    }
    m_wantConnected = false;
    m_reconnect.stop();
    tearDown();
    m_api.waitForReplies(400);
    m_api.disconnectFromRadio();
}

void FlexBackend::tearDown()
{
    traceNote(QStringLiteral("chiudo: %1 pacchetti ricevuti, %2 persi, %3 IQ illeggibili, %4 mandati, "
                             "%5 giri in ritardo, %6 buchi riempiti di silenzio")
                  .arg(m_vita.packetsReceived())
                  .arg(m_vita.packetsLost())
                  .arg(m_vita.packetsUnreadable())
                  .arg(m_vita.packetsSent())
                  .arg(m_vita.pacer().lateTicks())
                  .arg(m_vita.pacer().underruns()));
    m_silenceTimer.stop();
    // Con una risposta attesa: si chiude solo dopo che la radio li ha letti.
    const FlexApiClient::Reply ack = [](int, const QString &) {};
    if (m_createdSlice >= 0) {
        m_api.send(QStringLiteral("slice remove %1").arg(m_createdSlice), ack);
        m_createdSlice = -1;
    }
    m_awaitingOwnSlice = false;
    if (m_txDaxEnabled && m_txDaxBefore != 1) {
        // La radio torna a prendere l'audio di trasmissione dal microfono.
        m_api.send(QStringLiteral("transmit set dax=0"), ack);
    }
    m_txDaxEnabled = false;
    if (m_foreignTxBefore != 0 && m_daxStreams.contains(m_foreignTxBefore)) {
        // La trasmissione DAX torna a chi l'aveva prima di noi.
        traceNote(QStringLiteral("rendo la trasmissione DAX al flusso %1").arg(hexId(m_foreignTxBefore)));
        m_api.send(QStringLiteral("stream set %1 tx=1").arg(hexId(m_foreignTxBefore)), ack);
    }
    m_foreignTxBefore = 0;
    m_txClaimed = false;
    if (m_iqStreamId)
        m_api.send(commandRemoveStream(m_iqStreamId), ack);
    if (!m_pan.isEmpty()) {
        if (m_ownPan) {
            m_api.send(QStringLiteral("display pan remove %1").arg(m_pan), ack);
        } else if (m_iqStep != IqStep::Idle && !m_legacyIq && m_panDaxIqBefore >= 0
                   && m_panDaxIqBefore != m_daxIqChannel) {
            // Il panadapter è di SmartSDR: gli si rimette il canale che aveva.
            m_api.send(commandSetPanDaxIq(m_pan, m_panDaxIqBefore), ack);
        }
    }
    if (m_txStreamId)
        m_api.send(commandRemoveStream(m_txStreamId), ack);
    m_iqStreamId = 0;
    m_txStreamId = 0;
    m_ownPan = false;
    m_iqStep = IqStep::Idle;
    m_vita.stop();
}

// ── Stato dalla radio ────────────────────────────────────────────────────

void FlexBackend::onStatus(const QString &object, const QMap<QString, QString> &kvs)
{
    // Scollegandosi la radio risponde ancora agli ultimi comandi: quello che
    // racconta non deve riportare in uso una slice appena lasciata.
    if (!m_wantConnected)
        return;
    if (object == QLatin1String("transmit") || object == QLatin1String("radio")
        || object == QLatin1String("atu") || object == QLatin1String("profile tx"))
        m_controls.applyStatus(object, kvs);
    if (object.startsWith(QLatin1String("slice "))) {
        if (belongsToAnotherStation(kvs))
            return;
        applySliceStatus(object.mid(6).toInt(), kvs);
        return;
    }
    if (object.startsWith(QLatin1String("stream "))) {
        noteStreamStatus(object, kvs);
        return;
    }
    if (object.startsWith(QLatin1String("display pan "))) {
        if (belongsToAnotherStation(kvs))
            return;
        notePanStatus(object.mid(12).trimmed(), kvs);
        return;
    }
    if (object == QLatin1String("transmit")) {
        const auto dax = kvs.constFind(QStringLiteral("dax"));
        if (dax != kvs.constEnd() && m_txDaxBefore < 0 && !m_txDaxEnabled)
            m_txDaxBefore = dax->toInt();
        // Il DAX di trasmissione spento da fuori (il tasto DAX di SmartSDR):
        // si rimette al prossimo PTT, non subito — chi l'ha spento non deve
        // trovarselo riacceso mentre non trasmettiamo.
        if (dax != kvs.constEnd() && m_txDaxEnabled && dax->toInt() == 0) {
            m_txDaxEnabled = false;
            traceNote(QStringLiteral("il DAX di trasmissione e' stato spento da fuori: lo rimetto al prossimo PTT"));
        }
        return;
    }
    if (object == QLatin1String("interlock")) {
        const QString st = kvs.value(QStringLiteral("state"));
        if (st.isEmpty())
            return;
        const bool keyed = st == QLatin1String("TRANSMITTING") || st == QLatin1String("PTT_REQUESTED");
        m_radioTransmitting = keyed;
        if (keyed) {
            m_sawRadioKeyed = true;
            return;
        }
        if (st == QLatin1String("READY") && m_ptt && m_sawRadioKeyed && !m_pttOffPending.load()) {
            // La radio è tornata in ricezione da sé (il suo timeout, o
            // l'operatore in SmartSDR): il nostro PTT non deve restare «su».
            const QString reason = kvs.value(QStringLiteral("reason"));
            traceNote(QStringLiteral("la radio ha chiuso la trasmissione da se' (%1)").arg(reason));
            m_ptt = false;
            m_pttGuard.stop();
            m_txWatchdog.stop();
            m_vita.pacer().endTransmission(0);
            emit pttChanged(false);
            reportError(BackendError::Code::InternalError,
                        reason.isEmpty() ? tr("La radio ha chiuso la trasmissione da sé.")
                                         : tr("La radio ha chiuso la trasmissione da sé (%1).").arg(reason));
        }
        return;
    }
    if (object == QLatin1String("meter")) {
        m_controls.applyMeterDefinitions(kvs);
        // "7.src=SLC 7.num=0 7.nam=LEVEL": il LEVEL di una slice è il suo S-meter.
        for (auto it = kvs.constBegin(); it != kvs.constEnd(); ++it) {
            if (!it.key().endsWith(QLatin1String(".nam")) || it.value() != QLatin1String("LEVEL"))
                continue;
            const QString id = it.key().section(QLatin1Char('.'), 0, 0);
            if (kvs.value(id + QStringLiteral(".src")) != QLatin1String("SLC"))
                continue;
            m_levelMeterBySlice.insert(kvs.value(id + QStringLiteral(".num")).toInt(),
                                       static_cast<quint16>(id.toUInt()));
        }
    }
}

// ── Slice (da Decodium 4.0) ──────────────────────────────────────────────

// Da soli sulla radio (nessuna stazione GUI a cui legarsi) slice e panadapter
// di un'altra stazione non sono nostri: con MultiFlex la radio li racconta a
// tutti, e prenderli vorrebbe dire spostare la frequenza a qualcun altro.
bool FlexBackend::belongsToAnotherStation(const QMap<QString, QString> &kvs) const
{
    if (!m_api.boundTo().isEmpty())
        return false;
    const auto owner = kvs.constFind(QStringLiteral("client_handle"));
    if (owner == kvs.constEnd())
        return false;
    const quint32 handle = parseStreamId(*owner);
    return handle != 0 && m_api.clientHandle() != 0 && handle != m_api.clientHandle();
}

void FlexBackend::armSliceWatch()
{
    m_sliceWatch.disconnect(this);
    // Da soli non c'è nessuno da aspettare: quello che la radio ha da dire
    // (un panadapter che ci ha tenuto da parte dall'ultima volta) arriva
    // subito dopo gli abbonamenti.
    m_sliceWatch.setInterval(m_api.boundTo().isEmpty() ? kOwnReceiverMs : kSliceWatchMs);
    connect(&m_sliceWatch, &QTimer::timeout, this, [this] {
        if (!m_api.boundTo().isEmpty()) {
            watchBoundStation();
            return;
        }
        setUpOwnReceiver();
    });
    m_sliceWatch.start();
}

// Legati a SmartSDR: slice e panadapter sono i suoi, non se ne aprono.
void FlexBackend::watchBoundStation()
{
    if (m_slice.index >= 0)
        return;
    // Nessuna slice attiva o in trasmissione: si prende la prima in uso,
    // se c'è (e se l'operatore non ne ha chiesta una precisa).
    if (m_preferredSlice.isEmpty()) {
        for (auto it = m_knownSlices.constBegin(); it != m_knownSlices.constEnd(); ++it) {
            if (it->value(QStringLiteral("in_use"), QStringLiteral("1")) == QLatin1String("1")) {
                adoptSlice(it.key(), *it);
                applySliceStatus(it.key(), *it);
                return;
            }
        }
    } else if (!m_knownSlices.isEmpty()) {
        setStatusText(tr("La slice %1 non è aperta su %2").arg(m_preferredSlice, displayName()));
    }
    // Senza slice si riceve lo stesso, dal panadapter che c'è.
    if (m_iqStep == IqStep::Idle && !m_knownPans.isEmpty())
        startIq(m_knownPans.firstKey());
    if (m_preferredSlice.isEmpty())
        setStatusText(tr("%1 non ha slice da usare: aprine una in SmartSDR").arg(m_api.boundTo()));
}

// Da soli sulla radio, senza SmartSDR: il ricevitore ce lo si apre. Una radio
// a cui non è collegato nessuno non ha né panadapter né slice. L'ordine è
// quello dei client che lavorano così: prima il panadapter
// (`display panafall create`), che arriva con la sua slice; la slice si chiede
// a parte (`slice create pan=… freq=…`) solo se non è arrivata.
void FlexBackend::setUpOwnReceiver()
{
    if (!m_api.isConnected() || !m_wantConnected)
        return;
    if (!m_udpRegistered) {
        // La porta UDP non è ancora registrata: senza, i campioni non
        // saprebbero dove andare.
        m_sliceWatch.start();
        return;
    }

    // Il panadapter: quello della slice, uno già nostro, o uno nuovo.
    if (m_iqStep == IqStep::Idle) {
        if (hasPan(m_slice.pan)) {
            startIq(m_slice.pan);
        } else if (!m_knownPans.isEmpty()) {
            startIq(m_knownPans.firstKey());
        } else {
            traceNote(QStringLiteral("la radio non ha panadapter nostri: ne apro uno"));
            setStatusText(tr("Apro il ricevitore su %1...").arg(displayName()));
            // La slice che nasce con il panadapter è la nostra.
            m_awaitingOwnSlice = m_slice.index < 0;
            startIq(QString());
        }
    }

    if (m_slice.index >= 0)
        return;
    // Una slice nostra che la radio ha già detto, anche se non è quella attiva.
    for (auto it = m_knownSlices.constBegin(); it != m_knownSlices.constEnd(); ++it) {
        if (it->value(QStringLiteral("in_use"), QStringLiteral("1")) != QLatin1String("1"))
            continue;
        if (!m_preferredSlice.isEmpty()
            && it->value(QStringLiteral("index_letter")).toUpper() != m_preferredSlice)
            continue;
        adoptSlice(it.key(), *it);
        applySliceStatus(it.key(), *it);
        return;
    }
    // Ancora niente: se il panadapter c'è, la slice si chiede; altrimenti si
    // ripassa quando è stato creato.
    if (hasPan(m_pan) && m_iqStep != IqStep::CreatePan)
        createOwnSlice();
    else if (++m_ownReceiverPasses < kOwnReceiverMaxPasses)
        m_sliceWatch.start();
}

bool FlexBackend::hasPan(const QString &pan)
{
    return parseStreamId(pan) != 0;
}

void FlexBackend::createOwnSlice()
{
    if (m_sliceRequested || m_createdSlice >= 0 || !hasPan(m_pan))
        return;
    m_awaitingOwnSlice = true;
    m_sliceRequested = true;
    traceNote(QStringLiteral("nessuna slice sul panadapter %1: ne apro una").arg(m_pan));
    setStatusText(tr("Apro una slice su %1...").arg(displayName()));
    const QString command = QStringLiteral("slice create pan=%1 freq=%2 mode=USB")
                                .arg(m_pan)
                                .arg(static_cast<double>(m_centerHz) / 1e6, 0, 'f', 6);
    m_api.send(command, [this](int code, const QString &body) {
        if (code != 0) {
            m_awaitingOwnSlice = false;
            // Si riceve lo stesso: lo spettro viene dal panadapter. Senza
            // slice non si trasmette, e va detto.
            traceNote(QStringLiteral("la radio rifiuta la slice (0x%1 %2)").arg(code, 0, 16).arg(body));
            setWarning(tr("Il FlexRadio non ha aperto una slice (codice 0x%1): la ricezione funziona, "
                          "ma senza slice non si può trasmettere né leggere la frequenza della radio. "
                          "Il registro %2 riporta il comando e la risposta.")
                           .arg(code, 0, 16)
                           .arg(FlexTrace::instance().path()));
            return;
        }
        bool ok = false;
        const int index = body.trimmed().section(QLatin1Char(' '), 0, 0).toInt(&ok);
        if (ok)
            m_createdSlice = index;
    });
}

bool FlexBackend::adoptable(const QMap<QString, QString> &kvs) const
{
    if (kvs.value(QStringLiteral("in_use"), QStringLiteral("1")) != QLatin1String("1"))
        return false;
    const QString letter = kvs.value(QStringLiteral("index_letter")).toUpper();
    if (!m_preferredSlice.isEmpty())
        return letter == m_preferredSlice;
    // Da sé: la slice attiva di SmartSDR, o quella che trasmette.
    return kvs.value(QStringLiteral("active")) == QLatin1String("1")
        || kvs.value(QStringLiteral("tx")) == QLatin1String("1");
}

void FlexBackend::adoptSlice(int index, const QMap<QString, QString> &kvs)
{
    m_slice = SliceState{};
    m_slice.index = index;
    m_slice.letter = kvs.value(QStringLiteral("index_letter"), QString::number(index)).toUpper();
    m_slice.pan = kvs.value(QStringLiteral("pan"));
    m_sliceWatch.stop();
    if (m_awaitingOwnSlice) {
        m_awaitingOwnSlice = false;
        if (m_createdSlice < 0)
            m_createdSlice = index;
    }
    traceNote(QStringLiteral("uso la slice %1 (indice %2, panadapter %3)")
                  .arg(m_slice.letter).arg(index).arg(m_slice.pan));
    // Da soli sulla radio la slice è l'unica: è anche quella da cui si
    // trasmette. Una slice appena creata non è detto che lo sia già.
    if (m_api.boundTo().isEmpty() && kvs.value(QStringLiteral("tx")) != QLatin1String("1"))
        m_api.send(QStringLiteral("slice set %1 tx=1").arg(index));
    setStatusText(tr("Slice %1 di %2").arg(m_slice.letter, displayName()));
}

void FlexBackend::applySliceStatus(int index, const QMap<QString, QString> &update)
{
    // Lo stato arriva a pezzi: si tiene quello intero di ogni slice.
    QMap<QString, QString> &known = m_knownSlices[index];
    if (&update != &known) {
        for (auto it = update.constBegin(); it != update.constEnd(); ++it)
            known.insert(it.key(), it.value());
    }
    const QMap<QString, QString> kvs = update;
    if (index != m_slice.index && known.value(QStringLiteral("in_use")) == QLatin1String("0")) {
        m_knownSlices.remove(index);
        return;
    }

    if (m_slice.index < 0) {
        const bool own = m_awaitingOwnSlice
            && known.value(QStringLiteral("in_use"), QStringLiteral("1")) == QLatin1String("1");
        if (!own && !adoptable(known))
            return;
        const QMap<QString, QString> all = known;
        adoptSlice(index, all);
        // Alla prima volta valgono tutti i campi già noti, non solo gli ultimi.
        if (&update != &known) {
            applySliceStatus(index, m_knownSlices.value(index));
            return;
        }
    }
    if (index != m_slice.index)
        return;

    if (kvs.value(QStringLiteral("in_use"), QStringLiteral("1")) == QLatin1String("0")) {
        traceNote(QStringLiteral("la slice %1 non c'e' piu'").arg(m_slice.letter));
        m_slice = SliceState{};
        m_knownSlices.remove(index);
        m_controls.setSlice(-1, {});
        setStatusText(tr("La slice in uso è stata chiusa"));
        armSliceWatch();
        return;
    }

    // I controlli del pannello seguono la slice in uso.
    if (m_controls.sliceIndex() != index)
        m_controls.setSlice(index, m_knownSlices.value(index));
    else
        m_controls.applySliceUpdate(kvs);

    const auto freq = kvs.constFind(QStringLiteral("RF_frequency"));
    if (freq != kvs.constEnd()) {
        bool ok = false;
        const double mhz = freq->toDouble(&ok);
        if (ok)
            m_slice.frequencyMhz = mhz;
    }
    const auto mode = kvs.constFind(QStringLiteral("mode"));
    if (mode != kvs.constEnd())
        m_slice.mode = *mode;
    const auto letter = kvs.constFind(QStringLiteral("index_letter"));
    if (letter != kvs.constEnd())
        m_slice.letter = letter->toUpper();
    const auto tx = kvs.constFind(QStringLiteral("tx"));
    if (tx != kvs.constEnd())
        m_slice.transmitSlice = (*tx == QLatin1String("1"));
    const auto active = kvs.constFind(QStringLiteral("active"));
    if (active != kvs.constEnd())
        m_slice.active = (*active == QLatin1String("1"));
    const auto pan = kvs.constFind(QStringLiteral("pan"));
    if (pan != kvs.constEnd() && *pan != m_slice.pan) {
        m_slice.pan = *pan;
        traceNote(QStringLiteral("la slice %1 e' sul panadapter %2").arg(m_slice.letter, m_slice.pan));
    }
    // La ricezione parte dal panadapter della slice, appena se ne sa il nome e
    // la porta UDP è registrata.
    if (m_iqStep == IqStep::Idle && hasPan(m_slice.pan)) {
        startIq(m_slice.pan);
    } else if (m_iqStep == IqStep::Idle && m_api.boundTo().isEmpty() && !m_sliceWatch.isActive()) {
        // Una slice nostra senza panadapter: il ricevitore si apre lo stesso.
        m_ownReceiverPasses = 0;
        m_sliceWatch.start();
    }
}

// ── Flusso IQ ────────────────────────────────────────────────────────────

QString FlexBackend::localAddressFor(const QHostAddress &radio) const
{
    // L'indirizzo con cui *questa* macchina raggiunge la radio, non il primo
    // della lista: su una macchina con due reti dire quello sbagliato fa
    // partire un flusso che non arriva mai.
    if (radio.isLoopback())
        return QHostAddress(QHostAddress::LocalHost).toString();
    for (const QNetworkInterface &interface : QNetworkInterface::allInterfaces()) {
        if (!interface.flags().testFlag(QNetworkInterface::IsUp)
            || interface.flags().testFlag(QNetworkInterface::IsLoopBack)) {
            continue;
        }
        for (const QNetworkAddressEntry &entry : interface.addressEntries()) {
            const QHostAddress address = entry.ip();
            if (address.protocol() != QAbstractSocket::IPv4Protocol)
                continue;
            if (radio.isInSubnet(address, entry.prefixLength()))
                return address.toString();
        }
    }
    return QString();
}

void FlexBackend::startIq(const QString &pan)
{
    // Prima la porta UDP: senza, la radio non saprebbe dove mandare i campioni.
    if (m_iqStep != IqStep::Idle || !m_api.isConnected() || !m_udpRegistered)
        return;
    m_pan = pan;
    m_ownPan = false;
    m_legacyIq = false;
    m_iqStreamId = 0;
    m_vita.setIqStreamId(0);
    m_silenceReported = false;
    m_panDaxIqBefore = pan.isEmpty()
        ? -1
        : m_knownPans.value(pan).value(QStringLiteral("daxiq_channel"), QStringLiteral("-1")).toInt();
    sendIqStep(pan.isEmpty() ? IqStep::CreatePan : IqStep::BindPan);
}

void FlexBackend::sendIqStep(IqStep step)
{
    m_iqStep = step;
    QString command;
    switch (step) {
    case IqStep::CreatePan:
        command = m_legacyIq ? commandCreatePanadapterLegacy(kPanWidth, kPanHeight)
                             : commandCreatePanafall(kPanWidth, kPanHeight);
        break;
    case IqStep::BindPan:
        if (m_legacyIq) {
            // La forma precedente non ha questo passo: il panadapter si
            // nomina quando si sceglie la velocità.
            sendIqStep(IqStep::CreateStream);
            return;
        }
        command = commandSetPanDaxIq(m_pan, m_daxIqChannel);
        break;
    case IqStep::CreateStream:
        if (m_legacyIq) {
            const QString local = localAddressFor(m_radioAddress);
            if (local.isEmpty()) {
                reportError(BackendError::Code::InternalError,
                            tr("Non trovo l'indirizzo di questa macchina sulla rete della "
                               "radio: i campioni non saprebbero dove andare."));
                m_iqStep = IqStep::Idle;
                return;
            }
            command = commandCreateDaxIqStreamLegacy(m_daxIqChannel, local, m_vita.boundPort());
        } else {
            command = commandCreateDaxIqStream(m_daxIqChannel);
        }
        break;
    case IqStep::SetRate:
        command = (m_legacyIq || m_iqStreamId == 0)
            ? commandBindDaxIqLegacy(m_daxIqChannel, m_pan, static_cast<int>(m_sampleRate),
                                     m_api.clientHandle())
            : commandSetDaxIqRate(m_iqStreamId, static_cast<int>(m_sampleRate));
        break;
    case IqStep::Streaming:
    case IqStep::Idle:
        return;
    }
    qCInfo(dsdrHal) << "flex:" << qPrintable(stepName(step)) << "→" << qPrintable(command);
    m_api.send(command, [this, step](int code, const QString &body) { onIqReply(step, code, body); });
}

void FlexBackend::onIqReply(IqStep step, int code, const QString &body)
{
    if (step != m_iqStep)
        return;   // una risposta di una sequenza superata

    if (code != 0) {
        // La forma precedente si prova una volta sola: rifiutate entrambe, il
        // problema non è la forma, ed è meglio dirlo che continuare a provare.
        if (!m_legacyIq) {
            traceNote(QStringLiteral("la radio rifiuta la %1 (0x%2 %3): provo la forma precedente")
                          .arg(stepName(step)).arg(code, 0, 16).arg(body));
            m_legacyIq = true;
            sendIqStep(step);
            return;
        }
        m_iqStep = IqStep::Idle;
        const QString message =
            tr("Il FlexRadio ha rifiutato la %1 con il codice 0x%2. È il passo su cui guardare: la "
               "sequenza che apre il DAX IQ non è ancora stata provata su una radio vera, e il "
               "registro %3 riporta ogni comando e ogni risposta. Trasmissione e controlli restano "
               "disponibili.")
                .arg(stepName(step))
                .arg(code, 0, 16)
                .arg(FlexTrace::instance().path());
        setWarning(message);
        reportError(BackendError::Code::ProtocolError, message);
        return;
    }

    switch (step) {
    case IqStep::CreatePan: {
        const quint32 id = parseStreamId(body);
        if (id == 0) {
            m_iqStep = IqStep::Idle;
            reportError(BackendError::Code::ProtocolError,
                        tr("Il panadapter è stato creato ma la radio non ne ha detto "
                           "l'identificativo: senza, il flusso non si può legare."));
            return;
        }
        m_pan = hexId(id);
        m_ownPan = true;
        traceNote(QStringLiteral("panadapter nostro %1").arg(m_pan));
        sendIqStep(IqStep::BindPan);
        // La slice arriva con il panadapter: se non arriva, la si chiede.
        if (m_api.boundTo().isEmpty() && m_slice.index < 0) {
            m_ownReceiverPasses = 0;
            m_sliceWatch.start();
        }
        break;
    }
    case IqStep::BindPan:
        sendIqStep(IqStep::CreateStream);
        break;
    case IqStep::CreateStream: {
        // L'identificativo è esadecimale anche senza "0x" davanti.
        const quint32 id = parseStreamId(body);
        if (id != 0) {
            m_iqStreamId = id;
            m_vita.setIqStreamId(id);
        }
        traceNote(QStringLiteral("flusso DAX IQ %1 sul canale %2").arg(hexId(id)).arg(m_daxIqChannel));
        sendIqStep(IqStep::SetRate);
        break;
    }
    case IqStep::SetRate:
        m_iqStep = IqStep::Streaming;
        setState(BackendState::Streaming);
        // Da qui si aspettano i pacchetti. Se non arrivano lo si dice: è la
        // differenza fra un backend che tace e uno che si spiega.
        if (m_iqPackets == 0)
            m_silenceTimer.start();
        if (m_ownPan) {
            // Il panadapter è nostro: il centro è quello che il client chiede.
            m_api.send(commandPanCenter(m_pan, m_centerHz));
        } else {
            // Il panadapter è di SmartSDR: il centro è quello dell'operatore,
            // e lo spettro parte da lì invece di spostarglielo.
            bool ok = false;
            const double mhz = m_knownPans.value(m_pan).value(QStringLiteral("center")).toDouble(&ok);
            const qint64 hz = static_cast<qint64>(std::llround(mhz * 1e6));
            if (ok && hz > 0 && hz != m_centerHz) {
                m_centerHz = hz;
                emit centerFrequencyChanged(hz);
            }
        }
        qCInfo(dsdrHal) << "flex: DAX IQ aperto sul panadapter" << m_pan << "a"
                        << m_sampleRate << "S/s, UDP" << m_vita.boundPort();
        break;
    case IqStep::Streaming:
    case IqStep::Idle:
        break;
    }
}

void FlexBackend::checkForSilence()
{
    if (m_iqPackets > 0 || m_iqStep != IqStep::Streaming)
        return;
    m_silenceReported = true;
    // Il messaggio nomina le due cause, perché si risolvono in due modi
    // diversi e chi legge deve sapere da dove cominciare.
    const QString message =
        tr("La sequenza è passata ma non arriva nessun campione IQ sulla porta %1. O il firewall di "
           "questa macchina blocca l'UDP in ingresso, oppure questa versione di firmware vuole una "
           "sequenza diversa per aprire il DAX IQ. Il registro %2 riporta ogni comando e ogni "
           "risposta.")
            .arg(m_vita.boundPort())
            .arg(FlexTrace::instance().path());
    setWarning(message);
    reportError(BackendError::Code::TransportError, message);
}

void FlexBackend::onIqPacket(const VitaPacket &packet)
{
    const std::size_t floats = static_cast<std::size_t>(packet.payloadBytes) / 4;
    if (floats == 0 || floats > m_decoded.size())
        return;
    const std::size_t pairs = decodeIq(packet, m_decoded.data());
    if (pairs == 0)
        return;

    if (m_iqPackets == 0) {
        m_silenceTimer.stop();
        traceNote(QStringLiteral("primo pacchetto IQ: flusso 0x%1, classe 0x%2, %3 coppie")
                      .arg(packet.streamId, 8, 16, QLatin1Char('0'))
                      .arg(packet.classId.packetClass, 4, 16, QLatin1Char('0'))
                      .arg(pairs));
        if (m_silenceReported) {
            m_silenceReported = false;
            setWarning(QString());
        }
        // Il primo flusso arrivato prima della risposta: da qui solo questo.
        if (m_iqStreamId == 0) {
            m_iqStreamId = packet.streamId;
            m_vita.setIqStreamId(packet.streamId);
        }
    }
    ++m_iqPackets;

    // La velocità la dice il pacchetto: il DSP deve calcolare su quella che
    // arriva, non su quella chiesta.
    const double rate = classSampleRate(packet.classId.packetClass);
    if (rate > 0.0 && !qFuzzyCompare(rate, m_sampleRate)) {
        traceNote(QStringLiteral("il DAX IQ arriva a %1 S/s, non a %2").arg(rate).arg(m_sampleRate));
        m_sampleRate = rate;
        emit sampleRateChanged(rate);
    }

    const std::size_t samples = pairs * 2;
    if (m_iqRing->space() < samples)
        m_iqRing->discard(samples - m_iqRing->space());
    m_iqRing->write(m_decoded.data(), samples);
    m_frames += pairs;

    IqFrame frame;
    frame.channel = kInvalidChannel;
    frame.sequence = ++m_sequence;
    frame.centerFrequencyHz = m_centerHz;
    frame.sampleRate = m_sampleRate;
    frame.frameCount = static_cast<quint32>(pairs);
    emit iqFrameReady(frame);
}

void FlexBackend::notePanStatus(const QString &pan, const QMap<QString, QString> &kvs)
{
    if (pan.isEmpty())
        return;
    if (kvs.contains(QStringLiteral("removed"))) {
        m_knownPans.remove(pan);
        if (pan == m_pan) {
            traceNote(QStringLiteral("il panadapter %1 e' stato chiuso").arg(pan));
            m_iqStep = IqStep::Idle;
            m_iqStreamId = 0;
            m_vita.setIqStreamId(0);
            m_pan.clear();
            m_ownPan = false;
            setStatusText(tr("Il panadapter da cui veniva l'IQ è stato chiuso"));
        }
        return;
    }
    QMap<QString, QString> &known = m_knownPans[pan];
    for (auto it = kvs.constBegin(); it != kvs.constEnd(); ++it)
        known.insert(it.key(), it.value());
    if (pan != m_pan)
        return;
    const auto center = kvs.constFind(QStringLiteral("center"));
    if (center != kvs.constEnd()) {
        bool ok = false;
        const double mhz = center->toDouble(&ok);
        const qint64 hz = static_cast<qint64>(std::llround(mhz * 1e6));
        // Spostato da fuori (SmartSDR, l'autopan della slice): il client segue.
        if (ok && hz > 0 && std::llabs(hz - m_centerHz) > 1) {
            m_centerHz = hz;
            emit centerFrequencyChanged(hz);
        }
    }
}

// ── Trasmissione (da Decodium 4.0) ───────────────────────────────────────

void FlexBackend::createDaxTransmitStream()
{
    m_api.send(QStringLiteral("stream create type=dax_tx"), [this](int code, const QString &body) {
        if (code != 0) {
            setWarning(tr("La radio non ha aperto il flusso audio di trasmissione (codice 0x%1): "
                          "la ricezione funziona, la trasmissione no.")
                           .arg(code, 0, 16));
            return;
        }
        // L'identificativo è esadecimale anche senza "0x" davanti: letto in base
        // 10 la radio buttava via tutti i pacchetti di trasmissione.
        const quint32 id = parseStreamId(body);
        if (id != 0) {
            m_txStreamId = id;
            m_vita.setTransmitStreamId(id);
            traceNote(QStringLiteral("flusso DAX di trasmissione %1").arg(hexId(id)));
        }
    });
}

// Il nostro flusso dax_tx diventa quello da cui la radio trasmette. Con più
// programmi DAX sulla stessa stazione lo è uno solo (tx=1): senza questo il
// PTT chiude e la radio manda l'audio di un altro, o niente.
void FlexBackend::claimDaxTransmit()
{
    if (m_txStreamId == 0 || m_txClaimUnsupported || !m_api.isConnected())
        return;
    if (m_foreignTxBefore == 0) {
        for (auto it = m_daxStreams.constBegin(); it != m_daxStreams.constEnd(); ++it) {
            if (it->type == QLatin1String("dax_tx") && it->tx && it.key() != m_txStreamId
                && it->owner != 0 && it->owner != m_api.clientHandle()) {
                m_foreignTxBefore = it.key();
                traceNote(QStringLiteral("la trasmissione DAX era del flusso %1 (client %2): la prendo e la rendo "
                                         "scollegandomi").arg(hexId(it.key()), hexId(it->owner)));
                break;
            }
        }
    }
    m_api.send(QStringLiteral("stream set %1 tx=1").arg(hexId(m_txStreamId)),
               [this](int code, const QString &body) {
                   if (code != 0) {
                       m_txClaimUnsupported = true;
                       traceNote(QStringLiteral("la radio rifiuta \"stream set tx=1\" (0x%1 %2)")
                                     .arg(code, 0, 16).arg(body));
                       return;
                   }
                   m_txClaimed = true;
               });
}

// Un flusso DAX di un altro programma: lo si segnala una volta, se tocca la
// trasmissione o il nostro canale DAX IQ.
void FlexBackend::noteForeignDax(quint32 id)
{
    const DaxStream info = m_daxStreams.value(id);
    const bool sameIq = info.type == QLatin1String("dax_iq") && info.channel == m_daxIqChannel;
    const bool transmit = info.type == QLatin1String("dax_tx");
    if (!sameIq && !transmit)
        return;
    if (transmit && info.tx && m_txClaimed) {
        m_txClaimed = false;
        traceNote(QStringLiteral("il client %1 si e' ripreso la trasmissione DAX (flusso %2): la riprendo al "
                                 "prossimo PTT").arg(hexId(info.owner), hexId(id)));
    }
    if (info.owner == 0 || m_foreignDaxOwners.contains(info.owner))
        return;
    m_foreignDaxOwners.insert(info.owner);
    traceNote(QStringLiteral("un altro programma DAX (client %1) sulla radio: %2")
                  .arg(hexId(info.owner),
                       sameIq ? QStringLiteral("ascolta il canale DAX IQ %1").arg(m_daxIqChannel)
                              : QStringLiteral("ha un flusso di trasmissione DAX%1")
                                    .arg(info.tx ? QStringLiteral(" attivo") : QString())));
    if (m_warning.isEmpty())
        setWarning(tr("Un altro programma DAX (client %1, probabilmente SmartSDR DAX) è collegato a "
                      "questa radio. DECODIUM SDR non ne ha bisogno: se ricezione o trasmissione "
                      "fanno cose strane, chiudilo.")
                       .arg(hexId(info.owner)));
}

void FlexBackend::noteStreamStatus(const QString &object, const QMap<QString, QString> &kvs)
{
    // "stream 0x2000000 type=dax_tx ...": la risposta al comando dice la
    // stessa cosa ma può arrivare dopo.
    const quint32 id = parseStreamId(object.mid(7));
    if (id == 0)
        return;
    if (kvs.contains(QStringLiteral("removed"))) {
        m_daxStreams.remove(id);
        if (id == m_foreignTxBefore)
            m_foreignTxBefore = 0;
        if (id == m_iqStreamId) {
            m_iqStreamId = 0;
            m_vita.setIqStreamId(0);
            if (m_iqStep == IqStep::Streaming) {
                m_iqStep = IqStep::Idle;
                setStatusText(tr("La radio ha chiuso il flusso DAX IQ"));
            }
        }
        if (id == m_txStreamId) {
            m_txStreamId = 0;
            m_vita.setTransmitStreamId(0);
        }
        return;
    }
    // Lo stato arriva anche a pezzi: si tiene quello intero di ogni flusso.
    const QString type = kvs.value(QStringLiteral("type"));
    if (!type.isEmpty() && type != QLatin1String("dax_rx") && type != QLatin1String("dax_tx")
        && type != QLatin1String("dax_iq"))
        return;
    if (type.isEmpty() && !m_daxStreams.contains(id))
        return;
    DaxStream &info = m_daxStreams[id];
    if (!type.isEmpty())
        info.type = type;
    if (kvs.contains(QStringLiteral("client_handle")))
        info.owner = parseStreamId(kvs.value(QStringLiteral("client_handle")));
    if (kvs.contains(QStringLiteral("dax_channel")))
        info.channel = kvs.value(QStringLiteral("dax_channel")).toInt();
    if (kvs.contains(QStringLiteral("daxiq_channel")))
        info.channel = kvs.value(QStringLiteral("daxiq_channel")).toInt();
    if (kvs.contains(QStringLiteral("tx")))
        info.tx = kvs.value(QStringLiteral("tx")) == QLatin1String("1");
    // Senza proprietario dichiarato si considera nostro.
    const bool ours = info.owner == 0 || info.owner == m_api.clientHandle();

    if (info.type == QLatin1String("dax_iq")) {
        if (!ours) {
            noteForeignDax(id);
            return;
        }
        if (info.channel == m_daxIqChannel && m_iqStreamId != id && m_iqStep != IqStep::Idle) {
            m_iqStreamId = id;
            m_vita.setIqStreamId(id);
        }
        const auto rate = kvs.constFind(QStringLiteral("daxiq_rate"));
        if (rate != kvs.constEnd() && id == m_iqStreamId) {
            const double actual = rate->toDouble();
            if (actual > 0.0 && !qFuzzyCompare(actual, m_sampleRate)) {
                // La radio dice a che velocità manda davvero: il DSP deve
                // calcolare su quella, non su quella chiesta.
                traceNote(QStringLiteral("il DAX IQ esce a %1 S/s, non a %2").arg(actual).arg(m_sampleRate));
                m_sampleRate = actual;
                emit sampleRateChanged(actual);
            }
        }
    } else if (info.type == QLatin1String("dax_tx")) {
        if (!ours) {
            noteForeignDax(id);
            return;
        }
        if (m_txStreamId != id) {
            m_txStreamId = id;
            m_vita.setTransmitStreamId(id);
        }
        if (kvs.contains(QStringLiteral("tx")) && info.tx != m_txClaimed) {
            m_txClaimed = info.tx;
            traceNote(info.tx ? QStringLiteral("il nostro flusso DAX di trasmissione e' quello attivo")
                              : QStringLiteral("il nostro flusso DAX di trasmissione non e' quello attivo"));
        }
    } else if (!ours) {
        noteForeignDax(id);
    }
}

void FlexBackend::setPtt(bool transmit)
{
    if (transmit) {
        if (!m_api.isConnected()) {
            reportError(BackendError::Code::TransportError,
                        tr("Non si trasmette senza canale di comando."));
            return;
        }
        if (m_txStreamId == 0) {
            // Mandare in aria una portante muta è peggio che non trasmettere.
            reportError(BackendError::Code::Unsupported,
                        tr("Il flusso audio di trasmissione non è stato aperto: "
                           "la radio andrebbe in aria senza voce."));
            return;
        }
        if (m_slice.index < 0) {
            reportError(BackendError::Code::Unsupported,
                        tr("Nessuna slice su cui trasmettere: aprine una in SmartSDR."));
            return;
        }
        if (m_ptt)
            return;
        m_ptt = true;
        keyUp();
        qCInfo(dsdrHal) << "flex: PTT ON";
        emit pttChanged(true);
        return;
    }

    if (!m_ptt)
        return;
    traceNote(QStringLiteral("DECODIUM SDR rilascia il PTT"));
    m_ptt = false;
    m_pttGuard.stop();
    m_txWatchdog.stop();
    // Fine trasmissione: esce al più quello che sta nei prossimi 60 ms, poi il
    // PTT si rilascia quando la coda è vuota.
    m_vita.pacer().endTransmission(60);
    if (m_vita.pacer().idle()) {
        sendPttOff();
    } else {
        m_pttOffPending = true;
        m_pttOffGuard.start();
    }
    qCInfo(dsdrHal) << "flex: PTT OFF";
    emit pttChanged(false);
}

void FlexBackend::keyUp()
{
    traceNote(QStringLiteral("DECODIUM SDR chiede il PTT"));
    m_pttOffPending = false;
    m_pttOffGuard.stop();
    m_sawRadioKeyed = false;
    // La radio prende l'audio dalla slice che trasmette: se quella che usiamo
    // non lo è, il PTT chiude e la voce resta altrove.
    if (!m_slice.transmitSlice) {
        traceNote(QStringLiteral("la slice %1 non e' quella di trasmissione: gliela do").arg(m_slice.letter));
        m_api.send(QStringLiteral("slice set %1 tx=1").arg(m_slice.index));
        m_slice.transmitSlice = true;
    }
    // L'audio di trasmissione viene da noi, non dal microfono: solo da adesso,
    // e rimesso com'era alla chiusura.
    if (!m_txDaxEnabled) {
        m_api.send(QStringLiteral("transmit set dax=1"));
        m_txDaxEnabled = true;
    }
    // Un altro programma DAX può essersi ripreso la trasmissione.
    if (!m_txClaimed)
        claimDaxTransmit();
    m_vita.pacer().setGain(static_cast<float>(m_daxTxGain) / 100.0f);
    m_vita.pacer().beginTransmission();
    m_api.send(QStringLiteral("xmit 1"));
    m_pttOnMs = m_clock.elapsed();
    m_pttGuard.start();
    m_txWatchdog.start();
}

void FlexBackend::sendPttOff()
{
    m_pttOffPending = false;
    m_pttOffGuard.stop();
    // Com'è andata: il registro dice se il flusso verso la radio aveva buchi
    // o era in ritardo, e a che livello è partita la voce.
    const FlexTxPacer &pacer = m_vita.pacer();
    traceNote(QStringLiteral("trasmissione: %1 pacchetti, picco %2 del fondo scala, intervallo massimo fra "
                             "due pacchetti %3 ms, pause oltre 15 ms %4, buchi riempiti %5, guadagno DAX TX %6")
                  .arg(pacer.txStatSent())
                  .arg(static_cast<double>(pacer.txPeak()), 0, 'f', 3)
                  .arg(static_cast<double>(pacer.txMaxGapNs()) / 1.0e6, 0, 'f', 1)
                  .arg(pacer.txGapsOver15())
                  .arg(pacer.underruns())
                  .arg(m_daxTxGain));
    if (m_api.isConnected())
        m_api.send(QStringLiteral("xmit 0"));
}

// La guardia del PTT: il PTT è su, ma da un po' dal motore TX non arriva voce.
// Una trasmissione rimasta «su» per un difetto lascerebbe la radio a
// trasmettere aria: il FlexRadio non ha un tempo massimo di suo.
void FlexBackend::checkPttGuard()
{
    if (!m_ptt || !m_api.isConnected()) {
        m_pttGuard.stop();
        return;
    }
    const quint64 lastAudio = m_vita.pacer().lastAudioNs();
    const quint64 pttOnNs = nowNs() - static_cast<quint64>(m_clock.elapsed() - m_pttOnMs) * 1'000'000ull;
    const quint64 since = std::max(lastAudio, pttOnNs);
    const quint64 now = nowNs();
    if (now < since + static_cast<quint64>(m_guardNoAudioMs) * 1'000'000ull)
        return;
    const qulonglong quietMs = (now - since) / 1'000'000ull;
    traceNote(QStringLiteral("PTT su da %1 ms senza voce dal motore: lo rilascio io").arg(quietMs));
    setPtt(false);
    reportError(BackendError::Code::InternalError,
                tr("PTT rilasciato: da %1 secondi non arrivava voce da trasmettere.")
                    .arg(quietMs / 1000));
}

void FlexBackend::onTransmitWatchdog()
{
    if (!m_ptt)
        return;
    // Due minuti in aria senza che nessuno abbia chiuso: si chiude qui. È
    // quello che succede quando il programma si impianta, e una portante
    // lasciata in frequenza non se ne va da sola.
    qCWarning(dsdrHal) << "flex: trasmissione chiusa dal guinzaglio dopo"
                       << kTransmitWatchdogSeconds << "secondi";
    setPtt(false);
    reportError(BackendError::Code::InternalError,
                tr("Trasmissione chiusa d'ufficio dopo %1 secondi: nessuno l'aveva "
                   "chiusa.").arg(kTransmitWatchdogSeconds));
}

void FlexBackend::publishTxMeters()
{
    if (!m_ptt && !m_radioTransmitting)
        return;
    const qint64 now = m_clock.elapsed();
    if (m_lastMeterPublishMs >= 0 && now - m_lastMeterPublishMs < 100)
        return;
    m_lastMeterPublishMs = now;
    const QVariantMap meters = m_controls.meters();
    MeterFrame frame;
    frame.powerWatt = static_cast<float>(meters.value(QStringLiteral("fwdW"), 0.0).toDouble());
    frame.swr = static_cast<float>(std::max(1.0, meters.value(QStringLiteral("swr"), 1.0).toDouble()));
    frame.timestampNs = nowNs();
    emit meterUpdate(frame);
}

// ── Comandi dal seam ─────────────────────────────────────────────────────

void FlexBackend::setCenterFrequency(qint64 hz)
{
    if (m_centerHz == hz)
        return;
    m_centerHz = hz;
    if (m_api.isConnected() && !m_pan.isEmpty() && m_iqStep == IqStep::Streaming)
        m_api.send(commandPanCenter(m_pan, hz));
    emit centerFrequencyChanged(hz);
}

void FlexBackend::setSampleRate(double rate)
{
    // Solo una delle velocità dichiarate: chiederne una fuori elenco fa
    // nascere il flusso a 48 kS/s senza che nessuno lo dica.
    const auto *found = std::find(std::begin(kSampleRates), std::end(kSampleRates), rate);
    if (found == std::end(kSampleRates) || qFuzzyCompare(m_sampleRate, rate))
        return;
    m_sampleRate = rate;
    if (m_api.isConnected() && m_iqStep == IqStep::Streaming) {
        m_api.send((m_legacyIq || m_iqStreamId == 0)
                       ? commandBindDaxIqLegacy(m_daxIqChannel, m_pan, static_cast<int>(rate),
                                                m_api.clientHandle())
                       : commandSetDaxIqRate(m_iqStreamId, static_cast<int>(rate)));
    }
    emit sampleRateChanged(rate);
}

ChannelId FlexBackend::createRxChannel(const RxChannelConfig &config)
{
    const ChannelId id = m_nextChannelId++;
    m_channels.insert(id, config);
    return id;
}

void FlexBackend::destroyRxChannel(ChannelId channel)
{
    m_channels.remove(channel);
}

QList<ChannelId> FlexBackend::channels() const
{
    return m_channels.keys();
}

void FlexBackend::setFrequency(ChannelId channel, qint64 hz)
{
    auto it = m_channels.find(channel);
    if (it != m_channels.end())
        it->frequencyHz = hz;
}

void FlexBackend::setDemod(ChannelId channel, DemodMode mode)
{
    auto it = m_channels.find(channel);
    if (it != m_channels.end())
        it->mode = mode;
}

void FlexBackend::setFilter(ChannelId channel, int lowHz, int highHz)
{
    auto it = m_channels.find(channel);
    if (it == m_channels.end())
        return;
    it->filterLowHz = lowHz;
    it->filterHighHz = highHz;
}

PanId FlexBackend::createPanadapter(const PanConfig &config)
{
    const PanId id = m_nextPanId++;
    m_panadapters.insert(id, config);
    return id;
}

void FlexBackend::destroyPanadapter(PanId pan)
{
    m_panadapters.remove(pan);
}

void FlexBackend::setTxFrequency(qint64 hz)
{
    // Su un Flex la frequenza di trasmissione è quella della slice che
    // trasmette, cioè quella in uso: la si sintonizza, come fa Decodium 4.0.
    // Con `autopan=1`: senza, una frequenza fuori dal panadapter stacca la
    // slice (prova su una FLEX-8600, cambio banda da 20 a 80 m) e la radio
    // smette di dire la frequenza.
    if (hz <= 0 || m_txFrequencyHz == hz)
        return;
    m_txFrequencyHz = hz;
    if (!m_api.isConnected() || m_slice.index < 0)
        return;
    const double mhz = static_cast<double>(hz) / 1.0e6;
    if (std::abs(mhz - m_slice.frequencyMhz) < 1e-6)
        return;
    const int slice = m_slice.index;
    m_api.send(QStringLiteral("slice tune %1 %2 autopan=1").arg(slice).arg(mhz, 0, 'f', 6),
               [mhz](int code, const QString &) {
                   if (code != 0)
                       traceNote(QStringLiteral("la radio ha rifiutato la sintonia a %1 MHz (codice 0x%2)")
                                     .arg(mhz, 0, 'f', 6).arg(code, 0, 16));
               });
    // La radio può non riportare la frequenza (slice staccata): quella chiesta
    // vale subito, lo stato della radio la correggerà se serve.
    m_slice.frequencyMhz = mhz;
}

SampleRing *FlexBackend::txStream()
{
    return m_txRing.get();
}

SampleRing *FlexBackend::iqStream(ChannelId channel) const
{
    Q_UNUSED(channel)
    return m_iqRing.get();
}

SampleRing *FlexBackend::audioStream(ChannelId channel) const
{
    Q_UNUSED(channel)
    return nullptr;   // l'audio lo demoduliamo noi dall'IQ
}

SampleRing *FlexBackend::spectrumStream(PanId pan) const
{
    Q_UNUSED(pan)
    return nullptr;   // lo spettro lo calcola il client
}

// ── Valvola di sfogo: il pannello FlexDevicePanel ────────────────────────

QVariant FlexBackend::nativeCommand(const QString &command, const QVariantMap &args)
{
    if (command == QLatin1String("flex.status")) {
        QVariantMap status;
        status.insert(QStringLiteral("connected"), m_api.isConnected());
        status.insert(QStringLiteral("status"), m_statusText);
        status.insert(QStringLiteral("warning"), m_warning);
        status.insert(QStringLiteral("radioVersion"), m_api.radioVersion());
        status.insert(QStringLiteral("boundStation"), m_api.boundTo());
        status.insert(QStringLiteral("role"), m_api.boundTo().isEmpty() ? QStringLiteral("gui")
                                                                        : QStringLiteral("bound"));
        status.insert(QStringLiteral("slice"), m_slice.letter);
        status.insert(QStringLiteral("sliceFrequencyMhz"), m_slice.frequencyMhz);
        status.insert(QStringLiteral("sliceMode"), m_slice.mode);
        status.insert(QStringLiteral("preferredSlice"), m_preferredSlice);
        status.insert(QStringLiteral("passo"), m_iqStep == IqStep::Streaming && m_iqPackets > 0
                                                   ? tr("in ricezione")
                                                   : stepName(m_iqStep));
        status.insert(QStringLiteral("panadapter"), m_pan);
        status.insert(QStringLiteral("formaPrecedente"), m_legacyIq);
        status.insert(QStringLiteral("daxIqChannel"), m_daxIqChannel);
        status.insert(QStringLiteral("flussoIq"), m_iqStreamId ? hexId(m_iqStreamId) : QString());
        status.insert(QStringLiteral("flussoTx"), m_txStreamId ? hexId(m_txStreamId) : QString());
        status.insert(QStringLiteral("pacchetti"), QVariant::fromValue(m_iqPackets));
        status.insert(QStringLiteral("campioni"), QVariant::fromValue(m_frames));
        status.insert(QStringLiteral("persi"), QVariant::fromValue(m_vita.packetsLost()));
        status.insert(QStringLiteral("illeggibili"), QVariant::fromValue(m_vita.packetsUnreadable()));
        status.insert(QStringLiteral("portaUdp"), m_vita.boundPort());
        status.insert(QStringLiteral("silenzio"), m_silenceReported);
        status.insert(QStringLiteral("pacchettiTx"), QVariant::fromValue(m_vita.packetsSent()));
        status.insert(QStringLiteral("buchiTx"), QVariant::fromValue(m_vita.pacer().underruns()));
        status.insert(QStringLiteral("trasmissionePresa"), m_txClaimed);
        status.insert(QStringLiteral("inAria"), m_ptt);
        status.insert(QStringLiteral("radioInTrasmissione"), m_radioTransmitting);
        status.insert(QStringLiteral("daxTxGain"), m_daxTxGain);
        status.insert(QStringLiteral("frequenzaTxRichiesta"), QVariant::fromValue(m_txFrequencyHz));
        status.insert(QStringLiteral("registro"), FlexTrace::instance().path());
        return status;
    }

    // Una via per provare a mano un comando su una radio vera: è così che si
    // chiude la parte di sequenza che non abbiamo potuto verificare.
    if (command == QLatin1String("flex.send")) {
        const QString line = args.value(QStringLiteral("command")).toString().trimmed();
        if (line.isEmpty() || !m_api.isConnected())
            return false;
        qCInfo(dsdrHal) << "flex: comando a mano →" << qPrintable(line);
        traceNote(QStringLiteral("comando a mano: %1").arg(line));
        return QVariant::fromValue(m_api.send(line, [](int code, const QString &body) {
            traceNote(QStringLiteral("risposta al comando a mano: 0x%1 %2").arg(code, 0, 16).arg(body));
        }));
    }

    if (command == QLatin1String("flex.setDaxChannel")) {
        m_daxIqChannel = std::clamp(args.value(QStringLiteral("channel"), 1).toInt(), 1, 4);
        QSettings().setValue(settingsKey("daxIqChannel"), m_daxIqChannel);
        return m_daxIqChannel;
    }

    if (command == QLatin1String("flex.setPreferredSlice")) {
        m_preferredSlice = args.value(QStringLiteral("letter")).toString().trimmed().toUpper();
        QSettings().setValue(settingsKey("slice"), m_preferredSlice);
        return m_preferredSlice;
    }

    if (command == QLatin1String("flex.setDaxTxGain")) {
        m_daxTxGain = std::clamp(args.value(QStringLiteral("gain"), 50).toInt(), 0, 100);
        m_vita.pacer().setGain(static_cast<float>(m_daxTxGain) / 100.0f);
        QSettings().setValue(settingsKey("daxTxGain"), m_daxTxGain);
        return m_daxTxGain;
    }

    // ── I controlli della radio ─────────────────────────────────────────
    if (command == QLatin1String("flex.controls")) {
        QVariantMap state;
        state.insert(QStringLiteral("available"), m_controls.available());
        state.insert(QStringLiteral("slice"), m_controls.slice());
        state.insert(QStringLiteral("transmit"), m_controls.transmit());
        state.insert(QStringLiteral("radio"), m_controls.radio());
        state.insert(QStringLiteral("atu"), m_controls.atu());
        state.insert(QStringLiteral("txProfiles"), m_controls.txProfiles());
        state.insert(QStringLiteral("txProfile"), m_controls.txProfile());
        state.insert(QStringLiteral("meters"), m_controls.meters());
        state.insert(QStringLiteral("lastError"), m_controls.lastError());
        return state;
    }
    if (command == QLatin1String("flex.controls.setSliceOption"))
        return m_controls.setSliceOption(args.value(QStringLiteral("key")).toString(),
                                         args.value(QStringLiteral("value")));
    if (command == QLatin1String("flex.controls.setSliceFilter"))
        return m_controls.setSliceFilter(args.value(QStringLiteral("low")).toInt(),
                                         args.value(QStringLiteral("high")).toInt());
    if (command == QLatin1String("flex.controls.setTransmitOption"))
        return m_controls.setTransmitOption(args.value(QStringLiteral("key")).toString(),
                                            args.value(QStringLiteral("value")));
    if (command == QLatin1String("flex.controls.setMixer"))
        return m_controls.setMixer(args.value(QStringLiteral("output")).toString(),
                                   args.value(QStringLiteral("what")).toString(),
                                   args.value(QStringLiteral("value")).toInt());
    if (command == QLatin1String("flex.controls.atuStart")) {
        m_controls.atuStart();
        return true;
    }
    if (command == QLatin1String("flex.controls.atuBypass")) {
        m_controls.atuBypass();
        return true;
    }
    if (command == QLatin1String("flex.controls.loadTxProfile"))
        return m_controls.loadTxProfile(args.value(QStringLiteral("name")).toString());
    if (command == QLatin1String("flex.controls.clearError")) {
        m_controls.clearError();
        return true;
    }

    // ── Il Tuner Genius XL ──────────────────────────────────────────────
    if (command == QLatin1String("flex.tuner")) {
        QVariantMap tuner;
        tuner.insert(QStringLiteral("connected"), m_tuner.connected());
        tuner.insert(QStringLiteral("searching"), m_tuner.searching());
        tuner.insert(QStringLiteral("address"), m_tuner.address());
        tuner.insert(QStringLiteral("lastAddress"), m_tuner.lastAddress());
        tuner.insert(QStringLiteral("nickname"), m_tuner.nickname());
        tuner.insert(QStringLiteral("version"), m_tuner.version());
        tuner.insert(QStringLiteral("serial"), m_tuner.serial());
        tuner.insert(QStringLiteral("operate"), m_tuner.operate());
        tuner.insert(QStringLiteral("bypass"), m_tuner.bypass());
        tuner.insert(QStringLiteral("tuning"), m_tuner.tuning());
        tuner.insert(QStringLiteral("ptt"), m_tuner.ptt());
        tuner.insert(QStringLiteral("forwardWatts"), m_tuner.forwardWatts());
        tuner.insert(QStringLiteral("peakWatts"), m_tuner.peakWatts());
        tuner.insert(QStringLiteral("swr"), m_tuner.swr());
        tuner.insert(QStringLiteral("swrValid"), m_tuner.swrValid());
        tuner.insert(QStringLiteral("relayC1"), m_tuner.relayC1());
        tuner.insert(QStringLiteral("relayL"), m_tuner.relayL());
        tuner.insert(QStringLiteral("relayC2"), m_tuner.relayC2());
        tuner.insert(QStringLiteral("activeChannel"), m_tuner.activeChannel());
        tuner.insert(QStringLiteral("message"), m_tuner.message());
        tuner.insert(QStringLiteral("error"), m_tuner.error());
        tuner.insert(QStringLiteral("devices"), m_tuner.devices());
        return tuner;
    }
    if (command == QLatin1String("flex.tuner.connect")) {
        m_tuner.connectToAddress(args.value(QStringLiteral("address")).toString());
        return true;
    }
    if (command == QLatin1String("flex.tuner.disconnect")) {
        m_tuner.disconnectFromTuner();
        return true;
    }
    if (command == QLatin1String("flex.tuner.setOperate")) {
        m_tuner.setOperate(args.value(QStringLiteral("on")).toBool());
        return true;
    }
    if (command == QLatin1String("flex.tuner.setBypass")) {
        m_tuner.setBypass(args.value(QStringLiteral("on")).toBool());
        return true;
    }
    if (command == QLatin1String("flex.tuner.autotune")) {
        m_tuner.autotune();
        return true;
    }
    if (command == QLatin1String("flex.tuner.clearError")) {
        m_tuner.clearError();
        return true;
    }

    return {};
}

} // namespace dsdr::hal::flex
