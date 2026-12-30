// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/SessionManager.h"

#include "audio/AudioRouter.h"
#include "audio/NetworkAudioSink.h"
#include "core/DspEngine.h"
#include "core/AprsReceiver.h"
#include "core/AisReceiver.h"
#include "core/TxEngine.h"
#include "core/BandConditions.h"
#include "core/TxProfiles.h"
#include "plugins/PluginBridge.h"
#include "hal/RadioScout.h"
#ifdef DSDR_BACKEND_FLEX_PROBE
#endif
#include "audio/MicSource.h"
#include "core/SpectrumFeed.h"
#include "dsp/neural/ModelStore.h"
#include "dsp/neural/NeuralNrStage.h"
#include "dsp/neural/RnnoiseEngine.h"
#include "hal/BackendRegistry.h"
#include "hal/IRadioBackend.h"

#include <QAudioDevice>
#include <QLoggingCategory>
#include <QMetaEnum>
#include <QCoreApplication>
#include <QDir>
#include <QHostAddress>
#include <QStandardPaths>
#include <QThread>
#include <QTcpSocket>

#include <algorithm>
#include <cmath>
#include <utility>

Q_LOGGING_CATEGORY(dsdrCore, "dsdr.core")

namespace dsdr::core {

namespace {
/// Durata massima di una trasmissione di prova. Dieci secondi bastano a
/// qualunque accordatore automatico e a leggere un rosmetro; oltre, si sta
/// solo scaldando il finale e occupando la frequenza.
constexpr double kTuneSeconds = 10.0;

/// L'audio verso l'AudioRouter è stereo interlacciato. Lo stadio neurale ne
/// tratta i canali separatamente, uno per motore.
constexpr int kAudioChannelCount = 2;
} // namespace

namespace {

/// Larghezza di filtro predefinita per modo: sono i valori che un operatore si
/// aspetta di trovare già impostati aprendo la radio.
struct DefaultFilter
{
    int low;
    int high;
};

DefaultFilter defaultFilterFor(DemodMode mode)
{
    switch (mode) {
    case DemodMode::Cw:
    case DemodMode::Cwr:  return {-250, 250};
    case DemodMode::Am:
    case DemodMode::Sam:  return {-4000, 4000};
    case DemodMode::Dsb:  return {-2300, 2300};
    case DemodMode::Fm:   return {-90000, 90000};
    case DemodMode::Nfm:  return {-6000, 6000};
    case DemodMode::DigU:
    case DemodMode::DigL: return {200, 3000};
    case DemodMode::Iq:   return {-6000, 6000};
    default:              return {300, 2700};
    }
}

QString rigctlModeName(DemodMode mode)
{
    switch (mode) {
    case DemodMode::Fm:   return QStringLiteral("WFM");
    case DemodMode::Nfm:  return QStringLiteral("NFM");
    case DemodMode::Sam:  return QStringLiteral("SAM");
    case DemodMode::Am:   return QStringLiteral("AM");
    case DemodMode::Dsb:  return QStringLiteral("DSB");
    case DemodMode::Cw:
    case DemodMode::Cwr:  return QStringLiteral("CW");
    case DemodMode::Usb:  return QStringLiteral("USB");
    case DemodMode::Lsb:  return QStringLiteral("LSB");
    case DemodMode::DigU: return QStringLiteral("DIGU");
    case DemodMode::DigL: return QStringLiteral("DIGL");
    case DemodMode::Iq:   return QStringLiteral("IQ");
    }
    return QStringLiteral("USB");
}

std::vector<qint64> parseRdsAfFrequencies(const QString &values)
{
    std::vector<qint64> result;
    for (const QString &value : values.split(QStringLiteral(","), Qt::SkipEmptyParts)) {
        const QString number = value.trimmed().section(QLatin1Char(' '), 0, 0);
        bool ok = false;
        const double frequencyMHz = number.toDouble(&ok);
        if (!ok || frequencyMHz < 50.0 || frequencyMHz > 2000.0)
            continue;
        const qint64 frequencyHz = qRound64(frequencyMHz * 1'000'000.0);
        if (std::find(result.begin(), result.end(), frequencyHz) == result.end())
            result.push_back(frequencyHz);
    }
    return result;
}

bool demodModeFromRigctl(const QString &value, DemodMode &mode)
{
    const QString upper = value.trimmed().toUpper();
    if (upper == QStringLiteral("WFM") || upper == QStringLiteral("FM"))
        mode = DemodMode::Fm;
    else if (upper == QStringLiteral("NFM"))
        mode = DemodMode::Nfm;
    else if (upper == QStringLiteral("SAM"))
        mode = DemodMode::Sam;
    else if (upper == QStringLiteral("AM"))
        mode = DemodMode::Am;
    else if (upper == QStringLiteral("DSB"))
        mode = DemodMode::Dsb;
    else if (upper == QStringLiteral("CW"))
        mode = DemodMode::Cw;
    else if (upper == QStringLiteral("LSB"))
        mode = DemodMode::Lsb;
    else if (upper == QStringLiteral("DIGL"))
        mode = DemodMode::DigL;
    else if (upper == QStringLiteral("DIGU"))
        mode = DemodMode::DigU;
    else if (upper == QStringLiteral("IQ") || upper == QStringLiteral("RAW"))
        mode = DemodMode::Iq;
    else if (upper == QStringLiteral("USB"))
        mode = DemodMode::Usb;
    else
        return false;
    return true;
}

} // namespace

SessionManager::SessionManager(QObject *parent, std::unique_ptr<AisReceiver> injectedAis,
                               std::unique_ptr<PocsagReceiver> injectedPocsag,
                               std::unique_ptr<AcarsReceiver> injectedAcars,
                               std::unique_ptr<VorAsyncReceiver> injectedVor,
                               std::unique_ptr<SelcalReceiver> injectedSelcal,
                               std::unique_ptr<DscReceiver> injectedDsc,
                               std::unique_ptr<NavtexReceiver> injectedNavtex,
                               std::unique_ptr<AdsbReceiver> injectedAdsb,
                               std::unique_ptr<AprsReceiver> injectedAprs)
    : QObject(parent)
    , m_audio(new audio::AudioRouter(this))
    , m_scanTimer(this)
    , m_scheduler(this)
    , m_iqModules(this)
    , m_rigctlServer(this)
    , m_tciServer(static_cast<TciRadio *>(this))
{
    hal::registerBuiltinBackends();
    qRegisterMetaType<dsp::ChannelSettings>("dsdr::dsp::ChannelSettings");
    qRegisterMetaType<ChannelId>("dsdr::ChannelId");

    // Il DSP vive su un thread proprio per tutta la durata della sessione:
    // crearlo e distruggerlo a ogni connessione moltiplicherebbe le occasioni
    // di sbagliare la sincronizzazione.
    auto adsbReceiver = injectedAdsb ? std::move(injectedAdsb) : std::make_unique<AdsbReceiver>();
    auto aprsReceiver = injectedAprs ? std::move(injectedAprs) : std::make_unique<AprsReceiver>();
    m_engine = new DspEngine(nullptr, {}, adsbReceiver.get(), aprsReceiver.get());
    m_adsb = new AdsbController(m_engine->adsbReceiver(), this);
    auto aisReceiver = injectedAis ? std::move(injectedAis) : std::make_unique<AisReceiver>();
    m_aisReceiver = aisReceiver.get();
    DecoderShutdown::Resources aisResources;
    aisResources.push_back(DecoderShutdown::own(std::move(aprsReceiver)));
    aisResources.push_back(DecoderShutdown::own(std::move(adsbReceiver)));
    aisResources.push_back(DecoderShutdown::own(std::move(aisReceiver)));
    auto pocsagReceiver = injectedPocsag ? std::move(injectedPocsag) : std::make_unique<PocsagReceiver>();
    m_pocsagReceiver = pocsagReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(pocsagReceiver)));
    auto acarsReceiver = injectedAcars ? std::move(injectedAcars) : std::make_unique<AcarsReceiver>();
    m_acarsReceiver = acarsReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(acarsReceiver)));
    auto vorReceiver=injectedVor ? std::move(injectedVor) : std::make_unique<VorAsyncReceiver>();
    m_vorReceiver=vorReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(vorReceiver)));
    auto selcalReceiver=injectedSelcal ? std::move(injectedSelcal) : std::make_unique<SelcalReceiver>();
    m_selcalReceiver=selcalReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(selcalReceiver)));
    auto dscReceiver=injectedDsc ? std::move(injectedDsc) : std::make_unique<DscReceiver>();
    m_dscReceiver=dscReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(dscReceiver)));
    auto navtexReceiver=injectedNavtex ? std::move(injectedNavtex) : std::make_unique<NavtexReceiver>();
    m_navtexReceiver=navtexReceiver.get();
    aisResources.push_back(DecoderShutdown::own(std::move(navtexReceiver)));
    m_aisShutdown = std::make_unique<DecoderShutdown>(std::move(aisResources));
    m_aisReceiver->start();
    m_engine->attachAisReceiver(m_aisReceiver);
    m_ais = new AisController(m_aisReceiver, this);
    m_pocsagReceiver->startManaged();
    m_engine->attachPocsagReceiver(m_pocsagReceiver);
    m_pocsag = new PocsagController(m_pocsagReceiver, this);
    m_acarsReceiver->start();
    m_engine->attachAcarsReceiver(m_acarsReceiver);
    m_acars = new AcarsController(m_acarsReceiver, this);
    m_vorReceiver->configure(VorAsyncReceiver::Input::FilteredIq,48000);
    m_vorReceiver->start();
    m_engine->attachVorReceiver(m_vorReceiver);
    m_vor=new VorController(m_vorReceiver,this);
    m_selcalReceiver->start(); m_engine->attachSelcalReceiver(m_selcalReceiver);
    m_selcal=new SelcalController(m_selcalReceiver,this);
    m_dscReceiver->start(); m_engine->attachDscReceiver(m_dscReceiver);
    m_dsc=new DscController(m_dscReceiver,this);
    m_navtexReceiver->start(); m_engine->attachNavtexReceiver(m_navtexReceiver);
    m_navtex=new NavtexController(m_navtexReceiver,this);
    const auto refreshVorSource=[this] {
        if(!m_vor || !m_vorReceiver || m_shutdownPending) return;
        const double rate=m_sampleRate, offset=double(m_vor->frequencyHz()-m_centerFrequency);
        const bool validRate=std::isfinite(rate) && rate>=VorEngineTap::MinInputRate && rate<=VorEngineTap::MaxInputRate &&
            std::abs(rate-std::round(rate))<0.01;
        const bool valid=m_connected && m_capabilities.clientDemod() && m_vor->input()==1 && m_vor->frequencyHz()>0 &&
            validRate && std::abs(offset)+15000<rate/2;
        m_engine->setVorConfiguration(m_vor->enabled() && valid,m_vor->frequencyHz());
        m_vor->setActive(m_vor->enabled() && valid);
    };
    connect(m_vor,&VorController::configurationRequested,this,[refreshVorSource](bool,int) { refreshVorSource(); });
    connect(this,&SessionManager::connectionChanged,this,refreshVorSource);
    connect(this,&SessionManager::sampleRateChanged,this,refreshVorSource);
    connect(this,&SessionManager::centerFrequencyChanged,this,refreshVorSource);
    refreshVorSource();
    const auto refreshAcarsSource = [this] {
        if (!m_acars || !m_acarsReceiver || m_shutdownPending) return;
        const bool present=m_connected && m_capabilities.clientDemod() && m_acars->frequencyHz()>0;
        m_acarsReceiver->setSource(present,m_sampleRate,double(m_acars->frequencyHz()-m_centerFrequency));
        m_acars->poll();
    };
    connect(m_acars,&AcarsController::frequencyChanged,this,refreshAcarsSource);
    connect(this,&SessionManager::connectionChanged,this,refreshAcarsSource);
    connect(this,&SessionManager::sampleRateChanged,this,refreshAcarsSource);
    connect(this,&SessionManager::centerFrequencyChanged,this,refreshAcarsSource);
    refreshAcarsSource();
    const auto refreshPocsagSource = [this] {
        if (!m_pocsag || !m_pocsagReceiver || m_shutdownPending) return;
        const double rate=m_sampleRate;
        const bool present=m_connected && m_capabilities.clientDemod() && m_pocsag->frequencyHz()>0 && std::isfinite(rate) && rate>0 && rate<=2000000;
        const auto sampleRate=present ? unsigned(std::lround(rate)) : 0u;
        const double offset=double(m_pocsag->frequencyHz()-m_centerFrequency);
        m_pocsagReceiver->configureManaged(sampleRate,unsigned(m_pocsag->baud()),offset);
        m_pocsagReceiver->setManagedEnabled(m_pocsag->enabled());
    };
    connect(m_pocsag, &PocsagController::configurationRequested, this, [refreshPocsagSource](int, qint64) { refreshPocsagSource(); });
    connect(m_pocsag, &PocsagController::enabledRequested, this, [refreshPocsagSource](bool) { refreshPocsagSource(); });
    connect(this, &SessionManager::connectionChanged, this, refreshPocsagSource);
    connect(this, &SessionManager::sampleRateChanged, this, refreshPocsagSource);
    connect(this, &SessionManager::centerFrequencyChanged, this, refreshPocsagSource);
    auto *pocsagStatusTimer=new QTimer(this);
    pocsagStatusTimer->setInterval(100);
    connect(pocsagStatusTimer,&QTimer::timeout,this,[this] {
        if (m_pocsag && m_pocsagReceiver)
            m_pocsag->setActive(m_pocsagReceiver->managedStatus()==PocsagReceiver::ManagedStatus::Active);
    });
    pocsagStatusTimer->start();
    refreshPocsagSource();
    m_aisShutdownTimer = new QTimer(this);
    m_aisShutdownTimer->setInterval(20);
    connect(m_aisShutdownTimer, &QTimer::timeout, this, &SessionManager::finishAisShutdownIfReady);
    const auto refreshAisSource = [this] {
        if (!m_ais || !m_aisReceiver || m_shutdownPending) return;
        const qint64 frequency = m_ais->channel() == 0 ? 161975000 : 162025000;
        m_engine->setAisFrequency(frequency);
        const double inputRate = m_sampleRate;
        const bool validRate = std::isfinite(inputRate) && inputRate >= 48000 && inputRate <= 2400000;
        const unsigned roundedRate = validRate ? unsigned(std::lround(inputRate)) : 0;
        const unsigned factor = validRate ? std::max(1u, roundedRate / 48000) : 1;
        const double outputRate = validRate ? double(roundedRate) / factor : 0;
        const bool inBand = validRate && std::abs(double(frequency-m_centerFrequency)) <= inputRate/2-15000;
        m_aisReceiver->setSource(m_connected && m_capabilities.clientDemod(), outputRate, 0, inBand);
        m_ais->poll();
    };
    connect(m_ais, &AisController::channelChanged, this, refreshAisSource);
    connect(this, &SessionManager::connectionChanged, this, refreshAisSource);
    connect(this, &SessionManager::sampleRateChanged, this, refreshAisSource);
    connect(this, &SessionManager::centerFrequencyChanged, this, refreshAisSource);
    refreshAisSource();
    // The engine owns the receiver; the UI controller is destroyed first.
    m_aprsReceiver = m_engine->aprsReceiver();
    m_aprs = new AprsController(m_aprsReceiver, this);
    const auto refreshAprsChannels = [this] {
        if (!m_aprs) return;
        QVariantList channels;
        for (int row = 0; row < m_channels.rowCount(); ++row) {
            const auto *entry = m_channels.at(row);
            if (!entry || entry->settings.mode != DemodMode::Nfm) continue;
            channels.push_back(QVariantMap{{QStringLiteral("id"), int(entry->id)},
                                           {QStringLiteral("label"), entry->label}});
        }
        m_aprs->setChannels(channels);
        const int selected = m_aprs->selectedChannel();
        if (selected >= 0) {
            const int row = m_channels.indexOf(ChannelId(selected));
            const auto *entry = row >= 0 ? m_channels.at(row) : nullptr;
            m_aprsReceiver->setChannelState(selected,
                m_connected && m_capabilities.clientDemod() && entry,
                entry && entry->settings.mode == DemodMode::Nfm, kInternalAudioRate);
        }
    };
    connect(m_aprs, &AprsController::changed, this, refreshAprsChannels);
    connect(this, &SessionManager::connectionChanged, this, refreshAprsChannels);
    connect(&m_channels, &QAbstractItemModel::rowsInserted, this, refreshAprsChannels);
    connect(&m_channels, &QAbstractItemModel::rowsRemoved, this, refreshAprsChannels);
    connect(&m_channels, &QAbstractItemModel::modelReset, this, refreshAprsChannels);
    connect(&m_channels, &QAbstractItemModel::dataChanged, this, refreshAprsChannels);
    refreshAprsChannels();
    const auto refreshSelcalChannels=[this] {
        if(!m_selcal) return;
        QVariantList channels;
        for(int row=0;row<m_channels.rowCount();++row) {
            const auto *entry=m_channels.at(row); if(!entry) continue;
            const auto mode=entry->settings.mode;
            if(mode!=DemodMode::Am && mode!=DemodMode::Sam && mode!=DemodMode::Usb && mode!=DemodMode::Lsb) continue;
            channels.push_back(QVariantMap{{QStringLiteral("id"),int(entry->id)},{QStringLiteral("label"),entry->label}});
        }
        m_selcal->setChannels(channels);
        m_selcal->setSourcePresent(m_connected && m_capabilities.clientDemod() && m_selcal->selectedChannel()>=0);
    };
    connect(m_selcal,&SelcalController::changed,this,refreshSelcalChannels);
    connect(this,&SessionManager::connectionChanged,this,refreshSelcalChannels);
    connect(&m_channels,&QAbstractItemModel::rowsInserted,this,refreshSelcalChannels);
    connect(&m_channels,&QAbstractItemModel::rowsRemoved,this,refreshSelcalChannels);
    connect(&m_channels,&QAbstractItemModel::modelReset,this,refreshSelcalChannels);
    connect(&m_channels,&QAbstractItemModel::dataChanged,this,refreshSelcalChannels);
    refreshSelcalChannels();
    const auto refreshDscChannels=[this] {
        if(!m_dsc) return;
        QVariantList channels;
        for(int row=0;row<m_channels.rowCount();++row) {
            const auto* entry=m_channels.at(row); if(!entry) continue;
            const auto mode=entry->settings.mode;
            if(mode!=DemodMode::Usb && mode!=DemodMode::Lsb) continue;
            channels.push_back(QVariantMap{{QStringLiteral("id"),int(entry->id)},{QStringLiteral("label"),entry->label}});
        }
        m_dsc->setChannels(channels);
        m_dsc->setSourcePresent(m_connected && m_capabilities.clientDemod() && m_dsc->selectedChannel()>=0);
    };
    connect(m_dsc,&DscController::changed,this,refreshDscChannels);
    connect(this,&SessionManager::connectionChanged,this,refreshDscChannels);
    connect(&m_channels,&QAbstractItemModel::rowsInserted,this,refreshDscChannels);
    connect(&m_channels,&QAbstractItemModel::rowsRemoved,this,refreshDscChannels);
    connect(&m_channels,&QAbstractItemModel::modelReset,this,refreshDscChannels);
    connect(&m_channels,&QAbstractItemModel::dataChanged,this,refreshDscChannels);
    refreshDscChannels();
    const auto refreshNavtexChannels=[this] {
        if(!m_navtex) return;
        QVariantList channels;
        for(int row=0;row<m_channels.rowCount();++row) {
            const auto* entry=m_channels.at(row); if(!entry) continue;
            const auto mode=entry->settings.mode;
            if(mode!=DemodMode::Usb && mode!=DemodMode::Lsb) continue;
            channels.push_back(QVariantMap{{QStringLiteral("id"),int(entry->id)},{QStringLiteral("label"),entry->label}});
        }
        m_navtex->setChannels(channels);
        m_navtex->setSourcePresent(m_connected && m_capabilities.clientDemod() && m_navtex->selectedChannel()>=0);
    };
    connect(m_navtex,&NavtexController::changed,this,refreshNavtexChannels);
    connect(this,&SessionManager::connectionChanged,this,refreshNavtexChannels);
    connect(&m_channels,&QAbstractItemModel::rowsInserted,this,refreshNavtexChannels);
    connect(&m_channels,&QAbstractItemModel::rowsRemoved,this,refreshNavtexChannels);
    connect(&m_channels,&QAbstractItemModel::modelReset,this,refreshNavtexChannels);
    connect(&m_channels,&QAbstractItemModel::dataChanged,this,refreshNavtexChannels);
    refreshNavtexChannels();
    m_dspThread = new QThread(this);
    m_dspThread->setObjectName(QStringLiteral("dsdr-dsp"));
    m_engine->moveToThread(m_dspThread);
    connect(m_dspThread, &QThread::finished, m_engine, &QObject::deleteLater);
    // HighPriority e non TimeCritical: un thread DSP che satura una CPU con
    // priorità time-critical affama il thread della UI, e l'applicazione
    // smette di rispondere pur continuando a produrre audio corretto.
    m_dspThread->start(QThread::HighPriority);

    // Il motore di trasmissione su un thread proprio. Non condivide quello
    // del DSP perché le due catene hanno scadenze indipendenti: in half-duplex
    // non lavorano nemmeno insieme, e in full-duplex un ritardo di una non
    // deve diventare un ritardo dell'altra.
    m_mic = new audio::MicSource(this);
    m_tx = new TxEngine;
    // Il registro delle condizioni nasce presto e vive quanto la sessione: si
    // riempie da sé mentre si ascolta, e nessuno deve accenderlo.
    m_conditions = new BandConditions(this);

    // I profili nascono prima del thread: il primo va applicato ai comandi
    // appena la catena esiste, non alla prima trasmissione.
    m_txProfiles = new TxProfiles(this);
    m_txProfiles->load();

    m_txThread = new QThread(this);
    m_txThread->setObjectName(QStringLiteral("dsdr-tx"));
    m_tx->moveToThread(m_txThread);
    connect(m_txThread, &QThread::started, m_tx, &TxEngine::start);
    connect(m_txThread, &QThread::finished, m_tx, &QObject::deleteLater);
    connect(m_tx, &TxEngine::metersUpdated, this, &SessionManager::txMetersChanged);
    connect(m_tx, &TxEngine::playbackChanged, this, &SessionManager::voicePlaybackChanged);
    connect(m_tx, &TxEngine::pluginChanged, this, &SessionManager::pluginChanged);
    connect(m_tx, &TxEngine::pluginsScanned, this, [this](const QVariantList &found) {
        m_pluginList = found;
        m_pluginScanning = false;
        emit pluginListChanged();
    });

    // Il riascolto prende il posto della ricezione nell'uscita audio. Si
    // aggancia una volta sola e per sempre: il router lo terrà anche se il
    // dispositivo audio cambia sotto.
    if (m_audio)
        m_audio->setInterruptSource(m_tx->localAudioStream());
    connect(m_tx, &TxEngine::refused, this, [this](const QString &reason) {
        // Il PTT torna su da solo: lasciarlo premuto mentre non esce nulla è
        // il modo migliore per far cercare il guasto nell'antenna.
        if (m_transmitting && m_backend)
            m_backend->setPtt(false);
        setStatus(reason);
        emit txRefused(reason);
    });
    m_txThread->start(QThread::HighPriority);

    // Il profilo che compete al modo di partenza, applicato subito: aprire il
    // programma in FT8 e trovare il compressore acceso perché «è il valore di
    // fabbrica» sarebbe esattamente l'errore che i profili esistono per
    // togliere di mezzo.
    applyTxProfile(static_cast<int>(m_txProfiles->profileForMode(DemodMode::Usb)));

    // Cambiare canale è cambiare mestiere quanto cambiare modo: se il canale
    // scelto ascolta in FT8, la catena della voce va spenta lo stesso.
    connect(&m_channels, &ChannelModel::currentIndexChanged,
            this, &SessionManager::syncTxProfileToMode);

    m_tuneTimer.setSingleShot(true);
    connect(&m_tuneTimer, &QTimer::timeout, this, [this] {
        setStatus(tr("Trasmissione di prova chiusa dalla sicura."));
        stopTune();
    });

    // Lo stadio neurale su un thread proprio, a priorità normale: l'inferenza
    // non deve mai contendere la CPU al DSP, che ha una scadenza vera.
    // Il worker sta in mezzo anche da spento, e allora si limita a copiare —
    // così accenderlo non richiede di cambiare ring sotto l'audio che suona.
    m_neuralModels = new dsp::neural::ModelStore(this);
    m_neural = new dsp::neural::NeuralNrStage;

    // Un motore per canale: la rete non deve mai vedere due canali correlati
    // (DSDR-IMPL-001 §9.3). Darle uno stereo binaurale le farebbe scambiare
    // per rumore la differenza fra i due orecchi, che è proprio il segnale.
    std::vector<std::unique_ptr<dsp::neural::INrEngine>> engines;
    for (int channel = 0; channel < kAudioChannelCount; ++channel) {
        auto engine = std::make_unique<dsp::neural::RnnoiseEngine>();
        QString error;
        if (!engine->prepare(QString(), &error)) {
            qCInfo(dsdrCore) << "riduzione neurale non disponibile:" << error;
            engines.clear();
            break;
        }
        engines.push_back(std::move(engine));
    }
    if (!engines.empty())
        m_neural->setEngines(std::move(engines));

    m_neuralThread = new QThread(this);
    m_neuralThread->setObjectName(QStringLiteral("dsdr-neural"));
    m_neural->moveToThread(m_neuralThread);
    connect(m_neuralThread, &QThread::started, m_neural, &dsp::neural::NeuralNrStage::start);
    connect(m_neuralThread, &QThread::finished, m_neural, &QObject::deleteLater);
    connect(m_neural, &dsp::neural::NeuralNrStage::stateChanged, this,
            [this](dsp::neural::NeuralNrStage::State state) {
                m_neuralEnabled = state != dsp::neural::NeuralNrStage::State::Bypass
                               && state != dsp::neural::NeuralNrStage::State::Degraded;
                emit neuralChanged();
            });
    connect(m_neural, &dsp::neural::NeuralNrStage::degraded, this, [this](double load) {
        // Lo stadio si è arreso da solo. Dirlo è il punto: un difetto che si
        // sente ma non si spiega è il peggiore da diagnosticare.
        setStatus(tr("Riduzione neurale spenta: costa il %1 % del tempo reale.")
                      .arg(load * 100.0, 0, 'f', 0));
    });
    m_neuralThread->start();

    connect(m_engine, &DspEngine::metersUpdated, this,
            [this](ChannelId id, float signalDb, float noiseFloorDb,
                   float snrDb, float audioLevelDb, float agcGainDb) {
                m_channels.updateMeters(id, signalDb, noiseFloorDb, snrDb,
                                        audioLevelDb, agcGainDb);

                // Il registro delle condizioni annota solo il canale che si
                // sta guardando: gli altri possono stare su un'altra banda, e
                // mescolarli darebbe una giornata che non è di nessuna banda.
                const ChannelEntry *current = m_channels.at(m_channels.currentIndex());
                if (m_conditions && current && current->id == id) {
                    m_conditions->observe(current->frequencyHz, noiseFloorDb,
                                          m_gainReductionDb,
                                          m_backendId + QLatin1Char('/') + m_deviceName);
                }
                if (!m_scanning || m_scanRow < 0)
                    return;
                const ChannelEntry *entry = m_channels.at(m_scanRow);
                if (m_priorityScan && entry && entry->id == id
                    && entry->frequencyHz == m_scanFrequency
                    && m_scanClock.elapsed() - m_scanTunedAt >= m_scanTimer.interval() / 2
                    && signalDb >= m_scanThresholdDb) {
                    if (m_scanProbe)
                        m_scanProbeSawSignal = true;
                    else {
                        m_scanHolding = true;
                        m_scanLastStrongAt = m_scanClock.elapsed();
                        const QString state = m_scanFrequency == m_scanPriority
                            ? tr("Ascolto prioritario") : tr("Ascolto segnale");
                        if (m_priorityScanState != state) {
                            m_priorityScanState = state;
                            emit priorityScanStateChanged();
                        }
                    }
                }
                if (!entry || entry->id != id || signalDb < m_scanThresholdDb
                    || entry->frequencyHz != m_scanFrequency
                    || (m_priorityScan && m_scanClock.elapsed() - m_scanTunedAt
                                                < m_scanTimer.interval() / 2)
                    || m_scanLastHit == m_scanFrequency)
                    return;

                QVariantMap result;
                result.insert(QStringLiteral("frequencyHz"), m_scanFrequency);
                result.insert(QStringLiteral("signalDb"), signalDb);
                bool alreadyRecorded = false;
                if (m_priorityScan) {
                    for (const QVariant &item : std::as_const(m_scanResults)) {
                        if (item.toMap().value(QStringLiteral("frequencyHz")).toLongLong()
                            == m_scanFrequency) {
                            alreadyRecorded = true;
                            break;
                        }
                    }
                }
                if (!alreadyRecorded)
                    m_scanResults.append(result);
                m_scanLastHit = m_scanFrequency;
                if (!alreadyRecorded)
                    emit scanResultsChanged();
                qCInfo(dsdrCore) << "scanner: segnale a" << m_scanFrequency
                                 << "Hz" << signalDb << "dBFS";
            });

    connect(&m_scanTimer, &QTimer::timeout, this, &SessionManager::advanceScan);
    connect(&m_scheduler, &OperationScheduler::jobsChanged,
            this, &SessionManager::scheduledJobsChanged);
    connect(&m_scheduler, &OperationScheduler::jobDue,
            this, &SessionManager::executeScheduledAction);
    connect(&m_iqModules, &IqModuleManager::catalogChanged,
            this, &SessionManager::syncIqModuleCatalog);
    syncIqModuleCatalog();

    m_rdsAfProbeTimer.setSingleShot(true);
    connect(&m_rdsAfProbeTimer, &QTimer::timeout, this, [this] {
        finishRdsAfProbe(false);
    });

    connect(&m_rigctlServer, &QTcpServer::newConnection, this, [this] {
        while (m_rigctlServer.hasPendingConnections()) {
            QTcpSocket *socket = m_rigctlServer.nextPendingConnection();
            if (!socket)
                continue;
            connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                while (socket->canReadLine())
                    handleRigctlLine(socket, socket->readLine());
            });
            connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            qCInfo(dsdrCore) << "rigctl: client connesso da" << socket->peerAddress();
        }
    });

    connect(m_engine, &DspEngine::rdsUpdated, this,
            [this](ChannelId id, bool synced, const QString &pi,
                   int countryCode, int programCoverage, int referenceNumber,
                   const QString &callsign,
                   const QString &programType, const QString &alternateFrequencies,
                   const QString &programService, const QString &radioText) {
                m_channels.updateRds(id, synced, pi, countryCode, programCoverage,
                                     referenceNumber, callsign, programType,
                                     alternateFrequencies, programService, radioText);
                handleAutomaticRdsAf(id, synced, pi);
            });

    connect(m_engine, &DspEngine::overrunDetected, this, [this](quint64 lost) {
        setStatus(tr("Campioni persi: %1 — il DSP non sta al passo.").arg(lost));
    });

    // Il ritardo lo rilegge dal motore invece di ricordarsi quello chiesto: il
    // DSP lo accorcia quando la storia non arriva così indietro, e la UI deve
    // mostrare il tempo in cui si sta davvero ascoltando.
    connect(m_engine, &DspEngine::replayStateChanged, this,
            [this](double delaySeconds, double historySeconds) {
                if (qFuzzyCompare(m_replayDelay, delaySeconds)
                    && qFuzzyCompare(m_replayHistory, historySeconds))
                    return;
                m_replayDelay = delaySeconds;
                m_replayHistory = historySeconds;
                emit replayChanged();
            });

    // Picco e valore efficace dell'audio, cinque volte al secondo.
    connect(m_engine, &DspEngine::audioLevelsMeasured, this,
            [this](double peakDb, double rmsDb) {
                m_audioPeakDb = peakDb;
                m_audioRmsDb = rmsDb;
                emit audioLevelsChanged();
            });

    // Il tono dominante dell'audio, cinque volte al secondo.
    connect(m_engine, &DspEngine::audioToneMeasured, this,
            [this](double frequencyHz, double levelDb, double thdPercent) {
                m_audioToneHz = frequencyHz;
                m_audioToneDb = levelDb;
                m_audioThdPercent = thdPercent;
                emit audioToneChanged();
            });

    // Una volta al secondo il motore dice quanti campioni sono arrivati e
    // quanti ne aspettava: da lì la salute del collegamento.
    connect(m_engine, &DspEngine::streamRateMeasured, this,
            [this](double measured, double nominal) {
                if (!(nominal > 0.0)) {
                    m_streamHealth = -1.0;
                    emit streamHealthChanged();
                    return;
                }
                // Il rapporto si tronca a uno: un secondo può contenerne un po'
                // più del dovuto quando il precedente ne aveva contati meno, e
                // un «103 %» in fondo alla finestra è solo una domanda in più
                // per chi legge.
                const double health = std::clamp(measured / nominal, 0.0, 1.0);
                if (std::abs(health - m_streamHealth) < 0.005)
                    return;
                m_streamHealth = health;
                emit streamHealthChanged();
            });

    // La guardia parla poco: quando l'ingresso entra o esce dalla saturazione, e
    // quando avrebbe una correzione da chiedere.
    connect(m_engine, &DspEngine::overloadStateChanged, this,
            [this](bool overloaded, double peakDbfs, double requestDb) {
                const bool wasOverloaded = m_overloaded;
                m_overloaded = overloaded;
                m_peakDbfs = peakDbfs;
                emit overloadChanged();

                if (overloaded && !wasOverloaded) {
                    setStatus(canCorrectGain()
                                  ? tr("Ingresso in saturazione (%1 dBFS).")
                                        .arg(peakDbfs, 0, 'f', 1)
                                  : tr("Ingresso in saturazione (%1 dBFS): "
                                       "riduci il guadagno o inserisci l'attenuatore.")
                                        .arg(peakDbfs, 0, 'f', 1));
                }

                if (requestDb == 0.0)
                    return;

                // Dove il device sa togliere guadagno, la guardia smette di
                // essere una spia: la richiesta passa dal seam e il backend la
                // realizza col mezzo che ha. Dove non sa, si dice che cosa
                // servirebbe — che è meno utile ma è vero.
                if (!canCorrectGain()) {
                    setStatus(requestDb < 0.0
                                  ? tr("Servirebbero %1 dB in meno di guadagno.")
                                        .arg(-requestDb, 0, 'f', 0)
                                  : tr("C'è margine: si possono restituire %1 dB.")
                                        .arg(requestDb, 0, 'f', 0));
                    return;
                }

                const double target = std::max(0.0, m_gainReductionDb - requestDb);
                const double applied = m_backend->setGainReduction(target);
                if (qFuzzyCompare(applied, m_gainReductionDb))
                    return;

                m_gainReductionDb = applied;
                emit overloadChanged();

                // Si annuncia il valore **applicato**, non quello chiesto: gli
                // attenuatori hanno passi discreti, e dire «−6 dB» quando ne
                // sono entrati 3 insegna a non fidarsi del pannello.
                setStatus(requestDb < 0.0
                              ? tr("Attenuazione a %1 dB: ingresso in saturazione.")
                                    .arg(applied, 0, 'f', 0)
                              : tr("Attenuazione a %1 dB: c'era margine.")
                                    .arg(applied, 0, 'f', 0));
            });

    connect(&m_recorder, &IqRecorder::failed, this, [this](const QString &message) {
        setStatus(message);
        emit errorReported(message, false);
    });

    connect(&m_audioRecorder, &IqRecorder::failed, this, [this](const QString &message) {
        setStatus(message);
        emit errorReported(message, false);
    });

    connect(&m_networkAudio, &audio::NetworkAudioSink::stateChanged, this,
            [this] { emit networkAudioChanged(); });
    connect(&m_networkAudio, &audio::NetworkAudioSink::failed, this,
            [this](const QString &message) {
                setStatus(message);
                emit errorReported(message, false);
            });

    // Il rilevamento in rete vive con la sessione: dura pochi secondi e poi
    // tace, ma l'oggetto resta perché la UI ci si lega.
    m_scout = new hal::RadioScout(this);
    connect(m_scout, &hal::RadioScout::radioFound, this,
            [this](const hal::ScoutedRadio &radio) {
                QVariantMap entry;
                entry.insert(QStringLiteral("family"), radio.family);
                entry.insert(QStringLiteral("model"), radio.model);
                entry.insert(QStringLiteral("address"), radio.address);
                entry.insert(QStringLiteral("detail"), radio.detail);
                entry.insert(QStringLiteral("identity"), radio.identity);
                entry.insert(QStringLiteral("describable"),
                             hal::RadioScout::canDescribe(radio));
                m_networkRadios.append(entry);
                emit networkRadiosChanged();
            });
    connect(m_scout, &hal::RadioScout::radioDescribed, this,
            [this](const QString &address, const QString &detail) {
                for (int i = 0; i < m_networkRadios.size(); ++i) {
                    QVariantMap entry = m_networkRadios.at(i).toMap();
                    if (entry.value(QStringLiteral("address")).toString() != address)
                        continue;
                    entry.insert(QStringLiteral("detail"), detail);
                    entry.insert(QStringLiteral("reachable"), true);
                    m_networkRadios[i] = entry;
                    emit networkRadiosChanged();
                    break;
                }
                setStatus(tr("Radio raggiunta: %1").arg(detail));
            });
    connect(m_scout, &hal::RadioScout::describeFailed, this,
            [this](const QString &address, const QString &reason) {
                setStatus(tr("%1 non raggiungibile: %2").arg(address, reason));
            });
    connect(m_scout, &hal::RadioScout::finished, this, [this] {
        setStatus(m_networkRadios.isEmpty()
                      ? tr("Nessuna radio di rete trovata.")
                      : tr("%1 radio trovate in rete.").arg(m_networkRadios.size()));
        emit networkRadiosChanged();
    });

    const QStringList ids = hal::BackendRegistry::instance().backendIds();
    if (!ids.isEmpty())
        selectBackend(ids.first());
    startRigctl();

    connect(&m_tciServer, &TciServer::changed, this, &SessionManager::tciChanged);
    if (m_engine)
        m_engine->setAudioMixTap(&m_tciServer);
    startTci();
}

void SessionManager::requestShutdown()
{
    if (m_shutdownPending) return;
    m_shutdownPending = true;
    emit shutdownStateChanged();
    // Keep the backend and its rings alive until both producers have fenced.
    if (m_backend && m_backend->ptt()) {
        m_backend->setPtt(false);
        if (m_backend->ptt()) {
            // No source or service has been detached yet: restore interaction
            // so the operator can resolve the failure and retry safely.
            m_shutdownPending = false;
            setStatus(tr("Impossibile rilasciare il PTT: chiusura annullata, riprova."));
            emit shutdownStateChanged();
            return;
        }
    }
    emit shutdownCommitted();
    if (m_aprs) m_aprs->detach();
    if (m_adsb) m_adsb->detach();
    if (m_aisReceiver) m_aisReceiver->setEnabled(false);
    if (m_ais) m_ais->detach();
    if (m_pocsagReceiver) m_pocsagReceiver->setManagedEnabled(false);
    if (m_pocsag) m_pocsag->detach();
    if (m_acarsReceiver) m_acarsReceiver->setEnabled(false);
    if (m_acars) m_acars->detach();
    if (m_vor) m_vor->detach();
    if (m_selcalReceiver) m_selcalReceiver->setEnabled(false);
    if (m_selcal) m_selcal->detach();
    if (m_dscReceiver) m_dscReceiver->setEnabled(false);
    if (m_dsc) m_dsc->detach();
    if (m_navtexReceiver) m_navtexReceiver->setEnabled(false);
    if (m_navtex) m_navtex->detach();
    if (m_engine) m_engine->setVorConfiguration(false,0);
    if (m_aisShutdown) m_aisShutdown->request();
    stopScan();
    stopRigctl();
    stopTci();
    if (m_engine) m_engine->clearSource();
    m_shutdownDspFenced = !m_engine;
    m_shutdownTxFenced = !m_tx;
    if (m_engine) {
        connect(m_engine, &DspEngine::shutdownFenceReached, this, [this] {
            m_shutdownDspFenced = true;
            if (m_aisShutdown && !m_aisUsersFenced) { m_aisShutdown->acknowledgeUsersQuiescent(); m_aisUsersFenced = true; }
            finishShutdownFences();
        }, Qt::QueuedConnection);
        auto *engine = m_engine;
        QMetaObject::invokeMethod(engine, [engine] { engine->detachAisTap(); engine->detachVorTap(); emit engine->shutdownFenceReached(); }, Qt::QueuedConnection);
    }
    if (m_tx) {
        connect(m_tx, &TxEngine::shutdownFenceReached, this, [this] {
            m_shutdownTxFenced = true;
            finishShutdownFences();
        }, Qt::QueuedConnection);
        auto *tx = m_tx;
        QMetaObject::invokeMethod(tx, [tx] { tx->detach(); emit tx->shutdownFenceReached(); }, Qt::QueuedConnection);
    }
    if (!m_engine && m_aisShutdown && !m_aisUsersFenced) { m_aisShutdown->acknowledgeUsersQuiescent(); m_aisUsersFenced = true; }
    finishShutdownFences();
}
void SessionManager::refreshBackendShutdown()
{
    if (!m_backendShutdown) return;
    m_shutdownBackendMessage = m_backendShutdown->statusText();
    m_shutdownBackendRetryAllowed = m_backendShutdown->retryAllowed();
    if (m_backendShutdown->ready()) { m_shutdownBackendDone = true; finishAisShutdownIfReady(); }
    emit shutdownStateChanged();
}
void SessionManager::retryBackendShutdown()
{
    if (!m_shutdownPending || !m_shutdownBackendRetryAllowed) return;
    m_shutdownBackendRetryAllowed = false;
    if (m_backendShutdown && m_backendShutdown->retryAllowed()) {
        m_backendShutdown->retry();
        refreshBackendShutdown();
        return;
    }
    if (m_backend && m_backend->capabilities().auditedAsyncShutdownTransfer) {
        finishShutdownFences();
        return;
    }
    // Unaudited backend fallback remains synchronous on the GUI thread.
    if (m_backend && m_backend->ptt()) m_backend->setPtt(false);
    if (m_backend && !m_backend->ptt() && m_backend->isOpen()) m_backend->close();
    if (m_backend && (m_backend->ptt() || m_backend->isOpen())) {
        m_shutdownBackendMessage = tr("Radio ancora attiva. Verifica e riprova.");
        m_shutdownBackendRetryAllowed = true;
    } else {
        m_shutdownBackendDone = true;
        finishAisShutdownIfReady();
    }
    emit shutdownStateChanged();
}
void SessionManager::finishShutdownFences()
{
    if (!m_shutdownPending || m_shutdownFencePassed || !m_shutdownDspFenced || !m_shutdownTxFenced) return;
    if (m_shutdownBackendDone) { finishAisShutdownIfReady(); return; }
    if (m_backendShutdown && !m_backend) return; // asynchronous close still owns backend
    if (!m_backend || !m_backend->capabilities().auditedAsyncShutdownTransfer) {
        // Unaudited backends keep their existing synchronous shutdown path.
        disconnectDevice();
        if (m_backend && (m_backend->ptt() || m_backend->isOpen())) {
            m_shutdownBackendMessage = tr("Radio ancora attiva. Verifica e riprova.");
            m_shutdownBackendRetryAllowed = true;
            emit shutdownStateChanged();
            return;
        }
        m_shutdownBackendDone = true;
        finishAisShutdownIfReady();
        return;
    }
    // Stop GUI-owned audio/recorders and detach rings, but retain the backend
    // until the audited worker has closed and destroyed it in its own thread.
    m_deferBackendClose = true;
    disconnectDevice();
    m_deferBackendClose = false;
    if (!m_backendShutdown) {
        m_backendShutdown = new BackendShutdownViewModel(this);
        connect(m_backendShutdown, &BackendShutdownViewModel::changed,
                this, &SessionManager::refreshBackendShutdown);
    }
    auto *backend = m_backend;
    QObject::disconnect(backend, nullptr, this, nullptr);
    QObject::disconnect(backend, nullptr, m_engine, nullptr);
    m_backend = nullptr;
    const auto result = m_backendShutdown->beginForAuditedBackend(
        backend, BackendShutdown::ChildPolicy::IndividuallyAuditedTree);
    if (result != BackendShutdown::BeginResult::Accepted) {
        // The helper leaves ownership and parent unchanged when it rejects.
        m_backend = backend;
        m_shutdownBackendMessage = tr("Impossibile trasferire la radio per la chiusura. Riprova.");
        m_shutdownBackendRetryAllowed = true;
        emit shutdownStateChanged();
        return;
    }
    refreshBackendShutdown();
}

void SessionManager::finishAisShutdownIfReady()
{
    if (!m_shutdownPending || !m_shutdownBackendDone || !m_aisUsersFenced) return;
    if (m_aisShutdown && !m_aisBackendFenced) {
        // Backend has stopped; no direct IQ callback can still dereference AIS.
        if (m_engine) m_engine->clearAisReceiver();
        if (m_engine) m_engine->attachPocsagReceiver(nullptr);
        if (m_engine) m_engine->attachAcarsReceiver(nullptr);
        if (m_engine) m_engine->clearVorReceiver();
        if (m_engine) m_engine->attachSelcalReceiver(nullptr);
        if (m_engine) m_engine->attachDscReceiver(nullptr);
        if (m_engine) m_engine->attachNavtexReceiver(nullptr);
        if (m_engine) m_engine->clearAdsbReceiver();
        if (m_engine) m_engine->replaceExternalAprsAfterFence();
        m_aprsReceiver = nullptr;
        m_aisReceiver = nullptr;
        m_pocsagReceiver = nullptr;
        m_acarsReceiver = nullptr;
        m_vorReceiver = nullptr;
        m_selcalReceiver = nullptr;
        m_dscReceiver = nullptr;
        m_navtexReceiver = nullptr;
        m_aisShutdown->acknowledgeBackendStopped(); m_aisBackendFenced = true;
    }
    if (m_aisShutdown && !m_aisShutdown->readyToExit()) {
        if (!m_aisShutdownTimer->isActive()) m_aisShutdownTimer->start();
        return;
    }
    m_aisShutdownTimer->stop();
    if (!m_shutdownFencePassed) { m_shutdownFencePassed = true; emit shutdownStateChanged(); }
}

void SessionManager::setExternalShutdownPending(bool pending)
{
    if (m_externalShutdownPending == pending) return;
    m_externalShutdownPending = pending;
    emit shutdownStateChanged();
}

SessionManager::~SessionManager()
{
    // In the normal UI path requestShutdown has already fenced AIS. A direct
    // destructor is a safety fallback and may wait for existing DSP workers.
    if (m_ais) m_ais->detach();
    if (m_pocsag) m_pocsag->detach();
    delete m_pocsag; m_pocsag = nullptr;
    if (m_acars) m_acars->detach();
    delete m_acars; m_acars = nullptr;
    if (m_vor) m_vor->detach();
    delete m_vor; m_vor = nullptr;
    if (m_selcal) m_selcal->detach();
    delete m_selcal; m_selcal = nullptr;
    if (m_dsc) m_dsc->detach();
    delete m_dsc; m_dsc = nullptr;
    if (m_navtex) m_navtex->detach();
    delete m_navtex; m_navtex = nullptr;
    delete m_ais; m_ais = nullptr;
    delete m_aprs;
    m_aprs = nullptr;
    m_aprsReceiver = nullptr;
    delete m_adsb;
    m_adsb = nullptr;
    // L'ultima cosa che si è regolata resta. Senza questo, chi passa mezz'ora
    // a sistemare la propria voce e poi chiude il programma la ritrova com'era
    // prima — e il profilo, che dovrebbe essere una memoria, diventa una tassa.
    captureTxProfile();
    if (m_txProfiles)
        m_txProfiles->save();

    stopScan();
    stopRigctl();
    stopTci();
    if (m_engine)
        m_engine->setAudioMixTap(nullptr);
    disconnectDevice();
    teardownBackend();

    if (m_neuralThread) {
        m_neuralThread->quit();
        m_neuralThread->wait();
    }

    if (m_txThread) {
        m_txThread->quit();
        m_txThread->wait();
    }

    if (m_dspThread) {
        m_dspThread->quit();
        m_dspThread->wait();
    }
    // Engine and backend are now quiescent in this destructor fallback.
    if (m_aisShutdown && !m_aisBackendFenced) {
        m_aisShutdown->request(); m_aisShutdown->acknowledgeUsersQuiescent();
        m_aisShutdown->acknowledgeBackendStopped(); m_aisBackendFenced = true;
    }
    m_aisReceiver = nullptr;
    m_pocsagReceiver = nullptr;
    m_acarsReceiver = nullptr;
    m_vorReceiver = nullptr;
    m_selcalReceiver = nullptr;
}

QVariantList SessionManager::availableBackends() const
{
    QVariantList list;
    for (const hal::BackendInfo &info : hal::BackendRegistry::instance().backends()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("id"), info.id);
        entry.insert(QStringLiteral("name"), info.displayName);
        entry.insert(QStringLiteral("description"), info.description);
        list.append(entry);
    }
    return list;
}

QString SessionManager::backendName() const
{
    return hal::BackendRegistry::instance().info(m_backendId).displayName;
}

SpectrumFeed *SessionManager::txSpectrum() const
{
    return m_tx ? m_tx->spectrumFeed() : nullptr;
}

SpectrumFeed *SessionManager::spectrum() const
{
    return m_engine ? m_engine->spectrumFeed() : nullptr;
}

SpectrumFeed *SessionManager::audioSpectrum() const
{
    return m_engine ? m_engine->audioSpectrumFeed() : nullptr;
}

bool SessionManager::monitorEnabled() const
{
    return m_tx && m_tx->monitorEnabled();
}

void SessionManager::setMonitorEnabled(bool enabled)
{
    if (!m_tx || m_tx->monitorEnabled() == enabled)
        return;
    QMetaObject::invokeMethod(m_tx, [this, enabled] { m_tx->setMonitorEnabled(enabled); });
}

double SessionManager::monitorLevel() const
{
    return m_tx ? m_tx->monitorLevel() : 0.5;
}

void SessionManager::setMonitorLevel(double level)
{
    if (!m_tx)
        return;
    QMetaObject::invokeMethod(m_tx, [this, level] { m_tx->setMonitorLevel(level); });
}

int SessionManager::voiceSpectrumBins() const
{
    return TxEngine::kVoiceBins;
}

double SessionManager::voiceSpectrumSpanHz() const
{
    return m_tx ? m_tx->voiceSpectrumSpanHz() : 0.0;
}

QVariantList SessionManager::voiceSpectrumDry() const
{
    QVariantList out;
    if (!m_tx)
        return out;
    out.reserve(TxEngine::kVoiceBins);
    for (int i = 0; i < TxEngine::kVoiceBins; ++i)
        out.append(static_cast<double>(m_tx->voiceBinDb(false, i)));
    return out;
}

QVariantList SessionManager::voiceSpectrumWet() const
{
    QVariantList out;
    if (!m_tx)
        return out;
    out.reserve(TxEngine::kVoiceBins);
    for (int i = 0; i < TxEngine::kVoiceBins; ++i)
        out.append(static_cast<double>(m_tx->voiceBinDb(true, i)));
    return out;
}

bool SessionManager::voiceRecordingReady() const
{
    return m_tx && m_tx->recorder().hasContent();
}

double SessionManager::voiceRecordedSeconds() const
{
    return m_tx ? m_tx->recorder().recordedSeconds() : 0.0;
}

double SessionManager::voiceRecordingCapacitySeconds() const
{
    return dsp::VoiceRecorder::kDefaultSeconds;
}

bool SessionManager::voicePlaying() const
{
    return m_tx && m_tx->recorder().isPlaying();
}

double SessionManager::voicePlaybackPosition() const
{
    return m_tx ? m_tx->recorder().positionSeconds() : 0.0;
}

int SessionManager::voicePlaybackSource() const
{
    if (!m_tx)
        return 1;
    return m_tx->recorder().playbackSource() == dsp::VoiceRecorder::Source::Dry ? 0 : 1;
}

void SessionManager::setVoicePlaybackSource(int source)
{
    if (!m_tx || voicePlaybackSource() == source)
        return;
    // Il motore vive su un thread suo: la commutazione va fatta là, dove il
    // registratore è di casa.
    QMetaObject::invokeMethod(m_tx, [this, source] { m_tx->setPlaybackSource(source); });
}

void SessionManager::playVoiceRecording(int source)
{
    if (!m_tx)
        return;
    QMetaObject::invokeMethod(m_tx, [this, source] { m_tx->playRecording(source); });
}

void SessionManager::stopVoiceRecording()
{
    if (!m_tx)
        return;
    QMetaObject::invokeMethod(m_tx, [this] { m_tx->stopRecordingPlayback(); });
}

bool SessionManager::gateEnabled() const
{
    return m_tx && m_tx->gate().isEnabled();
}

void SessionManager::setGateEnabled(bool enabled)
{
    if (!m_tx || m_tx->gate().isEnabled() == enabled)
        return;
    m_tx->gate().setEnabled(enabled);
    emit dynamicsChanged();
}

double SessionManager::gateThresholdDb() const
{
    return m_tx ? m_tx->gate().thresholdDb() : -45.0;
}

void SessionManager::setGateThresholdDb(double db)
{
    if (!m_tx)
        return;
    m_tx->gate().setThresholdDb(db);
    emit dynamicsChanged();
}

double SessionManager::gateOpening() const
{
    return m_tx ? m_tx->gate().opening() : 0.0;
}

bool SessionManager::levellerEnabled() const
{
    return m_tx && m_tx->leveller().isEnabled();
}

void SessionManager::setLevellerEnabled(bool enabled)
{
    if (!m_tx || m_tx->leveller().isEnabled() == enabled)
        return;
    m_tx->leveller().setEnabled(enabled);
    emit dynamicsChanged();
}

double SessionManager::levellerTargetDb() const
{
    return m_tx ? m_tx->leveller().targetDb() : -18.0;
}

void SessionManager::setLevellerTargetDb(double db)
{
    if (!m_tx)
        return;
    m_tx->leveller().setTargetDb(db);
    emit dynamicsChanged();
}

double SessionManager::levellerGainDb() const
{
    return m_tx ? m_tx->leveller().gainDb() : 0.0;
}

bool SessionManager::limiterEnabled() const
{
    return m_tx && m_tx->limiter().isEnabled();
}

void SessionManager::setLimiterEnabled(bool enabled)
{
    if (!m_tx || m_tx->limiter().isEnabled() == enabled)
        return;
    m_tx->limiter().setEnabled(enabled);
    emit dynamicsChanged();
}

double SessionManager::limiterCeilingDb() const
{
    return m_tx ? m_tx->limiter().ceilingDb() : -1.0;
}

void SessionManager::setLimiterCeilingDb(double db)
{
    if (!m_tx)
        return;
    m_tx->limiter().setCeilingDb(db);
    emit dynamicsChanged();
}

double SessionManager::limiterReductionDb() const
{
    return m_tx ? m_tx->limiter().reductionDb() : 0.0;
}

double SessionManager::limiterLatencyMs() const
{
    return m_tx ? m_tx->limiter().latencyMs() : 0.0;
}

bool SessionManager::cfcEnabled() const
{
    return m_tx && m_tx->multiband().isEnabled();
}

void SessionManager::setCfcEnabled(bool enabled)
{
    if (!m_tx || m_tx->multiband().isEnabled() == enabled)
        return;
    m_tx->multiband().setEnabled(enabled);
    emit cfcChanged();
}

double SessionManager::cfcPunch() const
{
    return m_tx ? m_tx->multiband().punch() : 0.0;
}

void SessionManager::setCfcPunch(double punch)
{
    if (!m_tx || qFuzzyCompare(m_tx->multiband().punch(), punch))
        return;
    m_tx->multiband().setPunch(punch);
    emit cfcChanged();
}

int SessionManager::cfcBandCount() const
{
    return dsp::MultibandCompressor::kBands;
}

QVariantList SessionManager::cfcReduction() const
{
    QVariantList out;
    if (!m_tx)
        return out;
    for (int band = 0; band < dsp::MultibandCompressor::kBands; ++band)
        out.append(m_tx->multiband().gainReductionDb(band));
    return out;
}

bool SessionManager::audioEqEnabled() const
{
    return m_audio && m_audio->equalizer().isEnabled();
}

void SessionManager::setAudioEqEnabled(bool enabled)
{
    if (!m_audio || m_audio->equalizer().isEnabled() == enabled)
        return;
    m_audio->equalizer().setEnabled(enabled);
    emit audioEqChanged();
}

int SessionManager::audioEqBandCount() const
{
    return dsp::ParametricEq::kBands;
}

// ── Il blocco «Plugin» (SPEC-005 §4.5) ──────────────────────────────────

bool SessionManager::pluginHostAvailable() const
{
    return plugins::PluginBridge::hostAvailable();
}

bool SessionManager::pluginEnabled() const
{
    return m_tx && m_tx->pluginHost().isEnabled();
}

void SessionManager::setPluginEnabled(bool enabled)
{
    if (!m_tx || pluginEnabled() == enabled)
        return;
    QMetaObject::invokeMethod(m_tx, [this, enabled] { m_tx->setPluginEnabled(enabled); });
}

QString SessionManager::pluginName() const
{
    return m_tx ? m_tx->pluginHost().loadedName() : QString();
}

QString SessionManager::pluginPath() const
{
    return m_tx ? m_tx->pluginHost().loadedPath() : QString();
}

QString SessionManager::pluginTrouble() const
{
    return m_tx ? m_tx->pluginHost().lastError() : QString();
}

QVariantList SessionManager::pluginParameters() const
{
    QVariantList out;
    if (!m_tx)
        return out;
    for (const plugins::PluginParameter &p : m_tx->pluginHost().parameters()) {
        out.append(QVariantMap{{QStringLiteral("index"), p.index},
                               {QStringLiteral("name"), p.name},
                               {QStringLiteral("unit"), p.unit},
                               {QStringLiteral("value"), p.value}});
    }
    return out;
}

void SessionManager::scanPlugins()
{
    if (!m_tx || m_pluginScanning)
        return;
    m_pluginScanning = true;
    emit pluginListChanged();
    QMetaObject::invokeMethod(m_tx, [this] { m_tx->scanPlugins(); });
}

void SessionManager::loadPlugin(const QString &path)
{
    if (!m_tx)
        return;
    QMetaObject::invokeMethod(m_tx, [this, path] { m_tx->loadPlugin(path); });
}

void SessionManager::setPluginParameter(int index, double value)
{
    if (!m_tx)
        return;
    QMetaObject::invokeMethod(m_tx, [this, index, value] {
        m_tx->setPluginParameter(index, value);
    });
}

// ── I profili della catena di trasmissione (SPEC-005 §4.4) ──────────────

int SessionManager::txProfile() const
{
    return m_txProfiles ? static_cast<int>(m_txProfiles->current())
                        : static_cast<int>(TxProfiles::Ragchew);
}

QString SessionManager::txProfileName() const
{
    return m_txProfiles ? TxProfiles::name(m_txProfiles->current()) : QString();
}

int SessionManager::ssbProfile() const
{
    return m_txProfiles ? static_cast<int>(m_txProfiles->ssbProfile())
                        : static_cast<int>(TxProfiles::Ragchew);
}

void SessionManager::setSsbProfile(int profile)
{
    if (!m_txProfiles || m_txProfiles->ssbProfile() == profile)
        return;

    // Prima di cambiare voce si salva quella che si sta lasciando, altrimenti
    // mezz'ora di regolazioni sparisce senza che nessuno lo dica.
    captureTxProfile();
    m_txProfiles->setSsbProfile(static_cast<TxProfiles::Profile>(profile));
    m_txProfiles->save();
    syncTxProfileToMode();
}

bool SessionManager::txProfileLocked() const
{
    return m_txProfiles && m_txProfiles->current() == TxProfiles::Data;
}

void SessionManager::restoreTxProfile()
{
    if (!m_txProfiles)
        return;
    m_txProfiles->restoreDefaults(m_txProfiles->current());
    applyTxProfile(m_txProfiles->current());
    m_txProfiles->save();
}

void SessionManager::captureTxProfile()
{
    if (!m_txProfiles || !m_tx || m_applyingProfile)
        return;

    TxProfileState s;
    s.gateEnabled = m_tx->gate().isEnabled();
    s.gateThresholdDb = m_tx->gate().thresholdDb();
    s.levellerEnabled = m_tx->leveller().isEnabled();
    s.levellerTargetDb = m_tx->leveller().targetDb();
    s.micGainDb = m_micGainDb;
    s.compressionDb = m_txCompressionDb;
    s.eqEnabled = m_tx->equalizer().isEnabled();
    for (int i = 0; i < dsp::ParametricEq::kBands; ++i) {
        s.eq[static_cast<std::size_t>(i)] = {m_tx->equalizer().bandFrequency(i),
                                             m_tx->equalizer().bandGainDb(i),
                                             m_tx->equalizer().bandQ(i)};
    }
    s.cfcEnabled = m_tx->multiband().isEnabled();
    s.cfcPunch = m_tx->multiband().punch();
    s.limiterEnabled = m_tx->limiter().isEnabled();
    s.limiterCeilingDb = m_tx->limiter().ceilingDb();
    s.drive = m_txDrive;

    m_txProfiles->setState(m_txProfiles->current(), s);
}

void SessionManager::applyTxProfile(int profile)
{
    if (!m_txProfiles || !m_tx)
        return;

    const auto wanted = static_cast<TxProfiles::Profile>(profile);
    const TxProfileState &s = m_txProfiles->state(wanted);
    m_txProfiles->m_current = wanted;

    // La sicura: ognuno dei comandi qui sotto emette un segnale che rientra da
    // questa parte, e senza questa bandiera il profilo si riscriverebbe da sé
    // mentre lo si sta applicando.
    m_applyingProfile = true;

    m_tx->gate().setEnabled(s.gateEnabled);
    m_tx->gate().setThresholdDb(s.gateThresholdDb);
    m_tx->leveller().setEnabled(s.levellerEnabled);
    m_tx->leveller().setTargetDb(s.levellerTargetDb);
    setMicGainDb(s.micGainDb);
    setTxCompressionDb(s.compressionDb);
    m_tx->equalizer().setEnabled(s.eqEnabled);
    for (int i = 0; i < dsp::ParametricEq::kBands; ++i) {
        const auto &band = s.eq[static_cast<std::size_t>(i)];
        m_tx->equalizer().setBand(i, band.frequencyHz, band.gainDb, band.q);
    }
    m_tx->multiband().setEnabled(s.cfcEnabled);
    m_tx->multiband().setPunch(s.cfcPunch);
    m_tx->limiter().setEnabled(s.limiterEnabled);
    m_tx->limiter().setCeilingDb(s.limiterCeilingDb);
    setTxDrive(s.drive);

    m_applyingProfile = false;

    emit dynamicsChanged();
    emit cfcChanged();
    emit txEqChanged();
    emit txProfileChanged();
    emit txChanged();
}

void SessionManager::syncTxProfileToMode()
{
    if (!m_txProfiles)
        return;

    const ChannelEntry *entry = m_channels.at(m_channels.currentIndex());
    const DemodMode mode = entry ? entry->settings.mode : DemodMode::Usb;
    const auto wanted = m_txProfiles->profileForMode(mode);
    if (wanted == m_txProfiles->current()) {
        emit txProfileChanged();
        return;
    }

    // Si esce da un profilo salvandolo. È la regola che rende i profili una
    // memoria invece di una tassa: uno regola la propria voce in SSB, prova un
    // FT8, torna in SSB e ritrova quello che aveva lasciato.
    captureTxProfile();
    m_txProfiles->save();
    applyTxProfile(static_cast<int>(wanted));

    qCInfo(dsdrCore) << "TX: profilo" << TxProfiles::name(wanted);
}

bool SessionManager::txEqEnabled() const
{
    return m_tx && m_tx->equalizer().isEnabled();
}

void SessionManager::setTxEqEnabled(bool enabled)
{
    if (!m_tx || m_tx->equalizer().isEnabled() == enabled)
        return;
    m_tx->equalizer().setEnabled(enabled);
    emit txEqChanged();
}

int SessionManager::txEqBandCount() const
{
    return dsp::ParametricEq::kBands;
}

void SessionManager::setTxEqBand(int index, double frequencyHz, double gainDb, double q)
{
    if (!m_tx)
        return;
    m_tx->equalizer().setBand(index, frequencyHz, gainDb, q);
    emit txEqChanged();
}

double SessionManager::txEqFrequency(int index) const
{
    return m_tx ? m_tx->equalizer().bandFrequency(index) : 0.0;
}

double SessionManager::txEqGainDb(int index) const
{
    return m_tx ? m_tx->equalizer().bandGainDb(index) : 0.0;
}

double SessionManager::txEqQ(int index) const
{
    return m_tx ? m_tx->equalizer().bandQ(index) : 1.0;
}

double SessionManager::txEqResponseDb(double frequencyHz) const
{
    return m_tx ? m_tx->equalizer().responseDb(frequencyHz) : 0.0;
}

void SessionManager::resetTxEq()
{
    if (!m_tx)
        return;
    m_tx->equalizer().reset();
    for (int i = 0; i < dsp::ParametricEq::kBands; ++i) {
        m_tx->equalizer().setBand(i, m_tx->equalizer().bandFrequency(i), 0.0,
                                  m_tx->equalizer().bandQ(i));
    }
    emit txEqChanged();
}

void SessionManager::setAudioEqBand(int index, double frequencyHz, double gainDb, double q)
{
    if (!m_audio)
        return;
    m_audio->equalizer().setBand(index, frequencyHz, gainDb, q);
    emit audioEqChanged();
}

double SessionManager::audioEqFrequency(int index) const
{
    return m_audio ? m_audio->equalizer().bandFrequency(index) : 0.0;
}

double SessionManager::audioEqGainDb(int index) const
{
    return m_audio ? m_audio->equalizer().bandGainDb(index) : 0.0;
}

double SessionManager::audioEqQ(int index) const
{
    return m_audio ? m_audio->equalizer().bandQ(index) : 1.0;
}

double SessionManager::audioEqResponseDb(double frequencyHz) const
{
    return m_audio ? m_audio->equalizer().responseDb(frequencyHz) : 0.0;
}

void SessionManager::resetAudioEq()
{
    if (!m_audio)
        return;
    for (int band = 0; band < dsp::ParametricEq::kBands; ++band) {
        m_audio->equalizer().setBand(band, m_audio->equalizer().bandFrequency(band), 0.0,
                                     m_audio->equalizer().bandQ(band));
    }
    emit audioEqChanged();
}

QVariantList SessionManager::audioWaveform(int points, double spanMs, bool trigger)
{
    QVariantList out;
    points = std::clamp(points, 16, 4096);

    dsp::SpscRing<float> *ring = m_engine ? m_engine->audioScopeRing() : nullptr;
    if (!ring)
        return out;

    // La finestra di lavoro è fissa e larga: dentro ci sta la base dei tempi
    // più lunga che si possa chiedere, e resta spazio per cercarci l'aggancio.
    // Farla dipendere dalla base dei tempi vorrebbe dire riallocarla ogni
    // volta che si muove un cursore.
    constexpr std::size_t kWindow = 8192;   // ≈170 ms a 48 kHz
    if (m_scopeWindow.size() != kWindow)
        m_scopeWindow.assign(kWindow, 0.0f);

    // Si svuota tutto quello che c'è: chi guarda vede l'ultimo istante, non la
    // storia, e lasciare campioni nel ring vorrebbe dire disegnare in ritardo
    // crescente.
    const std::size_t available = ring->available();
    if (available > 0) {
        m_scopeScratch.resize(available);
        const std::size_t read = ring->read(m_scopeScratch.data(), available);
        if (read >= kWindow) {
            // Più campioni della finestra: si tiene la coda, che è l'adesso.
            std::copy(m_scopeScratch.end() - static_cast<long>(kWindow),
                      m_scopeScratch.end(), m_scopeWindow.begin());
        } else if (read > 0) {
            // Si fa scorrere la finestra: il vecchio esce da sinistra.
            std::move(m_scopeWindow.begin() + static_cast<long>(read), m_scopeWindow.end(),
                      m_scopeWindow.begin());
            std::copy_n(m_scopeScratch.begin(), read,
                        m_scopeWindow.end() - static_cast<long>(read));
        }
    }

    // ── La base dei tempi ────────────────────────────────────────────────
    const double rate = static_cast<double>(kInternalAudioRate);
    const auto span = static_cast<std::size_t>(
        std::clamp(spanMs * rate / 1000.0, 32.0, static_cast<double>(kWindow / 2)));

    // ── L'aggancio ───────────────────────────────────────────────────────
    //
    // La prima salita per lo zero, cercata dalla fine verso l'inizio: si vuole
    // il tratto più recente che si possa mostrare intero. Su un segnale
    // periodico la traccia sta ferma; senza, scivola di lato a ogni fotogramma
    // e una sinusoide è indistinguibile da del rumore.
    //
    // Non trovandola si mostra la coda: meglio una traccia che scivola di una
    // che non c'è. È il caso del rumore, dove un aggancio non esiste per
    // definizione — e infatti lì non serve.
    std::size_t start = kWindow - span;
    if (trigger) {
        for (std::size_t i = kWindow - span; i > 1; --i) {
            if (m_scopeWindow[i - 1] < 0.0f && m_scopeWindow[i] >= 0.0f) {
                start = i;
                break;
            }
        }
    }

    // ── La riduzione ─────────────────────────────────────────────────────
    out.reserve(points);
    if (span <= static_cast<std::size_t>(points)) {
        // Meno campioni che punti: si disegnano tutti, uno per uno. Inventarne
        // altri per riempire i punti chiesti sarebbe disegnare campioni che
        // non sono stati misurati.
        for (std::size_t i = 0; i < span; ++i)
            out.append(static_cast<double>(m_scopeWindow[start + i]));
        return out;
    }

    const std::size_t group = span / static_cast<std::size_t>(points);
    for (int i = 0; i < points; ++i) {
        const std::size_t from = start + static_cast<std::size_t>(i) * group;
        float strongest = 0.0f;
        for (std::size_t j = from; j < from + group && j < m_scopeWindow.size(); ++j) {
            if (std::abs(m_scopeWindow[j]) > std::abs(strongest))
                strongest = m_scopeWindow[j];
        }
        out.append(static_cast<double>(strongest));
    }
    return out;
}

void SessionManager::setStatus(const QString &message)
{
    if (m_statusMessage == message)
        return;
    m_statusMessage = message;
    emit statusMessageChanged();
}

void SessionManager::setDiscovering(bool discovering)
{
    if (m_discovering == discovering)
        return;
    m_discovering = discovering;
    emit discoveringChanged();
}

void SessionManager::teardownBackend()
{
    if (!m_backend)
        return;
    m_backend->close();
    m_backend->deleteLater();
    m_backend = nullptr;
}

void SessionManager::selectBackend(const QString &backendId)
{
    if (m_shutdownPending) return;
    if (m_backendId == backendId && m_backend)
        return;

    // La discovery può essere asincrona. Se si cambia sorgente mentre quella
    // precedente è ancora in corso, il vecchio backend viene distrutto e non
    // potrà più emettere discoveryFinished(). Senza questo reset la UI resta
    // per sempre su «Ricerca…» e non avvia mai la scansione del nuovo backend.
    if (m_backend && m_discovering)
        m_backend->stopDiscovery();
    setDiscovering(false);

    disconnectDevice();
    teardownBackend();
    m_devices.clear();

    m_backend = hal::BackendRegistry::instance().create(backendId, this);
    if (!m_backend) {
        m_backendId.clear();
        setStatus(tr("Backend «%1» non disponibile in questa build.").arg(backendId));
        emit backendChanged();
        return;
    }

    m_backendId = backendId;
    m_capabilities.setCapabilities(m_backend->capabilities());
    const hal::BackendCapabilities &caps = m_capabilities.raw();
    qCInfo(dsdrCore) << "backend selezionato:" << backendId
                     << "display:" << m_backend->displayName()
                     << "clientDemod:" << (caps.demod == DspLocation::Client)
                     << "clientAgc:" << (caps.agc == DspLocation::Client)
                     << "sample rates:" << caps.sampleRates;

    connect(m_backend, &hal::IRadioBackend::deviceFound, this,
            [this](const hal::DeviceDescriptor &device) { if (m_shutdownPending) return;
                qCDebug(dsdrCore) << "device trovato:" << device.displayName
                                  << "id:" << device.deviceId
                                  << "backend:" << device.backendId;
                m_devices.addDevice(device);
            });

    connect(m_backend, &hal::IRadioBackend::discoveryFinished, this, [this] { if (m_shutdownPending) return;
        qCInfo(dsdrCore) << "discovery terminata, device:" << m_devices.rowCount();
        setDiscovering(false);
        setStatus(m_devices.rowCount() > 0
                      ? tr("%1 device trovati.").arg(m_devices.rowCount())
                      : tr("Nessun device trovato."));
    });

    connect(m_backend, &hal::IRadioBackend::capabilitiesChanged, this,
            [this] { if (m_shutdownPending) return; m_capabilities.setCapabilities(m_backend->capabilities()); });

    connect(m_backend, &hal::IRadioBackend::errorOccurred, this, &SessionManager::onBackendError);

    connect(m_backend, &hal::IRadioBackend::pttChanged, this, [this](bool transmit) { if (m_shutdownPending) return;
        if (transmit && m_priorityScan)
            stopScan();
        if (m_transmitting == transmit)
            return;
        m_transmitting = transmit;
        emit transmittingChanged();
    });

    connect(m_backend, &hal::IRadioBackend::centerFrequencyChanged, this, [this](qint64 hz) { if (m_shutdownPending) return;
        if (m_centerFrequency == hz)
            return;
        m_centerFrequency = hz;
        if (m_engine)
            m_engine->setCenterFrequency(hz);

        if (!m_capabilities.clientDemod() || m_capabilities.raw().vfoFollowsRadio) {
            // Con una radio tradizionale il canale **è** il VFO: la passata si
            // sposta insieme a lui, e un canale che restasse alla vecchia
            // frequenza finirebbe fuori da ciò che la radio consegna — cioè
            // muto. Il VFO l'ha girato l'operatore sulla radio, e la nostra
            // idea di dove stiamo lo segue.
            for (int row = 0; row < m_channels.rowCount(); ++row) {
                if (ChannelEntry *entry = m_channels.mutableAt(row)) {
                    entry->frequencyHz = hz;
                    m_channels.entryChanged(row, {ChannelModel::FrequencyRole});
                }
            }
        }

        refreshChannelOffsets();
        emit centerFrequencyChanged();
    });

    // Un SDR++ Server annuncia la sua frequenza di campionamento dopo la
    // connessione. Il DSP deve seguire il rate effettivo, non restare su
    // quello provvisorio della schermata di discovery.
    connect(m_backend, &hal::IRadioBackend::sampleRateChanged, this, [this](double rate) {
        if (m_shutdownPending) return;
        if (!(rate > 0.0) || qFuzzyCompare(m_sampleRate, rate))
            return;
        m_sampleRate = rate;
        if (m_engine) {
            const bool waitForInitialChannel = m_channels.rowCount() == 0;
            if (m_capabilities.clientDemod()) {
                m_engine->setSource(m_backend->iqStream(), m_sampleRate, m_centerFrequency,
                                    waitForInitialChannel);
            } else {
                m_engine->setAudioSource(m_backend->audioStream(kInvalidChannel),
                                         m_sampleRate, m_centerFrequency, waitForInitialChannel);
            }
        }
        qCInfo(dsdrCore) << "sample rate aggiornato dal backend:" << rate;
        emit sampleRateChanged();
    });

    connect(m_backend, &hal::IRadioBackend::receiverStateChanged, this,
            [this](qint64 frequencyHz, DemodMode mode) { if (m_shutdownPending) return;
                // Il centro viene notificato anche separatamente. Qui si
                // allinea il modo, che e' parte della posizione operativa
                // del VFO e determina sia la catena DSP sia il lato IF.
                if (!m_capabilities.raw().vfoFollowsRadio)
                    return;

                const bool previous = m_applyingReceiverState;
                m_applyingReceiverState = true;
                for (int row = 0; row < m_channels.rowCount(); ++row) {
                    if (frequencyHz > 0) {
                        if (ChannelEntry *entry = m_channels.mutableAt(row)) {
                            if (entry->frequencyHz != frequencyHz) {
                                entry->frequencyHz = frequencyHz;
                                m_channels.entryChanged(row,
                                                        {ChannelModel::FrequencyRole});
                            }
                        }
                    }
                    setChannelMode(row, static_cast<int>(mode));
                }
                m_applyingReceiverState = previous;
                refreshChannelOffsets();
            });

    // Le misure di trasmissione. Il seam le porta da sempre; fin qui non le
    // raccoglieva nessuno, e i campi di `MeterFrame` finivano nel vuoto.
    //
    // La potenza riflessa non si misura: si ricava dal ROS, perché è lo stesso
    // numero detto in due modi. Un backend che misurasse davvero le due
    // potenze separate darebbe un ROS coerente con esse, quindi il conto
    // torna lo stesso; ricavarla evita di dover aggiungere un campo che
    // nessuno riempirebbe.
    connect(m_backend, &hal::IRadioBackend::meterUpdate, this,
            [this](const hal::MeterFrame &meters) { if (m_shutdownPending) return;
                const double swr = meters.swr >= 1.0 ? meters.swr : 1.0;
                const double forward = meters.powerWatt >= 0.0 ? meters.powerWatt : 0.0;
                const double rho = (swr - 1.0) / (swr + 1.0);
                const double reflected = forward * rho * rho;

                // Una radio che tace sulla potenza manda `powerWatt` a zero, e
                // zero watt e «non lo so» su un wattmetro sono cose opposte:
                // il primo si mostra, il secondo si dichiara. Basta una misura
                // sopra lo zero perché lo strumento si accenda per la sessione
                // — dopo, uno zero è una misura come le altre.
                const bool available = m_txMetersAvailable || forward > 0.0;

                // Un decimo di watt e un centesimo di ROS: sotto quella soglia
                // nessuno strumento mostrerebbe una differenza, e ogni frame
                // audio porta qui una misura — sarebbero decine di risvegli al
                // secondo del motore QML per ridisegnare lo stesso quadro.
                if (available == m_txMetersAvailable
                    && std::abs(forward - m_txForwardWatt) < 0.1
                    && std::abs(swr - m_txSwr) < 0.01)
                    return;

                m_txMetersAvailable = available;
                m_txForwardWatt = forward;
                m_txReflectedWatt = reflected;
                m_txSwr = swr;
                emit txMetersChanged();
            });

    // I frame attraversano i thread: connessione queued verso il DSP, che
    // legge poi i campioni dal ring (§4.1). Si collegano entrambi i versi —
    // IQ e audio — perché quale dei due arrivi dipende dal backend, e un
    // backend che li emettesse tutti e due sarebbe comunque coerente: il
    // motore consuma solo il ring che gli è stato agganciato. La chiamata è
    // diretta ma il relativo slot non fa DSP sul thread del backend: coalesce
    // una sola continuazione thread-safe nel motore. Una QueuedConnection per
    // frame saturerebbe invece la coda del DSP prima dei comandi addChannel,
    // filtro e moduli IQ sulle CPU ARM più lente.
    connect(m_backend, &hal::IRadioBackend::iqFrameReady,
            m_engine, &DspEngine::onIqFrameReady, Qt::DirectConnection);
    connect(m_backend, &hal::IRadioBackend::audioFrameReady,
            m_engine, &DspEngine::onAudioFrameReady, Qt::DirectConnection);

    emit backendChanged();
    setStatus(tr("Backend attivo: %1").arg(backendName()));
}

void SessionManager::onBackendError(const hal::BackendError &error)
{
    if (m_shutdownPending) return;
    qCWarning(dsdrCore) << "backend error:" << error.message << error.detail;
    setStatus(error.message);
    emit errorReported(error.message, error.fatal);

    if (error.fatal)
        disconnectDevice();
}

void SessionManager::scoutNetwork(int seconds)
{
    m_networkRadios.clear();
    emit networkRadiosChanged();
    setStatus(tr("Cerco radio in rete…"));
    m_scout->start(seconds);
    emit networkRadiosChanged();
}

bool SessionManager::streamOverNetwork() const
{
    if (!m_backend || !m_connected)
        return false;

    // I nomi dei transport li scelgono i backend, e sono quelli: `net` per il
    // CAT via rigctl, `tcp` per rtl_tcp e SpyServer, `udp` per Hermes. Gli
    // altri — `usb`, `soapy`, `file`, `synthetic` — non passano da nessuna
    // rete, e per loro la misura non ha niente da dire.
    static const QStringList networked = {QStringLiteral("net"), QStringLiteral("tcp"),
                                          QStringLiteral("udp")};
    return networked.contains(m_backend->currentDevice().transport);
}

void SessionManager::probeNetworkRadio(const QString &address)
{
    // Qui non si sa che radio sia, e non è una mancanza: chiedere a un
    // indirizzo di raccontarsi è conoscenza di protocollo, e quella vive nella
    // HAL (CONSTITUTION §4). Da questa parte arriva una frase da mostrare,
    // oppure il motivo per cui non è arrivata.
    setStatus(tr("Provo il collegamento con %1…").arg(address));
    m_scout->describe(address);
}

bool SessionManager::scoutingNetwork() const
{
    return m_scout && m_scout->isScanning();
}

void SessionManager::startDiscovery()
{
    if (!m_backend) {
        setStatus(tr("Nessun backend selezionato."));
        return;
    }
    m_devices.clear();
    setDiscovering(true);
    setStatus(tr("Ricerca device in corso…"));
    qCInfo(dsdrCore) << "avvio discovery backend:" << m_backend->backendId();
    m_backend->startDiscovery();
}

void SessionManager::connectToDevice(int deviceRow)
{
    if (m_shutdownPending) return;
    if (!m_backend)
        return;

    const hal::DeviceDescriptor *device = m_devices.at(deviceRow);
    if (!device) {
        setStatus(tr("Device non valido."));
        return;
    }

    disconnectDevice();

    qCInfo(dsdrCore) << "apertura device:" << device->displayName
                     << "id:" << device->deviceId;
    m_backend->open(*device);
    if (!m_backend->isOpen()) {
        setStatus(tr("Apertura di %1 fallita.").arg(device->displayName));
        return;
    }

    m_capabilities.setCapabilities(m_backend->capabilities());
    m_deviceName = device->displayName;
    m_centerFrequency = m_backend->centerFrequency();
    m_sampleRate = m_backend->sampleRate();

    // Da dove arriva il segnale lo dice la capability, non l'identità del
    // backend: chi demodula a bordo consegna audio, e il motore lo tratta
    // ricostruendone il segnale analitico — da lì in poi è banda base come
    // qualunque altra (SPEC-004 §2).
    const bool waitForInitialChannel = m_channels.rowCount() == 0;
    if (m_capabilities.clientDemod()) {
        m_engine->setSource(m_backend->iqStream(), m_sampleRate, m_centerFrequency,
                            waitForInitialChannel);
    } else {
        m_engine->setAudioSource(m_backend->audioStream(kInvalidChannel),
                                 m_sampleRate, m_centerFrequency, waitForInitialChannel);
    }

    // Il motore TX riceve il ring del backend, non il backend: sopra la HAL
    // nessuno conosce il tipo concreto della radio, e il seam resta stretto
    // anche nel verso opposto.
    if (m_capabilities.canTransmit()) {
        hal::SampleRing *txRing = m_backend->txStream();
        // Chi demodula a bordo modula a bordo, e da noi vuole audio: la
        // catena si accorcia da sé. La distinzione la fa la capability, non
        // l'identità del backend — sopra la HAL nessuno sa che radio sia.
        const bool deviceModulates = !m_capabilities.clientModulation();
        const double rate = deviceModulates ? kInternalAudioRate : m_sampleRate;
        const auto domain = deviceModulates ? TxEngine::Domain::Audio
                                            : TxEngine::Domain::Baseband;
        // Verso una radio si parte bassi. Il fondo scala di un convertitore è
        // il livello giusto per un SDR — è lì che sta la dinamica — ma
        // l'ingresso DATA di un ricetrasmettitore vuole un decimo di quello:
        // spinto al massimo fa lavorare l'ALC in permanenza, e quello che esce
        // in aria è largo il doppio di quanto dovrebbe. Il valore resta
        // regolabile: è un punto di partenza, non un limite.
        if (deviceModulates && qFuzzyCompare(m_txDrive, kDefaultTxDrive))
            setTxDrive(0.25);

        QMetaObject::invokeMethod(m_tx, [this, txRing, rate, domain] {
            m_tx->attach(txRing, rate, domain);
        });
        pushTxConfig();
    }
    // L'audio esce dal ring del worker neurale, non da quello del DSP: il
    // worker sta sempre in mezzo, e da spento copia soltanto.
    m_neural->setSource(m_engine->audioRing(), kAudioChannelCount);
    // ── Il grafo dell'audio (SPEC-003 §8.3) ─────────────────────────────
    //
    // Non trasporta campioni: decide quali collegamenti abbiano diritto di
    // esistere. L'uscita della riduzione neurale porta l'etichetta `EarOnly`,
    // e il grafo rifiuta di portarla altrove — alla costruzione, dove chi
    // scrive il collegamento lo vede subito.
    m_audioGraph.clear();
    QString refusal;

    const audio::AudioNode neuralOut{QStringLiteral("riduzione neurale"),
                                     audio::AudioTag::EarOnly,
                                     m_neural->outputRing()};
    if (!m_audioGraph.connect(neuralOut, audio::AudioSink::Ear, &refusal))
        qCWarning(dsdrCore) << "audio:" << refusal;

    // La registrazione audio prende il mix **prima** della rete: il tap è
    // dentro il DSP Engine, e per costruzione registra il lineare. È il
    // motivo per cui il sidecar non deve dichiarare `nr_neural`.
    const audio::AudioNode dspMix{QStringLiteral("mix del DSP"),
                                  audio::AudioTag::Clean,
                                  m_engine->audioRing()};
    m_audioGraph.connect(dspMix, audio::AudioSink::AudioRecorder);
    if (m_networkAudio.isActive()) {
        m_audioGraph.connect(dspMix, audio::AudioSink::NetworkStream);
        m_engine->setNetworkAudioSink(&m_networkAudio);
    }

    const bool audioStarted = m_audio->start(m_neural->outputRing());
    qCInfo(dsdrCore) << "device pronto:" << m_deviceName
                     << "center:" << m_centerFrequency
                     << "sample rate:" << m_sampleRate
                     << "audio active:" << audioStarted;

    m_connected = true;
    emit connectionChanged();
    emit centerFrequencyChanged();
    emit sampleRateChanged();

    // Un canale pronto all'uso: aprire la radio e non sentire nulla sarebbe
    // un pessimo primo secondo di esperienza.
    if (m_channels.rowCount() == 0)
        addChannel(m_centerFrequency);

    setStatus(tr("Connesso a %1").arg(m_deviceName));
}

void SessionManager::disconnectDevice()
{
    stopScan();

    // Un cambio backend o una chiusura provocata da errore non deve lasciare
    // il PTT logico acceso. Se il backend è ancora in TX, lo riportiamo in RX
    // prima di chiudere il device; poi sincronizziamo sempre la proprietà QML.
    if (m_backend && m_backend->ptt())
        m_backend->setPtt(false);
    if (m_transmitting) {
        m_transmitting = false;
        emit transmittingChanged();
    }
    if (!m_connected)
        return;

    // Una registrazione aperta va chiusa correttamente: il file resterebbe
    // senza dimensioni valide nell'intestazione.
    stopRecording();
    stopAudioRecording();
    stopNetworkAudio();

    // Le misure di potenza appartengono alla radio che se ne va. Lasciarle
    // ferme sull'ultimo valore letto darebbe uno strumento che indica watt
    // che nessuno sta più trasmettendo.
    if (m_txMetersAvailable || m_txForwardWatt != 0.0) {
        m_txMetersAvailable = false;
        m_txForwardWatt = 0.0;
        m_txReflectedWatt = 0.0;
        m_txSwr = 1.0;
        emit txMetersChanged();
    }

    m_audio->stop();
    m_mic->stop();
    QMetaObject::invokeMethod(m_tx, [this] { m_tx->detach(); });
    if (m_engine)
        m_engine->clearSource();

    if (m_backend) {
        for (int row = m_channels.rowCount() - 1; row >= 0; --row) {
            if (const ChannelEntry *entry = m_channels.at(row))
                m_backend->destroyRxChannel(entry->id);
        }
        if (!m_deferBackendClose) m_backend->close();
    }

    if (m_engine) {
        for (int row = 0; row < m_channels.rowCount(); ++row) {
            if (const ChannelEntry *entry = m_channels.at(row))
                QMetaObject::invokeMethod(m_engine, "removeChannel", Qt::QueuedConnection,
                                          Q_ARG(dsdr::ChannelId, entry->id));
        }
    }

    m_channels.clear();
    m_connected = false;
    m_deviceName.clear();
    emit connectionChanged();
    setStatus(tr("Disconnesso."));
}

bool SessionManager::startScan(qint64 startHz, qint64 endHz, qint64 stepHz, int dwellMs)
{
    if (!m_connected || m_channels.rowCount() == 0)
        return false;
    if (startHz > endHz)
        std::swap(startHz, endHz);
    stepHz = std::abs(stepHz);
    if (stepHz <= 0 || startHz == endHz)
        return false;

    stopScan();
    m_priorityScan = false;
    m_scanRow = m_channels.currentIndex();
    if (m_scanRow < 0)
        m_scanRow = 0;
    m_scanFrequency = startHz;
    m_scanEnd = endHz;
    m_scanStep = stepHz;
    m_scanLastHit = -1;
    m_scanThresholdDb = -75.0;
    m_scanResults.clear();
    emit scanResultsChanged();

    m_scanning = true;
    emit scanningChanged();
    setChannelFrequency(m_scanRow, m_scanFrequency);
    m_scanTimer.start(std::clamp(dwellMs, 150, 5000));
    setStatus(tr("Scansione in corso: %1–%2 Hz…").arg(startHz).arg(endHz));
    qCInfo(dsdrCore) << "scanner avviato:" << startHz << endHz
                     << "passo" << stepHz << "dwell" << m_scanTimer.interval() << "ms";
    return true;
}

qint64 SessionManager::currentChannelFrequency() const
{
    const auto *entry = m_channels.at(m_channels.currentIndex());
    return entry ? entry->frequencyHz : 0;
}

bool SessionManager::startPriorityScan(qint64 startHz, qint64 endHz, qint64 stepHz,
                                       qint64 priorityHz, int dwellMs, double thresholdDb)
{
    if (m_transmitting || startHz <= 0 || endHz <= 0 || priorityHz <= 0 || stepHz <= 0
        || !std::isfinite(thresholdDb) || thresholdDb < -140.0 || thresholdDb > 0.0)
        return false;
    const qint64 minimum = m_capabilities.minFrequency();
    const qint64 maximum = m_capabilities.maxFrequency();
    if (maximum > minimum
        && (startHz < minimum || startHz > maximum || endHz < minimum || endHz > maximum
            || priorityHz < minimum || priorityHz > maximum))
        return false;
    if (!startScan(startHz, endHz, stepHz, dwellMs))
        return false;
    m_priorityScan = true;
    m_scanStart = std::min(startHz, endHz);
    m_scanPriority = priorityHz;
    m_scanThresholdDb = thresholdDb;
    m_scanProbe = false;
    m_scanHolding = false;
    m_scanClock.start();
    m_scanTunedAt = m_scanLastStrongAt = m_scanLastProbeAt = 0;
    m_priorityScanState = tr("Scansione");
    emit priorityScanStateChanged();
    emit scanningChanged();
    return true;
}

void SessionManager::stopScan()
{
    if (!m_scanning && !m_scanTimer.isActive())
        return;
    m_scanTimer.stop();
    m_scanning = false;
    m_priorityScan = false;
    m_priorityScanState.clear();
    emit priorityScanStateChanged();
    m_scanRow = -1;
    emit scanningChanged();
    qCInfo(dsdrCore) << "scanner arrestato, risultati:" << m_scanResults.size();
}

void SessionManager::advanceScan()
{
    if (!m_scanning)
        return;

    if (m_priorityScan) {
        if (!m_channels.at(m_scanRow)) {
            stopScan();
            return;
        }
        const qint64 now = m_scanClock.elapsed();
        const auto tune = [this, now](qint64 hz) {
            m_scanFrequency = hz;
            m_scanLastHit = -1;
            m_scanTunedAt = now;
            m_scanInternalTune = true;
            setChannelFrequency(m_scanRow, hz);
            m_scanInternalTune = false;
        };
        const auto state = [this](const QString &value) {
            if (m_priorityScanState != value) {
                m_priorityScanState = value;
                emit priorityScanStateChanged();
            }
        };
        if (m_scanProbe) {
            m_scanProbe = false;
            if (m_scanProbeSawSignal) {
                m_scanHolding = true;
                m_scanLastStrongAt = now;
                state(tr("Ascolto prioritario"));
            } else {
                m_scanHolding = m_scanResumeHolding;
                m_scanLastStrongAt = now;
                tune(m_scanResumeFrequency);
                state(m_scanHolding ? tr("Ascolto segnale") : tr("Scansione"));
            }
            return;
        }
        if (m_scanFrequency != m_scanPriority && now - m_scanLastProbeAt >= 2000) {
            m_scanResumeFrequency = m_scanFrequency;
            m_scanResumeHolding = m_scanHolding;
            m_scanProbe = true;
            m_scanProbeSawSignal = false;
            m_scanLastProbeAt = now;
            tune(m_scanPriority);
            state(tr("Controllo priorità"));
            return;
        }
        if (m_scanHolding && now - m_scanLastStrongAt < 1000)
            return;
        m_scanHolding = false;
        state(tr("Scansione"));
        const qint64 next = m_scanFrequency >= m_scanStart && m_scanFrequency <= m_scanEnd
                            && m_scanStep <= m_scanEnd - m_scanFrequency
            ? m_scanFrequency + m_scanStep : m_scanStart;
        tune(next);
        return;
    }

    const qint64 next = m_scanFrequency + m_scanStep;
    if (next > m_scanEnd) {
        m_scanTimer.stop();
        m_scanning = false;
        m_scanRow = -1;
        emit scanningChanged();
        setStatus(tr("Scansione completata: %1 segnali trovati.").arg(m_scanResults.size()));
        qCInfo(dsdrCore) << "scanner completato, risultati:" << m_scanResults.size();
        return;
    }

    m_scanFrequency = next;
    m_scanLastHit = -1;
    setChannelFrequency(m_scanRow, m_scanFrequency);
}

bool SessionManager::startRigctl(int port)
{
    if (port < 1 || port > 65535)
        return false;
    if (m_rigctlServer.isListening() && m_rigctlServer.serverPort() == port)
        return true;
    if (m_rigctlServer.isListening())
        stopRigctl();

    if (!m_rigctlServer.listen(QHostAddress::LocalHost, static_cast<quint16>(port))) {
        qCWarning(dsdrCore) << "rigctl: impossibile aprire la porta" << port
                            << m_rigctlServer.errorString();
        emit rigctlChanged();
        return false;
    }
    // La porta che ci siamo presi la dichiariamo al processo.
    //
    // È la stessa su cui ascolta `rigctld`, e il backend audiorig la sonda per
    // trovare un demone hamlib: senza questa riga si connette a noi. La sonda
    // se ne accorge — pretende una risposta a `dump_caps`, che qui non c'è —
    // ma è lavoro sprecato e nel log compare un client che non esiste.
    //
    // Un canale laterale, sì. La HAL non può chiedere niente al core
    // (CONSTITUTION §4) e questo non è un dato del seam: è «questa porta di
    // questo processo è già presa», che è esattamente il genere di cosa che un
    // ambiente comunica. È la stessa via di DSDR_RIGCTLD, che il backend legge
    // per sapere dove cercare.
    qputenv("DSDR_RIGCTL_SERVER_PORT",
            QByteArray::number(m_rigctlServer.serverPort()));

    qCInfo(dsdrCore) << "rigctl: server locale in ascolto su 127.0.0.1:"
                     << m_rigctlServer.serverPort();
    emit rigctlChanged();
    return true;
}

void SessionManager::stopRigctl()
{
    if (!m_rigctlServer.isListening())
        return;
    const auto sockets = m_rigctlServer.findChildren<QTcpSocket *>();
    for (QTcpSocket *socket : sockets) {
        socket->disconnectFromHost();
        socket->deleteLater();
    }
    m_rigctlServer.close();
    qunsetenv("DSDR_RIGCTL_SERVER_PORT");
    qCInfo(dsdrCore) << "rigctl: server arrestato";
    emit rigctlChanged();
}

// ── Server TCI ──────────────────────────────────────────────────────────

bool SessionManager::startTci(int port)
{
    // DSDR_TCI_PORT: `off` (o 0) per non aprirlo, oppure una o più porte
    // separate da virgola. DSDR_TCI_HOST: `any` per ascoltare su tutta la
    // rete invece che solo su questa macchina — una scelta da fare sapendolo,
    // perché chi si collega può passare in trasmissione.
    QList<quint16> ports;
    if (port > 0 && port <= 65535) {
        ports.append(static_cast<quint16>(port));
    } else {
        const QString configured = qEnvironmentVariable("DSDR_TCI_PORT").trimmed();
        if (configured.compare(QLatin1String("off"), Qt::CaseInsensitive) == 0
            || configured == QLatin1String("0")) {
            qCInfo(dsdrCore) << "TCI: server disattivato da DSDR_TCI_PORT";
            return false;
        }
        for (const QString &piece : configured.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            bool ok = false;
            const int value = piece.trimmed().toInt(&ok);
            if (ok && value > 0 && value <= 65535)
                ports.append(static_cast<quint16>(value));
        }
    }

    QHostAddress address(QHostAddress::LocalHost);
    const QString host = qEnvironmentVariable("DSDR_TCI_HOST").trimmed();
    if (host.compare(QLatin1String("any"), Qt::CaseInsensitive) == 0) {
        address = QHostAddress(QHostAddress::Any);
    } else if (!host.isEmpty()) {
        const QHostAddress parsed(host);
        if (!parsed.isNull())
            address = parsed;
    }
    if (ports.isEmpty()) {
        ports = {50001, 40001};
        // Decodium RX1 can use 50002 locally while a LAN audio stream uses
        // the same port on a different interface. Never add it on the LAN.
        if (address.isLoopback())
            ports.append(50002);
    }
    return m_tciServer.start(address, ports);
}

void SessionManager::stopTci()
{
    m_tciServer.stop();
}

QVariantList SessionManager::tciPorts() const
{
    QVariantList out;
    for (const int port : m_tciServer.ports())
        out.append(port);
    return out;
}

TciRadio::State SessionManager::tciState() const
{
    TciRadio::State s;
    const ChannelEntry *entry = m_channels.at(m_channels.currentIndex());
    s.running = m_connected && m_backend != nullptr;
    s.canTransmit = m_backend != nullptr && m_capabilities.canTransmit();
    s.transmitting = m_transmitting;
    s.ddsHz = m_centerFrequency;
    s.vfoHz = entry ? entry->frequencyHz : m_centerFrequency;
    if (entry) {
        s.mode = entry->settings.mode;
        s.filterLowHz = entry->settings.filterLowHz;
        s.filterHighHz = entry->settings.filterHighHz;
        s.signalDb = static_cast<double>(entry->signalDb);
    }
    s.minHz = m_capabilities.minFrequency();
    s.maxHz = m_capabilities.maxFrequency();
    s.sampleRate = m_sampleRate;
    s.drivePercent = static_cast<int>(std::lround(m_txDrive * 100.0));
    return s;
}

void SessionManager::tciSetVfo(qint64 hz)
{
    const int row = m_channels.currentIndex();
    if (row >= 0)
        setChannelFrequency(row, hz);
    else
        setCenterFrequency(hz);
}

void SessionManager::tciSetDds(qint64 hz)
{
    setCenterFrequency(hz);
}

void SessionManager::tciSetMode(DemodMode mode)
{
    const int row = m_channels.currentIndex();
    if (row >= 0)
        setChannelMode(row, static_cast<int>(mode));
}

void SessionManager::tciSetFilter(int lowHz, int highHz)
{
    const int row = m_channels.currentIndex();
    if (row >= 0)
        setChannelFilter(row, lowHz, highHz);
}

bool SessionManager::tciStartAudio(TciRadio::TxBuffer ring)
{
    const auto state = tciState();
    if (!state.running || !state.canTransmit || state.transmitting || m_tuning
        || m_shutdownPending || !m_backend->txStream() || m_backend->ptt()
        || !m_txThread->isRunning() || m_tx->isTransmitting()
        || state.mode == DemodMode::Cw || state.mode == DemodMode::Cwr)
        return false;
    if (m_priorityScan)
        stopScan();
    pushTxConfig();
    bool ready = false;
    // Confirm the source and modulation chain before requesting hardware PTT.
    QMetaObject::invokeMethod(m_tx, [this, ring, &ready] {
        m_tx->setDigitalSource(ring);
        m_tx->setTransmitting(true);
        ready = m_tx->isTransmitting();
        if (!ready)
            m_tx->setDigitalSource(nullptr);
    }, Qt::BlockingQueuedConnection);
    if (!ready)
        return false;
    m_backend->setPtt(true);
    emit txChanged();
    return true;
}

bool SessionManager::tciSetPtt(bool transmit)
{
    if (transmit && (!m_backend || !m_capabilities.canTransmit())) {
        qCWarning(dsdrCore) << "TCI: PTT richiesto ma il backend è solo RX";
        setStatus(tr("Questo device è solo in ricezione."));
        return false;
    }
    if (!m_backend)
        return true;
    setPtt(transmit);
    qCInfo(dsdrCore) << "TCI: PTT" << (transmit ? "ON" : "OFF");
    return true;
}

void SessionManager::tciSetDrive(int percent)
{
    setTxDrive(std::clamp(percent, 0, 100) / 100.0);
}

void SessionManager::handleRigctlLine(QTcpSocket *socket, const QByteArray &line)
{
    if (!socket)
        return;

    const QByteArray command = line.trimmed();
    const int row = m_channels.currentIndex();
    const ChannelEntry *entry = m_channels.at(row);
    const qint64 frequency = entry ? entry->frequencyHz : m_centerFrequency;

    if (command == "f" || command == "\\get_freq") {
        socket->write(QByteArray::number(frequency) + '\n');
        return;
    }
    if (command == "m" || command == "\\get_mode") {
        const DemodMode mode = entry ? entry->settings.mode : DemodMode::Usb;
        const int passband = entry
            ? std::abs(entry->settings.filterHighHz - entry->settings.filterLowHz)
            : 2400;
        socket->write(rigctlModeName(mode).toLatin1() + '\n'
                      + QByteArray::number(passband) + '\n');
        return;
    }
    if (command == "t") {
        socket->write(QByteArray::number(m_backend && m_backend->ptt() ? 1 : 0) + '\n');
        return;
    }
    if (command == "l AF") {
        socket->write(QByteArray::number(static_cast<double>(m_audio->volume()), 'f', 6)
                      + '\n');
        return;
    }
    if (command == "v" || command == "\\get_vfo") {
        socket->write("VFO\n");
        return;
    }
    if (command == "\\chk_vfo") {
        socket->write("CHKVFO 0\n");
        return;
    }
    if (command == "s") {
        socket->write("0\nVFOA\n");
        return;
    }
    if (command == "S") {
        socket->write("RPRT 0\n");
        return;
    }
    if (command == "q" || command == "\\quit") {
        socket->write("RPRT 0\n");
        socket->disconnectFromHost();
        return;
    }
    if (command == "\\dump_state") {
        socket->write("0\n" + QByteArray::number(frequency) + "\n"
                      + (entry ? rigctlModeName(entry->settings.mode).toLatin1()
                               : QByteArray("USB"))
                      + "\n");
        return;
    }
    if (command == "AOS" || command == "\\recorder_start") {
        const bool started = startAudioRecording();
        qCInfo(dsdrCore) << "rigctl: recorder audio" << (started ? "ON" : "rifiutato");
        socket->write(started ? "RPRT 0\n" : "RPRT -1\n");
        return;
    }
    if (command == "LOS" || command == "\\recorder_stop") {
        stopAudioRecording();
        qCInfo(dsdrCore) << "rigctl: recorder audio OFF";
        socket->write("RPRT 0\n");
        return;
    }

    const QList<QByteArray> parts = command.simplified().split(' ');
    if (parts.size() >= 2
        && (parts.at(0) == "F" || parts.at(0) == "\\set_freq")) {
        bool ok = false;
        const qint64 hz = parts.at(1).toLongLong(&ok);
        if (!ok || hz <= 0) {
            socket->write("RPRT -1\n");
            return;
        }
        if (row >= 0)
            setChannelFrequency(row, hz);
        else
            setCenterFrequency(hz);
        socket->write("RPRT 0\n");
        return;
    }

    if (parts.size() >= 2
        && (parts.at(0) == "M" || parts.at(0) == "\\set_mode")) {
        if (parts.at(1) == "?") {
            socket->write("WFM FM NFM SAM AM DSB USB LSB CW DIGU DIGL IQ RAW\n");
            return;
        }
        // Inizializzata anche se il ramo che la usa passa dalla conversione
        // riuscita: il compilatore non lo sa dimostrare, e una variabile che
        // «forse» ha un valore in un protocollo di rete non è una cosa da
        // lasciare al forse.
        DemodMode mode = DemodMode::Usb;
        if (!demodModeFromRigctl(QString::fromLatin1(parts.at(1)), mode) || row < 0) {
            socket->write("RPRT -1\n");
            return;
        }
        setChannelMode(row, static_cast<int>(mode));
        if (parts.size() >= 3) {
            bool ok = false;
            const int passband = parts.at(2).toInt(&ok);
            if (ok && passband > 0) {
                const int half = passband / 2;
                setChannelFilter(row, -half, half);
            }
        }
        socket->write("RPRT 0\n");
        return;
    }

    if (parts.size() >= 2
        && (parts.at(0) == "V" || parts.at(0) == "\\set_vfo")) {
        if (parts.at(1) == "?") {
            socket->write("VFO\n");
            return;
        }
        socket->write(parts.at(1) == "VFO" ? "RPRT 0\n" : "RPRT -1\n");
        return;
    }

    if (parts.size() >= 2 && parts.at(0) == "T") {
        bool ok = false;
        const int transmit = parts.at(1).toInt(&ok);
        if (!ok || (transmit != 0 && transmit != 1)) {
            socket->write("RPRT -1\n");
            return;
        }
        if (transmit != 0 && (!m_backend || !m_capabilities.canTransmit())) {
            qCWarning(dsdrCore) << "rigctl: PTT richiesto ma il backend è solo RX";
            setStatus(tr("Questo device è solo in ricezione."));
            socket->write("RPRT -4\n");
            return;
        }
        setPtt(transmit != 0);
        qCInfo(dsdrCore) << "rigctl: PTT" << (transmit != 0 ? "ON" : "OFF");
        socket->write("RPRT 0\n");
        return;
    }

    if (parts.size() >= 3 && parts.at(0) == "L"
        && parts.at(1).compare("AF", Qt::CaseInsensitive) == 0) {
        bool ok = false;
        const double volume = parts.at(2).toDouble(&ok);
        if (!ok || volume < 0.0 || volume > 1.0) {
            socket->write("RPRT -1\n");
            return;
        }
        m_audio->setVolume(static_cast<float>(volume));
        qCInfo(dsdrCore) << "rigctl: volume AF" << volume;
        socket->write("RPRT 0\n");
        return;
    }

    socket->write("RPRT -4\n");
}

void SessionManager::setCenterFrequency(qint64 hz)
{
    if (!m_backend || m_centerFrequency == hz)
        return;
    m_backend->setCenterFrequency(hz);
}

void SessionManager::setSampleRate(double rate)
{
    if (!m_backend || qFuzzyCompare(m_sampleRate, rate))
        return;

    m_backend->setSampleRate(rate);
    m_sampleRate = m_backend->sampleRate();
    qCInfo(dsdrCore) << "sample rate richiesto:" << rate << "effettivo:" << m_sampleRate;

    // Il worker del backend riparte con un ring nuovo: il DSP va riagganciato.
    // Da dove arriva il segnale lo dice la capability, non l'identità del
    // backend: chi demodula a bordo consegna audio, e il motore lo tratta
    // ricostruendone il segnale analitico — da lì in poi è banda base come
    // qualunque altra (SPEC-004 §2).
    const bool waitForInitialChannel = m_channels.rowCount() == 0;
    if (m_capabilities.clientDemod()) {
        m_engine->setSource(m_backend->iqStream(), m_sampleRate, m_centerFrequency,
                            waitForInitialChannel);
    } else {
        m_engine->setAudioSource(m_backend->audioStream(kInvalidChannel),
                                 m_sampleRate, m_centerFrequency, waitForInitialChannel);
    }

    // Il motore TX riceve il ring del backend, non il backend: sopra la HAL
    // nessuno conosce il tipo concreto della radio, e il seam resta stretto
    // anche nel verso opposto.
    if (m_capabilities.canTransmit()) {
        hal::SampleRing *txRing = m_backend->txStream();
        // Chi demodula a bordo modula a bordo, e da noi vuole audio: la
        // catena si accorcia da sé. La distinzione la fa la capability, non
        // l'identità del backend — sopra la HAL nessuno sa che radio sia.
        const bool deviceModulates = !m_capabilities.clientModulation();
        const double rate = deviceModulates ? kInternalAudioRate : m_sampleRate;
        const auto domain = deviceModulates ? TxEngine::Domain::Audio
                                            : TxEngine::Domain::Baseband;
        // Verso una radio si parte bassi. Il fondo scala di un convertitore è
        // il livello giusto per un SDR — è lì che sta la dinamica — ma
        // l'ingresso DATA di un ricetrasmettitore vuole un decimo di quello:
        // spinto al massimo fa lavorare l'ALC in permanenza, e quello che esce
        // in aria è largo il doppio di quanto dovrebbe. Il valore resta
        // regolabile: è un punto di partenza, non un limite.
        if (deviceModulates && qFuzzyCompare(m_txDrive, kDefaultTxDrive))
            setTxDrive(0.25);

        QMetaObject::invokeMethod(m_tx, [this, txRing, rate, domain] {
            m_tx->attach(txRing, rate, domain);
        });
        pushTxConfig();
    }
    emit sampleRateChanged();
}

int SessionManager::addChannel(qint64 frequencyHz)
{
    if (!m_backend || !m_connected)
        return -1;

    if (m_channels.rowCount() >= m_capabilities.maxRxChannels()) {
        setStatus(tr("Questo device supporta al massimo %1 canali RX.")
                      .arg(m_capabilities.maxRxChannels()));
        return -1;
    }

    hal::RxChannelConfig config;
    config.frequencyHz = frequencyHz;
    config.mode = DemodMode::Usb;
    config.filterLowHz = 300;
    config.filterHighHz = 2700;

    const ChannelId id = m_backend->createRxChannel(config);
    if (id == kInvalidChannel)
        return -1;

    ChannelEntry entry;
    entry.id = id;
    entry.frequencyHz = frequencyHz;
    entry.color = m_channels.nextColor();
    entry.label = tr("RX %1").arg(m_channels.rowCount() + 1);
    entry.settings.offsetHz = static_cast<double>(frequencyHz - m_centerFrequency);
    entry.settings.mode = DemodMode::Usb;
    entry.settings.filterLowHz = 300;
    entry.settings.filterHighHz = 2700;
    entry.settings.agcMode = AgcMode::Medium;
    entry.settings.agcThresholdDb = -100.0;
    entry.settings.volume = 0.7f;

    // All'apertura il backend può avere già cominciato a scrivere nel ring.
    // Il primo canale non è un comando UI differibile: deve essere presente
    // nel thread DSP prima che connectToDevice() dichiari pronta la sessione,
    // altrimenti un runner lento può esaurire la finestra iniziale senza
    // produrre spettro, registrazione o frame per un modulo IQ. I canali
    // successivi restano queued, perché non fanno parte della barriera di
    // avvio e non devono bloccare l'interazione.
    const bool firstChannel = m_channels.rowCount() == 0;
    const Qt::ConnectionType connection = firstChannel
        ? Qt::BlockingQueuedConnection
        : Qt::QueuedConnection;
    const bool engineAccepted = QMetaObject::invokeMethod(
        m_engine, "addChannel", connection,
        Q_ARG(dsdr::ChannelId, id),
        Q_ARG(dsdr::dsp::ChannelSettings, entry.settings));
    if (!engineAccepted) {
        qCWarning(dsdrCore) << "il thread DSP ha rifiutato il canale" << id;
        m_backend->destroyRxChannel(id);
        return -1;
    }

    const int row = m_channels.append(entry);

    qCInfo(dsdrCore) << "canale aggiunto:" << entry.label
                     << "id:" << id
                     << "frequency:" << frequencyHz
                     << "mode:" << demodModeName(entry.settings.mode)
                     << "filter:" << entry.settings.filterLowHz << entry.settings.filterHighHz;

    // Il canale di trasmissione può essere proprio questo — all'apertura del
    // device il primo canale nasce dopo che la sessione è connessa, e senza
    // questo giro il pannello TX resterebbe a «nessun canale» finché non si
    // tocca qualcosa.
    if (m_capabilities.canTransmit())
        pushTxConfig();
    return row;
}

void SessionManager::removeChannel(int row)
{
    const ChannelEntry *entry = m_channels.at(row);
    if (!entry)
        return;

    if (m_scanning && row == m_scanRow)
        stopScan();
    else if (m_scanning && row < m_scanRow)
        --m_scanRow;

    const ChannelId id = entry->id;
    if (m_backend)
        m_backend->destroyRxChannel(id);
    QMetaObject::invokeMethod(m_engine, "removeChannel", Qt::QueuedConnection,
                              Q_ARG(dsdr::ChannelId, id));
    m_channels.removeAt(row);

    // Chi trasmetteva su un canale che non c'è più torna sul primo: meglio un
    // canale diverso da quello scelto che un PTT che non sa dove andare.
    if (m_txChannel >= m_channels.rowCount())
        m_txChannel = 0;
    if (m_capabilities.canTransmit())
        pushTxConfig();
}

void SessionManager::pushChannelToEngine(int row)
{
    const ChannelEntry *entry = m_channels.at(row);
    if (!entry || !m_engine)
        return;

    QMetaObject::invokeMethod(m_engine, "updateChannel", Qt::QueuedConnection,
                              Q_ARG(dsdr::ChannelId, entry->id),
                              Q_ARG(dsdr::dsp::ChannelSettings, entry->settings));

    // Si trasmette sul canale che si sta ascoltando: se cambia lui, cambia
    // anche la trasmissione. Passa di qui ogni modifica a un canale — modo,
    // filtro, frequenza — ed è l'unico punto in cui serva ricordarsene.
    if (row == m_txChannel && m_capabilities.canTransmit())
        pushTxConfig();

    // Con una sorgente audio il modo dice anche da che parte del VFO stia il
    // segnale, e il motore deve saperlo: in USB l'audio sale con la
    // radiofrequenza, in LSB scende. È l'unico modo di ancorare il
    // panadattatore alla frequenza vera (SPEC-004 §4).
    if (row == 0 && !m_capabilities.clientDemod())
        pushAudioSideband(entry->settings.mode);
}

void SessionManager::refreshChannelOffsets()
{
    for (int row = 0; row < m_channels.rowCount(); ++row) {
        ChannelEntry *entry = m_channels.mutableAt(row);
        if (!entry)
            continue;
        entry->settings.offsetHz = static_cast<double>(entry->frequencyHz - m_centerFrequency);
        m_channels.entryChanged(row, {ChannelModel::OffsetRole});
        pushChannelToEngine(row);
    }
}

void SessionManager::setChannelFrequency(int row, qint64 hz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry || entry->frequencyHz == hz)
        return;
    if (m_priorityScan && row == m_scanRow && !m_scanInternalTune)
        stopScan();

    // Come il tuner di SDR++, quando un VFO viene portato vicino al bordo
    // della banda IQ spostiamo il centro del device per non lasciare il
    // canale fuori dal campionamento. Il margine del 20% evita retune
    // continui mentre si trascina il VFO.
    if (m_backend && m_sampleRate > 0.0) {
        const double distance = std::abs(static_cast<double>(hz - m_centerFrequency));
        if (distance > m_sampleRate * 0.40) {
            qCInfo(dsdrCore) << "auto-retune centro per VFO:" << hz
                             << "distanza:" << distance
                             << "sample rate:" << m_sampleRate;
            m_backend->setCenterFrequency(hz);
        }
    }

    // I notch sono ancorati a una frequenza RF: quando il ricevitore si
    // sposta, il loro scostamento dalla portante cambia della stessa quantità
    // — altrimenti si porterebbero dietro il buco e lascerebbero passare il
    // disturbo che dovevano togliere (SPEC-003 §5).
    const double moved = static_cast<double>(hz - entry->frequencyHz);
    for (auto &notch : entry->settings.notches) {
        if (!notch.enabled)
            continue;
        notch.offsetHz -= moved;

        // Uscito dalla banda che si sta ascoltando, il notch non ha più nulla
        // da togliere: si spegne invece di restare in elenco a non fare
        // niente, o peggio a mordere un bordo del passa-banda.
        if (std::abs(notch.offsetHz) > 20000.0)
            notch = dsp::ChannelSettings::Notch{};
    }

    entry->frequencyHz = hz;
    entry->settings.offsetHz = static_cast<double>(hz - m_centerFrequency);

    if (m_backend)
        m_backend->setFrequency(entry->id, hz);

    m_channels.entryChanged(row, {ChannelModel::FrequencyRole, ChannelModel::OffsetRole,
                                  ChannelModel::NotchesRole});
    m_channels.updateRds(entry->id, false, QString(), -1, -1, -1, QString(),
                         QString(), QString(), QString(), QString());
    pushChannelToEngine(row);
}

bool SessionManager::loadIqModule(const QString &path)
{
    if (!m_iqModules.addModule(path))
        return false;
    return setIqModuleEnabled(path, true);
}

void SessionManager::unloadIqModules()
{
    if (!m_engine)
        return;
    if (QThread::currentThread() == m_engine->thread()) {
        m_engine->unloadIqModules();
    } else {
        QMetaObject::invokeMethod(m_engine, "unloadIqModules", Qt::BlockingQueuedConnection);
    }
    m_iqModules.markAllUnloaded();
    syncIqModuleCatalog();
}

void SessionManager::loadIqModulesFromStandardPaths()
{
    // La discovery non esegue codice. Si attivano solo i moduli che
    // l'operatore aveva già abilitato, oppure quelli passati esplicitamente
    // con --iq-module (che usa loadIqModule e quindi li abilita).
    m_iqModules.rescan();
    for (const QString &path : m_iqModules.enabledPaths())
        activateIqModule(path);
    syncIqModuleCatalog();
}

void SessionManager::refreshIqModules()
{
    m_iqModules.rescan();
    syncIqModuleCatalog();
}

bool SessionManager::addIqModuleDirectory(const QString &path)
{
    if (!m_iqModules.addDirectory(path))
        return false;
    loadIqModulesFromStandardPaths();
    return true;
}

bool SessionManager::removeIqModuleDirectory(const QString &path)
{
    return m_iqModules.removeDirectory(path);
}

bool SessionManager::addIqModuleFile(const QString &path)
{
    return m_iqModules.addModule(path);
}

bool SessionManager::forgetIqModule(const QString &path)
{
    deactivateIqModule(path);
    return m_iqModules.forgetModule(path);
}

bool SessionManager::setIqModuleEnabled(const QString &path, bool enabled)
{
    if (!m_iqModules.setEnabled(path, enabled))
        return false;
    if (enabled)
        return activateIqModule(path);
    deactivateIqModule(path);
    return true;
}

bool SessionManager::activateIqModule(const QString &path)
{
    if (!m_engine || path.trimmed().isEmpty())
        return false;

    bool loaded = false;
    QString error;
    QString name;
    if (QThread::currentThread() == m_engine->thread()) {
        loaded = m_engine->loadIqModule(path);
        error = m_engine->lastIqModuleError();
        name = m_engine->iqModuleName(path);
    } else {
        QMetaObject::invokeMethod(m_engine, "loadIqModule",
                                  Qt::BlockingQueuedConnection,
                                  Q_RETURN_ARG(bool, loaded),
                                  Q_ARG(QString, path));
        QMetaObject::invokeMethod(m_engine, "lastIqModuleError",
                                  Qt::BlockingQueuedConnection,
                                  Q_RETURN_ARG(QString, error));
        QMetaObject::invokeMethod(m_engine, "iqModuleName",
                                  Qt::BlockingQueuedConnection,
                                  Q_RETURN_ARG(QString, name),
                                  Q_ARG(QString, path));
    }
    if (loaded) {
        qCInfo(dsdrCore) << "modulo IQ attivo:" << name << path;
    } else {
        qCWarning(dsdrCore) << "modulo IQ non attivato:" << path << error;
    }
    m_iqModules.markLoadResult(path, loaded, name, error);
    syncIqModuleCatalog();
    return loaded;
}

bool SessionManager::deactivateIqModule(const QString &path)
{
    if (!m_engine || path.trimmed().isEmpty())
        return false;
    bool unloaded = false;
    if (QThread::currentThread() == m_engine->thread()) {
        unloaded = m_engine->unloadIqModule(path);
    } else {
        QMetaObject::invokeMethod(m_engine, "unloadIqModule",
                                  Qt::BlockingQueuedConnection,
                                  Q_RETURN_ARG(bool, unloaded),
                                  Q_ARG(QString, path));
    }
    m_iqModules.markUnloaded(path);
    syncIqModuleCatalog();
    return unloaded;
}

void SessionManager::syncIqModuleCatalog()
{
    const QVariantList catalog = m_iqModules.catalog();
    if (catalog != m_iqModuleCatalog) {
        m_iqModuleCatalog = catalog;
        emit iqModuleCatalogChanged();
    }
    const QStringList names = m_iqModules.activeNames();
    if (names != m_iqModuleNames) {
        m_iqModuleNames = names;
        emit iqModuleNamesChanged();
    }
}

void SessionManager::nudgeChannel(int row, qint64 deltaHz)
{
    const ChannelEntry *entry = m_channels.at(row);
    if (!entry)
        return;
    setChannelFrequency(row, entry->frequencyHz + deltaHz);
}

void SessionManager::setChannelMode(int row, int mode)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    if (m_rdsAfProbeActive && m_rdsAfProbeRow == row)
        finishRdsAfProbe(false);

    const DemodMode demod = static_cast<DemodMode>(mode);
    if (entry->settings.mode == demod)
        return;

    entry->settings.mode = demod;

    // Cambiando modo il filtro precedente quasi mai ha ancora senso: si
    // riparte dal valore tipico del nuovo modo, che l'utente può poi affinare.
    const DefaultFilter filter = defaultFilterFor(demod);
    entry->settings.filterLowHz = filter.low;
    entry->settings.filterHighHz = filter.high;
    // Proprietà della catena radio: stereo e de-enfasi appartengono alla FM,
    // non devono rimanere accidentalmente attive passando a USB/AM/CW.
    if (demod == DemodMode::Fm) {
        entry->settings.fmStereo = true;
        entry->settings.fmAudioLowPass = true;
        entry->settings.fmDeemphasisUs = 50.0;
        entry->settings.fmRds = true;
        entry->settings.fmIfNoiseReductionEnabled = false;
        entry->settings.ctcssEnabled = false;
        entry->settings.ctcssDecodeOnly = false;
    } else if (demod == DemodMode::Nfm) {
        entry->settings.fmStereo = false;
        entry->settings.fmAudioLowPass = true;
        entry->settings.fmDeemphasisUs = 75.0;
        entry->settings.fmRds = false;
        entry->settings.fmIfNoiseReductionEnabled = false;
        entry->settings.ctcssEnabled = false;
        entry->settings.ctcssDecodeOnly = false;
    } else {
        entry->settings.fmStereo = false;
        entry->settings.fmAudioLowPass = false;
        entry->settings.fmDeemphasisUs = 0.0;
        entry->settings.fmRds = false;
        entry->settings.fmIfNoiseReductionEnabled = false;
        entry->settings.ctcssEnabled = false;
        entry->settings.ctcssDecodeOnly = false;
    }

    qCInfo(dsdrCore) << "canale" << entry->id << "modo:" << demodModeName(demod)
                     << "filtro predefinito:" << filter.low << filter.high;

    if (m_backend && !m_applyingReceiverState) {
        m_backend->setDemod(entry->id, demod);
        m_backend->setFilter(entry->id, filter.low, filter.high);
    }

    m_channels.entryChanged(row, {ChannelModel::ModeRole, ChannelModel::ModeNameRole,
                                  ChannelModel::FilterLowRole, ChannelModel::FilterHighRole,
                                  ChannelModel::FmStereoRole,
                                  ChannelModel::FmDeemphasisRole,
                                  ChannelModel::FmRdsRole,
                                  ChannelModel::RdsRegionRole,
                                  ChannelModel::RdsSyncedRole,
                                  ChannelModel::RdsPiRole,
                                  ChannelModel::RdsCountryCodeRole,
                                  ChannelModel::RdsProgramCoverageRole,
                                  ChannelModel::RdsReferenceNumberRole,
                                  ChannelModel::RdsCallsignRole,
                                  ChannelModel::RdsProgramServiceRole,
                                  ChannelModel::RdsRadioTextRole,
                                  ChannelModel::CtcssEnabledRole,
                                  ChannelModel::CtcssDecodeOnlyRole,
                                  ChannelModel::CtcssToneRole,
                                  ChannelModel::FmIfNoiseReductionEnabledRole,
                                  ChannelModel::FmIfNoiseReductionPresetRole});
    m_channels.updateRds(entry->id, false, QString(), -1, -1, -1, QString(),
                         QString(), QString(), QString(), QString());
    pushChannelToEngine(row);

    // Il profilo della catena di trasmissione segue il modo. Solo per il
    // canale che si sta guardando: cambiare il modo di un canale di ascolto in
    // secondo piano non è un cambio di mestiere.
    if (row == m_channels.currentIndex())
        syncTxProfileToMode();
}

void SessionManager::setChannelFilter(int row, int lowHz, int highHz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    if (lowHz > highHz)
        std::swap(lowHz, highHz);

    entry->settings.filterLowHz = lowHz;
    entry->settings.filterHighHz = highHz;

    qCDebug(dsdrCore) << "canale" << entry->id << "filtro:" << lowHz << highHz;

    if (m_backend)
        m_backend->setFilter(entry->id, lowHz, highHz);

    m_channels.entryChanged(row, {ChannelModel::FilterLowRole, ChannelModel::FilterHighRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAgcMode(int row, int mode)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.agcMode = static_cast<AgcMode>(mode);
    qCDebug(dsdrCore) << "canale" << entry->id << "AGC:" << mode;
    m_channels.entryChanged(row, {ChannelModel::AgcModeRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAgcThreshold(int row, double thresholdDb)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.agcThresholdDb = thresholdDb;
    qCDebug(dsdrCore) << "canale" << entry->id << "AGC-T:" << thresholdDb << "dB";
    m_channels.entryChanged(row, {ChannelModel::AgcThresholdRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAgcAutoThreshold(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry || entry->settings.agcAutoThreshold == enabled)
        return;
    entry->settings.agcAutoThreshold = enabled;
    m_channels.entryChanged(row, {ChannelModel::AgcAutoThresholdRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAgcAttack(int row, double milliseconds)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.agcAttackMs = std::clamp(milliseconds, 0.1, 5000.0);
    qCDebug(dsdrCore) << "canale" << entry->id << "AGC attack:"
                      << entry->settings.agcAttackMs << "ms";
    m_channels.entryChanged(row, {ChannelModel::AgcAttackRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAgcDecay(int row, double milliseconds)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.agcDecayMs = std::clamp(milliseconds, 0.0, 10000.0);
    qCDebug(dsdrCore) << "canale" << entry->id << "AGC decay:"
                      << (entry->settings.agcDecayMs > 0.0
                              ? QString::number(entry->settings.agcDecayMs)
                              : QStringLiteral("auto"))
                      << "ms";
    m_channels.entryChanged(row, {ChannelModel::AgcDecayRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAmCarrierAgc(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.amCarrierAgc = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "AM carrier AGC:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::AmCarrierAgcRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelVolume(int row, double volume)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.volume = static_cast<float>(std::clamp(volume, 0.0, 1.0));
    m_channels.entryChanged(row, {ChannelModel::VolumeRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelMuted(int row, bool muted)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.muted = muted;
    m_channels.entryChanged(row, {ChannelModel::MutedRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAudioHighPassEnabled(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.audioHighPassEnabled = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "audio high-pass:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::AudioHighPassEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAudioHighPassHz(int row, double hertz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.audioHighPassHz = std::clamp(hertz, 20.0, 5000.0);
    qCDebug(dsdrCore) << "canale" << entry->id << "audio high-pass cutoff:"
                      << entry->settings.audioHighPassHz << "Hz";
    m_channels.entryChanged(row, {ChannelModel::AudioHighPassHzRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelFmStereo(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.fmStereo = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "FM stereo:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::FmStereoRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelFmAudioLowPass(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.fmAudioLowPass = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "FM low-pass:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::FmAudioLowPassRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelFmDeemphasis(int row, double microseconds)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    if (microseconds != 0.0 && microseconds != 22.0
        && microseconds != 50.0 && microseconds != 75.0)
        microseconds = 50.0;
    entry->settings.fmDeemphasisUs = microseconds;
    qCDebug(dsdrCore) << "canale" << entry->id << "de-enfasi FM:" << microseconds << "us";
    m_channels.entryChanged(row, {ChannelModel::FmDeemphasisRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelFmRds(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    if (!enabled && m_rdsAfProbeActive && m_rdsAfProbeRow == row)
        finishRdsAfProbe(false);
    entry->settings.fmRds = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "RDS FM:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::FmRdsRole});
    if (!enabled)
        m_channels.updateRds(entry->id, false, QString(), -1, -1, -1, QString(),
                             QString(), QString(), QString(), QString());
    pushChannelToEngine(row);
}

void SessionManager::setChannelRdsAutomaticAf(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    if (!enabled && m_rdsAfProbeActive && m_rdsAfProbeRow == row)
        finishRdsAfProbe(false);

    entry->settings.rdsAutomaticAf = enabled;
    if (enabled) {
        m_rdsAfRejectedPi.clear();
        m_rdsAfRejectedList.clear();
        m_rdsAfRejectedFrequency = 0;
    }
    qCInfo(dsdrCore) << "canale" << entry->id << "RDS AF automatico:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::RdsAutomaticAfRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelRdsRegion(int row, int region)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    entry->settings.rdsRegion = region == static_cast<int>(RdsRegion::NorthAmerica)
        ? RdsRegion::NorthAmerica : RdsRegion::Europe;
    qCDebug(dsdrCore) << "canale" << entry->id << "RDS region:"
                      << (entry->settings.rdsRegion == RdsRegion::NorthAmerica
                              ? "North America" : "Europe");
    m_channels.entryChanged(row, {ChannelModel::RdsRegionRole,
                                  ChannelModel::RdsSyncedRole,
                                  ChannelModel::RdsProgramTypeRole});
    pushChannelToEngine(row);
}

void SessionManager::followRdsAf(int row)
{
    const ChannelEntry *entry = m_channels.at(row);
    if (!entry || entry->rdsAlternateFrequencies.isEmpty())
        return;

    for (const qint64 frequencyHz : parseRdsAfFrequencies(
             entry->rdsAlternateFrequencies)) {
        if (std::llabs(frequencyHz - entry->frequencyHz) < 100)
            continue;

        qCInfo(dsdrCore) << "RDS AF follow manuale:" << entry->frequencyHz
                         << "->" << frequencyHz;
        setChannelFrequency(row, frequencyHz);
        return;
    }

    qCDebug(dsdrCore) << "RDS AF: nessuna alternativa diversa dalla frequenza corrente";
}

void SessionManager::handleAutomaticRdsAf(ChannelId id, bool synced, const QString &pi)
{
    const int row = m_channels.indexOf(id);
    if (row < 0)
        return;
    const ChannelEntry *entry = m_channels.at(row);
    if (!entry)
        return;

    if (m_rdsAfProbeActive) {
        if (row != m_rdsAfProbeRow || !synced)
            return;

        // Un AF valido deve portare lo stesso programma e un margine reale
        // di segnale; il timer gestisce il caso in cui la nuova frequenza non
        // decodifichi alcun RDS.
        if (pi != m_rdsAfOriginalPi) {
            finishRdsAfProbe(false);
        } else if (entry->signalDb >= m_rdsAfOriginalSignalDb + 3.0) {
            finishRdsAfProbe(true);
        }
        return;
    }

    if (!entry->settings.rdsAutomaticAf || entry->settings.mode != DemodMode::Fm
        || !entry->settings.fmRds || !synced || pi.isEmpty()
        || entry->rdsAlternateFrequencies.isEmpty() || entry->signalDb < -75.0)
        return;

    if (entry->frequencyHz == m_rdsAfRejectedFrequency
        && pi == m_rdsAfRejectedPi
        && entry->rdsAlternateFrequencies == m_rdsAfRejectedList)
        return;

    m_rdsAfCandidates = parseRdsAfFrequencies(entry->rdsAlternateFrequencies);
    if (m_rdsAfCandidates.empty())
        return;

    m_rdsAfProbeActive = true;
    m_rdsAfProbeRow = row;
    m_rdsAfCandidateIndex = 0;
    m_rdsAfOriginalFrequency = entry->frequencyHz;
    m_rdsAfOriginalSignalDb = entry->signalDb;
    m_rdsAfOriginalPi = pi;
    m_rdsAfProbeList = entry->rdsAlternateFrequencies;
    qCInfo(dsdrCore) << "RDS AF automatico: avvio probe per" << m_rdsAfOriginalPi
                     << "da" << m_rdsAfOriginalFrequency;
    probeNextRdsAf();
}

void SessionManager::probeNextRdsAf()
{
    if (!m_rdsAfProbeActive)
        return;

    while (m_rdsAfCandidateIndex < m_rdsAfCandidates.size()) {
        const qint64 candidate = m_rdsAfCandidates[m_rdsAfCandidateIndex++];
        if (std::llabs(candidate - m_rdsAfOriginalFrequency) < 100)
            continue;

        m_rdsAfCandidateFrequency = candidate;
        qCInfo(dsdrCore) << "RDS AF automatico: provo" << candidate
                         << "Hz (PI atteso" << m_rdsAfOriginalPi << ")";
        setChannelFrequency(m_rdsAfProbeRow, candidate);
        m_rdsAfProbeTimer.start(1500);
        return;
    }

    finishRdsAfProbe(false);
}

void SessionManager::finishRdsAfProbe(bool keepCandidate)
{
    if (!m_rdsAfProbeActive)
        return;

    m_rdsAfProbeTimer.stop();
    const int row = m_rdsAfProbeRow;
    const ChannelEntry *entry = m_channels.at(row);

    if (keepCandidate && entry && entry->frequencyHz == m_rdsAfCandidateFrequency) {
        qCInfo(dsdrCore) << "RDS AF automatico: mantengo" << m_rdsAfCandidateFrequency
                         << "Hz, segnale" << entry->signalDb << "dBFS";
        m_rdsAfRejectedPi.clear();
        m_rdsAfRejectedList.clear();
        m_rdsAfRejectedFrequency = 0;
        m_rdsAfProbeActive = false;
        m_rdsAfProbeRow = -1;
        return;
    }

    if (m_rdsAfCandidateIndex < m_rdsAfCandidates.size()) {
        probeNextRdsAf();
        return;
    }

    m_rdsAfRejectedPi = m_rdsAfOriginalPi;
    m_rdsAfRejectedList = m_rdsAfProbeList;
    m_rdsAfRejectedFrequency = m_rdsAfOriginalFrequency;
    qCInfo(dsdrCore) << "RDS AF automatico: nessun candidato migliore, ritorno a"
                     << m_rdsAfOriginalFrequency << "Hz";
    if (entry && entry->frequencyHz != m_rdsAfOriginalFrequency)
        setChannelFrequency(row, m_rdsAfOriginalFrequency);

    m_rdsAfProbeActive = false;
    m_rdsAfProbeRow = -1;
}

void SessionManager::setChannelSquelchEnabled(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.squelchEnabled = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "squelch:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::SquelchEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelSquelchThreshold(int row, double thresholdDb)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.squelchThresholdDb = std::clamp(thresholdDb, -130.0, -20.0);
    qCDebug(dsdrCore) << "canale" << entry->id << "squelch threshold:"
                      << entry->settings.squelchThresholdDb << "dB";
    m_channels.entryChanged(row, {ChannelModel::SquelchThresholdRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelCtcssEnabled(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.ctcssEnabled = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "CTCSS:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::CtcssEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelCtcssDecodeOnly(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.ctcssDecodeOnly = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "CTCSS decode-only:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::CtcssDecodeOnlyRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelCtcssTone(int row, double toneHz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.ctcssToneHz = std::clamp(toneHz, 50.0, 300.0);
    qCDebug(dsdrCore) << "canale" << entry->id << "CTCSS tone:"
                      << entry->settings.ctcssToneHz << "Hz";
    m_channels.entryChanged(row, {ChannelModel::CtcssToneRole});
    pushChannelToEngine(row);
}



void SessionManager::setChannelFmIfNoiseReductionEnabled(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.fmIfNoiseReductionEnabled = enabled;
    qCDebug(dsdrCore) << "canale" << entry->id << "FM IF noise reduction:" << enabled;
    m_channels.entryChanged(row, {ChannelModel::FmIfNoiseReductionEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelFmIfNoiseReductionPreset(int row, int preset)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.fmIfNoiseReductionPreset = std::clamp(preset, 0, 2);
    qCDebug(dsdrCore) << "canale" << entry->id << "FM IF noise preset:"
                      << entry->settings.fmIfNoiseReductionPreset;
    m_channels.entryChanged(row, {ChannelModel::FmIfNoiseReductionPresetRole});
    pushChannelToEngine(row);
}

void SessionManager::tuneTo(qint64 hz)
{
    if (!m_backend || !m_connected)
        return;

    setCenterFrequency(hz);

    // Il canale attivo segue la sintonia. Gli altri restano dove sono: sono
    // ricevitori indipendenti, ed è il motivo per cui esistono.
    const int current = m_channels.currentIndex();
    if (current >= 0)
        setChannelFrequency(current, hz);
    else
        addChannel(hz);
}

void SessionManager::rewind(double seconds)
{
    if (!m_connected || !m_engine || !(seconds > 0.0))
        return;

    // Si riparte dal ritardo che il motore concede davvero, non da quello
    // chiesto l'ultima volta: premere «indietro» due volte quando la storia è
    // finita non deve accumulare un debito invisibile che poi fa saltare
    // l'ascolto la prima volta che la memoria si allunga.
    const double target = m_engine->replayDelaySeconds() + seconds;
    m_engine->setReplayDelaySeconds(target);
    m_replayDelay = m_engine->replayDelaySeconds();
    emit replayChanged();

    setStatus(m_replayDelay > 0.05
                  ? tr("In riascolto: %1 s indietro.").arg(m_replayDelay, 0, 'f', 0)
                  : tr("Non c'è ancora abbastanza registrato per tornare indietro."));
}

void SessionManager::setReplayDelay(double seconds)
{
    if (!m_connected || !m_engine)
        return;

    m_engine->setReplayDelaySeconds(std::max(0.0, seconds));
    m_replayDelay = m_engine->replayDelaySeconds();
    emit replayChanged();
}

void SessionManager::returnToLive()
{
    if (!m_engine)
        return;

    m_engine->setReplayDelaySeconds(0.0);
    m_replayDelay = 0.0;
    emit replayChanged();
    setStatus(tr("In diretta."));
}

double SessionManager::replayCapacitySeconds() const
{
    return m_engine ? m_engine->historyCapacitySeconds() : 0.0;
}

void SessionManager::setNoiseBlanker(bool enabled, double threshold)
{
    if (!m_engine)
        return;

    // Il campo è quello della specifica: sotto 2 il blanker comincia a
    // scambiare per impulso il segnale stesso, sopra 8 non scatta più su nulla
    // e tanto vale spegnerlo.
    m_nbThreshold = std::clamp(threshold, 2.0, 8.0);
    m_nbEnabled = enabled;
    m_engine->setNoiseBlanker(m_nbEnabled, m_nbThreshold);
    emit noiseBlankerChanged();
}

bool SessionManager::neuralAvailable() const
{
    return dsp::neural::RnnoiseEngine::isAvailable();
}

double SessionManager::neuralLoad() const
{
    return m_neural ? m_neural->load() : 0.0;
}

QString SessionManager::neuralState() const
{
    if (!m_neural)
        return QStringLiteral("Bypass");

    switch (m_neural->state()) {
    case dsp::neural::NeuralNrStage::State::Bypass:   return QStringLiteral("Bypass");
    case dsp::neural::NeuralNrStage::State::Warmup:   return QStringLiteral("Warmup");
    case dsp::neural::NeuralNrStage::State::Engaged:  return QStringLiteral("Engaged");
    case dsp::neural::NeuralNrStage::State::Degraded: return QStringLiteral("Degraded");
    }
    return QStringLiteral("Bypass");
}

double SessionManager::neuralLatencyMs() const
{
    return m_neural ? m_neural->latencyMs() : 0.0;
}

void SessionManager::setNeuralIntensity(double db)
{
    db = std::clamp(db, 0.0, 100.0);
    if (qFuzzyCompare(m_neuralIntensity, db))
        return;
    m_neuralIntensity = db;
    if (m_neural) {
        QMetaObject::invokeMethod(m_neural, "setIntensityDb", Qt::QueuedConnection,
                                  Q_ARG(double, db));
    }
    emit neuralChanged();
}

QStringList SessionManager::audioRoutes() const
{
    return m_audioGraph.routes();
}

void SessionManager::setNeuralNr(bool enabled)
{
    if (!m_neural)
        return;

    // La chiamata attraversa i thread: lo stadio la recepisce al giro
    // successivo e conferma con `stateChanged` — che è anche il modo in cui
    // dice di essersi arreso da solo.
    QMetaObject::invokeMethod(m_neural, "setEnabled", Qt::QueuedConnection,
                              Q_ARG(bool, enabled));
}

double SessionManager::noiseBlankerActivity() const
{
    return m_engine ? static_cast<double>(m_engine->noiseBlankerActivity()) : 0.0;
}

void SessionManager::setOverloadMode(int mode)
{
    mode = std::clamp(mode, 0, 2);
    if (m_overloadMode == mode)
        return;

    m_overloadMode = mode;
    if (m_engine)
        m_engine->setOverloadMode(mode);
    emit overloadChanged();
}

bool SessionManager::canCorrectGain() const
{
    // Un solo numero dice sia se il comando esiste sia fin dove arriva: un
    // device che non sa togliere guadagno lascia la capability a zero, e la
    // guardia resta un indicatore (CONSTITUTION §7).
    return m_connected && m_capabilities.maxGainReduction() > 0.0;
}

void SessionManager::setChannelNoiseReduction(int row, bool enabled, double strength)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.nrEnabled = enabled;
    // Da 0 a 10, come da specifica: è l'unico comando del NR spettrale, e
    // mappa il fondo del guadagno. Più in alto si sente meno rumore e più
    // campanellini — il compromesso lo giudica l'orecchio di chi ascolta.
    entry->settings.nrStrength = std::clamp(strength, 0.0, 10.0);
    m_channels.entryChanged(row, {ChannelModel::NrEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelAutoNotch(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.anfEnabled = enabled;
    m_channels.entryChanged(row, {ChannelModel::AnfEnabledRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelPeakFilter(int row, bool enabled, double q)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    entry->settings.apfEnabled = enabled;
    // Sotto 5 la campana è troppo larga per servire a qualcosa, sopra 50 il
    // filtro comincia a suonare da sé sul rumore.
    entry->settings.apfQ = std::clamp(q, 5.0, 50.0);
    m_channels.entryChanged(row, {ChannelModel::ApfEnabledRole, ChannelModel::ApfQRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelBinaural(int row, bool enabled)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.binauralCw = enabled;
    m_channels.entryChanged(row, {ChannelModel::BinauralRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelSamSideband(int row, int sideband)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    entry->settings.samSideband =
        static_cast<dsp::ChannelSettings::SamSideband>(std::clamp(sideband, 0, 2));
    m_channels.entryChanged(row, {ChannelModel::SamSidebandRole});
    pushChannelToEngine(row);
}

void SessionManager::addChannelNotch(int row, qint64 frequencyHz, double widthHz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    // Si conserva lo scostamento dalla portante, non la frequenza assoluta:
    // è quello che permette al notch di restare sul disturbo quando il
    // ricevitore si sposta (SPEC-003 §5). La frequenza vera si ricava sempre
    // sommando, e nessuno deve ricordarsi di aggiornarla.
    const double offset = static_cast<double>(frequencyHz - entry->frequencyHz);
    if (std::abs(offset) > 20000.0) {
        setStatus(tr("Il notch è troppo lontano dal ricevitore per essere udibile."));
        return;
    }

    for (auto &notch : entry->settings.notches) {
        if (notch.enabled)
            continue;
        notch.offsetHz = offset;
        notch.widthHz = std::clamp(widthHz, 25.0, 1000.0);
        notch.enabled = true;
        m_channels.entryChanged(row, {ChannelModel::NotchesRole});
        pushChannelToEngine(row);
        return;
    }

    setStatus(tr("Questo canale ha già %1 notch: toglierne uno per aggiungerne un altro.")
                  .arg(dsp::ChannelSettings::kMaxNotches));
}

void SessionManager::removeChannelNotch(int row, int notchIndex)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry || notchIndex < 0)
        return;

    // L'indice è quello dell'elenco mostrato — i soli notch accesi — non
    // quello dell'array: la UI non deve conoscere i buchi.
    int seen = 0;
    for (auto &notch : entry->settings.notches) {
        if (!notch.enabled)
            continue;
        if (seen++ != notchIndex)
            continue;
        notch = dsp::ChannelSettings::Notch{};
        m_channels.entryChanged(row, {ChannelModel::NotchesRole});
        pushChannelToEngine(row);
        return;
    }
}

void SessionManager::clearChannelNotches(int row)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.notches = {};
    m_channels.entryChanged(row, {ChannelModel::NotchesRole});
    pushChannelToEngine(row);
}

void SessionManager::setChannelPassbandShift(int row, double hz)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;

    // Due chilohertz per parte: oltre, la finestra esce dalla banda del
    // demodulatore e si ascolterebbe il vuoto credendo di aver spostato il
    // filtro.
    entry->settings.passbandShiftHz = std::clamp(hz, -2000.0, 2000.0);
    m_channels.entryChanged(row, {ChannelModel::PassbandShiftRole});
    pushChannelToEngine(row);
}

void SessionManager::setSpectrumAveraging(int frames)
{
    frames = std::clamp(frames, 1, SpectrumFeed::kMaxAveraging);
    if (m_spectrumAveraging == frames)
        return;

    m_spectrumAveraging = frames;
    // La scrittura verso il thread del DSP è un atomico, non una chiamata di
    // metodo: non serve accodarla, e accodarla vorrebbe dire farla arrivare
    // all'elaborazione dopo la prossima.
    if (SpectrumFeed *feed = spectrum())
        feed->setAveraging(frames);

    emit spectrumAveragingChanged();
}

void SessionManager::setChannelSquelch(int row, bool enabled, double thresholdDb)
{
    ChannelEntry *entry = m_channels.mutableAt(row);
    if (!entry)
        return;
    entry->settings.squelchEnabled = enabled;
    // Gli estremi sono quelli del cursore: fuori di lì la soglia o non chiude
    // mai o non apre mai, e in entrambi i casi il comando sembra rotto.
    entry->settings.squelchThresholdDb = std::clamp(thresholdDb, -140.0, -20.0);
    m_channels.entryChanged(row, {ChannelModel::SquelchEnabledRole,
                                  ChannelModel::SquelchThresholdRole});
    pushChannelToEngine(row);
}

void SessionManager::setPtt(bool transmit)
{
    if (m_shutdownPending && transmit) return;
    if (!m_backend)
        return;
    if (transmit && !m_capabilities.canTransmit()) {
        setStatus(tr("Questo device è solo in ricezione."));
        return;
    }

    if (transmit) {
        if (m_priorityScan)
            stopScan();
        pushTxConfig();
        // Il microfono si apre solo mentre si trasmette. Tenerlo aperto
        // sempre farebbe comparire l'icona di registrazione del sistema per
        // tutta la sessione, e non è ciò che l'operatore ha chiesto.
        const bool micReady = m_mic->isActive() || startMicrophone();
        if (!micReady)
            setStatus(m_mic->errorString());
        auto *ring = micReady ? m_mic->ring() : nullptr;
        const double rate = m_mic->sampleRate();
        qCInfo(dsdrCore) << "TX: microfono" << (micReady ? m_mic->deviceName()
                                                         : QStringLiteral("assente"))
                         << rate << "Hz";
        QMetaObject::invokeMethod(m_tx, [this, ring, rate] {
            m_tx->setMicSource(ring, rate);
            m_tx->setTransmitting(true);
        });
        emit txChanged();
        // La catena parte prima della radio: il ring deve avere qualcosa
        // dentro quando il device comincia a leggerlo, altrimenti il primo
        // istante di ogni trasmissione è un buco.
        m_backend->setPtt(true);
        return;
    }

    m_backend->setPtt(false);
    QMetaObject::invokeMethod(m_tx, [this] {
        m_tx->setTransmitting(false);
        // Il segnale di prova non sopravvive al PTT: chi lo rilascia sta
        // finendo, e ritrovarsi una portante alla pressione successiva
        // sarebbe una sorpresa in trasmissione.
        m_tx->setTestSignal(static_cast<int>(TxEngine::TestSignal::None));
    });
    m_mic->stop();
    if (m_tuning) {
        m_tuning = false;
        m_tuneTimer.stop();
    }
    emit txChanged();
}

void SessionManager::setCwKeyDown(bool down)
{
    QMetaObject::invokeMethod(m_tx, [this, down] { m_tx->setKeyDown(down); });
}

void SessionManager::startTune(bool twoTone, double seconds)
{
    if (!m_backend || !m_capabilities.canTransmit())
        return;

    const auto signal = twoTone ? TxEngine::TestSignal::TwoTone
                                : TxEngine::TestSignal::Tone;
    const int value = static_cast<int>(signal);
    QMetaObject::invokeMethod(m_tx, [this, value] { m_tx->setTestSignal(value); });

    m_tuning = true;

    // La sicura non è un ornamento. Una portante è la cosa più facile da
    // dimenticare accesa che ci sia — non si sente, non si vede, e chi accorda
    // guarda il rosmetro e non lo schermo — e restare in trasmissione scalda
    // il finale, occupa la frequenza e viola il permesso di chiunque.
    const double limit = seconds > 0.0 ? seconds : kTuneSeconds;
    m_tuneTimer.start(static_cast<int>(limit * 1000.0));

    setPtt(true);
    emit txChanged();
}

void SessionManager::stopTune()
{
    m_tuneTimer.stop();
    if (!m_tuning)
        return;

    m_tuning = false;
    setPtt(false);
    QMetaObject::invokeMethod(m_tx, [this] {
        m_tx->setTestSignal(static_cast<int>(TxEngine::TestSignal::None));
    });
    emit txChanged();
}

int SessionManager::tuneSecondsLeft() const
{
    if (!m_tuning || !m_tuneTimer.isActive())
        return 0;
    return (m_tuneTimer.remainingTime() + 999) / 1000;
}

void SessionManager::pushAudioSideband(DemodMode mode)
{
    DspEngine::Sideband sideband = DspEngine::Sideband::Upper;
    switch (mode) {
    case DemodMode::Lsb:
    case DemodMode::DigL:
    case DemodMode::Cwr:
        sideband = DspEngine::Sideband::Lower;
        break;
    case DemodMode::Am:
    case DemodMode::Sam:
    case DemodMode::Fm:
    case DemodMode::Nfm:
    case DemodMode::Dsb:
        // Emissioni a doppia banda laterale: lo spettro speculare non è un
        // artefatto, è quello che c'è in aria.
        sideband = DspEngine::Sideband::Double;
        break;
    default:
        sideband = DspEngine::Sideband::Upper;
        break;
    }

    const int value = static_cast<int>(sideband);
    QMetaObject::invokeMethod(m_engine, [this, value] {
        m_engine->setAudioSideband(value);
    });
}

void SessionManager::pushTxConfig()
{
    const ChannelEntry *entry = m_channels.at(m_txChannel);
    if (!entry)
        entry = m_channels.at(0);
    if (!entry)
        return;

    dsp::TxSettings settings;
    settings.mode = entry->settings.mode;
    settings.lowHz = entry->settings.filterLowHz;
    settings.highHz = entry->settings.filterHighHz;

    // In SSB il filtro parte da qualche centinaio di hertz; in AM e FM il
    // canale dichiara una banda simmetrica e il limite basso non serve.
    const double offset = static_cast<double>(entry->frequencyHz - m_centerFrequency);
    const double gain = m_micGainDb;
    const double compression = m_txCompressionDb;
    const double drive = m_txDrive;

    // Il centro della **banda**, non del canale: in banda base i campioni
    // sono già stati traslati dall'NCO, e il monitor deve usare la stessa
    // scala del panadattatore della ricezione.
    const qint64 txCenter = m_centerFrequency;

    QMetaObject::invokeMethod(m_tx, [this, settings, offset, gain, compression, drive, txCenter] {
        m_tx->setSettings(settings);
        m_tx->setOffsetHz(offset);
        // Il monitor si ancora dove si trasmette, non al centro della banda:
        // passando in trasmissione la scala non deve saltare.
        m_tx->setMonitorCenter(txCenter);
        m_tx->setMicGainDb(gain);
        m_tx->setCompressionDb(compression);
        m_tx->setDrive(drive);
    });

    // Il riepilogo che la UI mostra sopra il PTT viene da qui: si aggiorna
    // insieme a ciò che descrive, non per conto suo.
    emit txChanged();
}

void SessionManager::setTxChannel(int row)
{
    if (m_txChannel == row)
        return;
    m_txChannel = row;
    pushTxConfig();
    emit txChanged();
}

void SessionManager::setMicGainDb(double db)
{
    db = std::clamp(db, -20.0, 40.0);
    if (qFuzzyCompare(m_micGainDb, db))
        return;
    m_micGainDb = db;
    QMetaObject::invokeMethod(m_tx, [this, db] { m_tx->setMicGainDb(db); });
    emit txChanged();
}

void SessionManager::setTxCompressionDb(double db)
{
    db = std::clamp(db, 0.0, 20.0);
    if (qFuzzyCompare(m_txCompressionDb, db))
        return;
    m_txCompressionDb = db;
    QMetaObject::invokeMethod(m_tx, [this, db] { m_tx->setCompressionDb(db); });
    emit txChanged();
}

void SessionManager::setTxDrive(double drive)
{
    drive = std::clamp(drive, 0.0, 1.0);
    if (qFuzzyCompare(m_txDrive, drive))
        return;
    m_txDrive = drive;
    QMetaObject::invokeMethod(m_tx, [this, drive] { m_tx->setDrive(drive); });
    emit txChanged();
}

bool SessionManager::micActive() const { return m_mic && m_mic->isActive(); }

QString SessionManager::micDeviceName() const
{
    return m_mic ? m_mic->deviceName() : QString();
}

QVariantList SessionManager::micDevices() const
{
    QVariantList list;
    for (const QAudioDevice &device : audio::MicSource::inputs()) {
        QVariantMap entry;
        entry.insert(QStringLiteral("id"), QString::fromUtf8(device.id()));
        entry.insert(QStringLiteral("name"), device.description());
        list.append(entry);
    }
    return list;
}

bool SessionManager::startMicrophone()
{
    if (m_micDeviceId.isEmpty())
        return m_mic->start();

    for (const QAudioDevice &device : audio::MicSource::inputs()) {
        if (QString::fromUtf8(device.id()) == m_micDeviceId)
            return m_mic->start(device);
    }

    // Il dispositivo scelto non c'è più — staccato, o rinominato da un
    // aggiornamento del driver. Si ripiega sul predefinito e lo si dice,
    // invece di lasciare un PTT che non trasmette e nessuna spiegazione.
    setStatus(tr("Il microfono scelto non è più disponibile: uso il predefinito."));
    return m_mic->start();
}

void SessionManager::setMicDeviceId(const QString &id)
{
    if (m_micDeviceId == id)
        return;
    m_micDeviceId = id;

    // Se si sta trasmettendo si cambia sotto: chi corregge il microfono
    // sbagliato lo fa proprio mentre si accorge che è sbagliato.
    if (m_mic->isActive()) {
        m_mic->stop();
        startMicrophone();
        auto *ring = m_mic->isActive() ? m_mic->ring() : nullptr;
        const double rate = m_mic->sampleRate();
        QMetaObject::invokeMethod(m_tx, [this, ring, rate] {
            m_tx->setMicSource(ring, rate);
        });
    }
    emit txChanged();
}

double SessionManager::micLevel() const
{
    // Fuori trasmissione l'indicatore segue comunque il microfono, se è
    // aperto: è così che si regola il guadagno prima di premere il PTT.
    if (!m_tx)
        return 0.0;
    return m_transmitting ? m_tx->micPeak() : (m_mic ? m_mic->lastPeak() : 0.0f);
}

double SessionManager::txCompressionMeter() const
{
    return m_tx ? m_tx->compressionDb() : 0.0;
}

double SessionManager::txLevel() const
{
    return m_tx ? m_tx->outputPeak() : 0.0;
}

bool SessionManager::txCw() const
{
    const ChannelEntry *entry = m_channels.at(m_txChannel);
    if (!entry)
        return false;
    return entry->settings.mode == DemodMode::Cw || entry->settings.mode == DemodMode::Cwr;
}

QString SessionManager::txSummary() const
{
    const ChannelEntry *entry = m_channels.at(m_txChannel);
    if (!entry)
        return tr("nessun canale");

    // In megahertz, come il resto della radio: la stessa frequenza scritta in
    // kilohertz nel pannello e in megahertz sul display costringe a
    // convertire a mente proprio prima di premere il PTT.
    const QMetaEnum modes = QMetaEnum::fromType<DemodMode>();
    return QStringLiteral("%1 · %2 MHz")
        .arg(QString::fromLatin1(modes.valueToKey(static_cast<int>(entry->settings.mode))).toUpper())
        .arg(entry->frequencyHz / 1e6, 0, 'f', 6);
}

bool SessionManager::startRecording(const QString &path)
{
    if (!m_connected) {
        setStatus(tr("Nessuna sorgente connessa da registrare."));
        return false;
    }
    if (!m_capabilities.supportsRecording()) {
        setStatus(tr("Questa sorgente non consente la registrazione."));
        return false;
    }

    IqRecordingInfo info;
    info.centerFrequencyHz = m_centerFrequency;
    info.sampleRate = m_sampleRate;
    info.backendId = m_backendId;
    info.deviceName = m_deviceName;
    info.startedAt = QDateTime::currentDateTime();

    if (!m_recorder.start(info, path))
        return false;

    // Il tap si attacca solo a registrazione avviata: prima il writer non
    // sarebbe pronto e il thread DSP riempirebbe il ring nel vuoto.
    if (m_engine)
        m_engine->setRecorder(&m_recorder);

    setStatus(tr("Registrazione in corso: %1").arg(m_recorder.currentFile()));
    return true;
}

void SessionManager::stopRecording()
{
    if (!m_recorder.isRecording())
        return;

    // Prima si stacca il tap, poi si chiude: al contrario il writer potrebbe
    // ricevere campioni a file già chiuso.
    if (m_engine)
        m_engine->setRecorder(nullptr);
    m_recorder.stop();

    setStatus(tr("Registrazione salvata: %1").arg(m_recorder.currentFile()));
}

bool SessionManager::toggleRecording()
{
    if (m_recorder.isRecording()) {
        stopRecording();
        return false;
    }
    return startRecording();
}

bool SessionManager::startAudioRecording(const QString &path)
{
    if (!m_connected || !m_audio->isActive()) {
        setStatus(tr("Nessuna uscita audio attiva da registrare."));
        return false;
    }
    if (m_audioRecorder.isRecording())
        return true;

    if (!m_audioRecorder.startAudio(kInternalAudioRate, m_centerFrequency,
                                    m_audio->deviceName(), path))
        return false;
    m_engine->setAudioRecorder(&m_audioRecorder);
    setStatus(tr("Registrazione audio in corso: %1")
                  .arg(m_audioRecorder.currentFile()));
    return true;
}

void SessionManager::stopAudioRecording()
{
    if (!m_audioRecorder.isRecording())
        return;
    if (m_engine)
        m_engine->setAudioRecorder(nullptr);
    m_audioRecorder.stop();
    setStatus(tr("Registrazione audio salvata: %1")
                  .arg(m_audioRecorder.currentFile()));
}

bool SessionManager::toggleAudioRecording()
{
    if (m_audioRecorder.isRecording()) {
        stopAudioRecording();
        return false;
    }
    return startAudioRecording();
}

bool SessionManager::startNetworkAudio(const QString &protocol, const QString &host,
                                       int port, bool stereo)
{
    if (!m_connected || !m_engine) {
        setStatus(tr("Connetti prima una sorgente radio."));
        return false;
    }
    if (port <= 0 || port > 65'535) {
        setStatus(tr("La porta audio di rete deve essere tra 1 e 65535."));
        return false;
    }

    audio::NetworkAudioSink::Config config;
    const QString normalized = protocol.trimmed().toLower();
    config.protocol = normalized == QStringLiteral("tcp")
        ? audio::NetworkAudioSink::Protocol::TcpServer
        : audio::NetworkAudioSink::Protocol::Udp;
    config.host = host.trimmed();
    config.port = static_cast<quint16>(port);
    config.stereo = stereo;
    if (!m_networkAudio.start(config)) {
        setStatus(m_networkAudio.errorString());
        return false;
    }

    const audio::AudioNode dspMix{QStringLiteral("mix del DSP"),
                                  audio::AudioTag::Clean,
                                  m_engine->audioRing()};
    QString refusal;
    if (!m_audioGraph.connect(dspMix, audio::AudioSink::NetworkStream, &refusal)) {
        m_networkAudio.stop();
        setStatus(refusal);
        return false;
    }
    m_engine->setNetworkAudioSink(&m_networkAudio);
    setStatus(tr("Avvio audio di rete %1:%2…").arg(config.host).arg(config.port));
    emit networkAudioChanged();
    return true;
}

void SessionManager::stopNetworkAudio()
{
    if (m_engine)
        m_engine->setNetworkAudioSink(nullptr);
    if (!m_networkAudio.isActive() && m_networkAudio.status().value(QStringLiteral("detail")).toString().isEmpty())
        return;
    m_networkAudio.stop();
    emit networkAudioChanged();
}

QString SessionManager::scheduleAction(const QString &action, const QString &whenUtc,
                                       const QVariantMap &arguments)
{
    return m_scheduler.schedule(action, whenUtc, arguments);
}

bool SessionManager::cancelScheduledAction(const QString &id)
{
    return m_scheduler.cancel(id);
}

bool SessionManager::setScheduledActionEnabled(const QString &id, bool enabled)
{
    return m_scheduler.setEnabled(id, enabled);
}

bool SessionManager::removeScheduledAction(const QString &id)
{
    return m_scheduler.remove(id);
}

void SessionManager::clearScheduledHistory()
{
    m_scheduler.clearHistory();
}

void SessionManager::executeScheduledAction(const QString &id, const QString &action,
                                            const QVariantMap &arguments)
{
    bool succeeded = false;
    QString message;

    // Il pianificatore non prova mai a recuperare una radio disconnessa: una
    // riconnessione automatica può parlare alla porta seriale sbagliata. Chi
    // ha programmato il lavoro vede l'esito e decide consapevolmente.
    if ((action == QLatin1String("tune") || action == QLatin1String("scan")
         || action.endsWith(QLatin1String("-start"))) && !m_connected) {
        message = tr("Sorgente non connessa al momento della scadenza.");
    } else if ((action == QLatin1String("tune") || action == QLatin1String("scan")
                || action.endsWith(QLatin1String("-start"))) && m_transmitting) {
        // Non c'è una scorciatoia nel verso opposto: nessun evento
        // pianificato può cambiare sintonia o aprire un registratore mentre
        // la stazione è in TX. Non è un PTT implicito e non aggira le sicure.
        message = tr("Azione RX bloccata mentre la stazione trasmette.");
    } else if (action == QLatin1String("tune")) {
        const qint64 frequency = arguments.value(QStringLiteral("frequencyHz")).toLongLong();
        if (frequency <= 0) {
            message = tr("Frequenza pianificata non valida.");
        } else {
            tuneTo(frequency);
            const int mode = arguments.value(QStringLiteral("mode"), -1).toInt();
            if (mode >= 0 && m_channels.currentIndex() >= 0)
                setChannelMode(m_channels.currentIndex(), mode);
            succeeded = true;
            message = tr("Sintonizzata a %1 MHz.").arg(frequency / 1e6, 0, 'f', 6);
        }
    } else if (action == QLatin1String("scan")) {
        const qint64 start = arguments.value(QStringLiteral("startHz")).toLongLong();
        const qint64 end = arguments.value(QStringLiteral("endHz")).toLongLong();
        const qint64 step = arguments.value(QStringLiteral("stepHz")).toLongLong();
        const int dwell = arguments.value(QStringLiteral("dwellMs"), 350).toInt();
        succeeded = startScan(start, end, step, dwell);
        message = succeeded ? tr("Scansione avviata.")
                            : tr("Parametri della scansione non validi.");
    } else if (action == QLatin1String("record-iq-start")) {
        succeeded = m_recorder.isRecording()
                 || startRecording(arguments.value(QStringLiteral("path")).toString());
        message = succeeded ? tr("Registrazione IQ avviata.")
                            : tr("Registrazione IQ non disponibile.");
    } else if (action == QLatin1String("record-iq-stop")) {
        const bool wasRecording = m_recorder.isRecording();
        stopRecording();
        succeeded = true;
        message = wasRecording ? tr("Registrazione IQ arrestata.")
                               : tr("Registrazione IQ già ferma.");
    } else if (action == QLatin1String("record-audio-start")) {
        succeeded = m_audioRecorder.isRecording()
                 || startAudioRecording(arguments.value(QStringLiteral("path")).toString());
        message = succeeded ? tr("Registrazione audio avviata.")
                            : tr("Registrazione audio non disponibile.");
    } else if (action == QLatin1String("record-audio-stop")) {
        const bool wasRecording = m_audioRecorder.isRecording();
        stopAudioRecording();
        succeeded = true;
        message = wasRecording ? tr("Registrazione audio arrestata.")
                               : tr("Registrazione audio già ferma.");
    } else {
        // Dovrebbe essere irraggiungibile: OperationScheduler filtra le
        // azioni prima di emettere jobDue. Tenerlo qui rende il boundary
        // difensivo anche contro chiamate C++ future.
        message = tr("Azione pianificata non consentita.");
    }

    m_scheduler.complete(id, succeeded, message);
    setStatus(message);
}

bool SessionManager::addRemoteEndpoint(const QString &endpoint)
{
    const QString trimmed = endpoint.trimmed();
    if (trimmed.isEmpty())
        return false;

    if (!m_backend || !m_capabilities.remoteCapable()) {
        setStatus(tr("Questa sorgente non accetta indirizzi di rete."));
        return false;
    }

    const QVariant result = m_backend->nativeCommand(
        QStringLiteral("net.addEndpoint"), {{QStringLiteral("endpoint"), trimmed}});
    if (!result.isValid()) {
        setStatus(tr("Il backend non ha accettato l'indirizzo %1.").arg(trimmed));
        return false;
    }

    setStatus(tr("Indirizzo %1 aggiunto: avvia la ricerca.").arg(trimmed));
    return true;
}

QStringList SessionManager::remoteEndpoints() const
{
    if (!m_backend || !m_capabilities.remoteCapable())
        return {};
    return m_backend->nativeCommand(QStringLiteral("net.endpoints"), {}).toStringList();
}

QStringList SessionManager::modeNames() const
{
    static const QList<DemodMode> order = {
        DemodMode::Usb, DemodMode::Lsb, DemodMode::Cw, DemodMode::Cwr,
        DemodMode::Am, DemodMode::Sam, DemodMode::Fm, DemodMode::Nfm,
        DemodMode::DigU, DemodMode::DigL, DemodMode::Iq, DemodMode::Dsb,
    };
    QStringList names;
    names.reserve(order.size());
    for (DemodMode mode : order)
        names.append(demodModeName(mode));
    return names;
}

QStringList SessionManager::agcModeNames() const
{
    return {tr("Off"), tr("Fast"), tr("Medium"), tr("Slow"), tr("Long")};
}

QVariant SessionManager::nativeCommand(const QString &command, const QVariantMap &args)
{
    if (!m_backend)
        return QVariant();
    return m_backend->nativeCommand(command, args);
}

} // namespace dsdr::core
