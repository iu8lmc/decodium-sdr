// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — sessione: tiene insieme backend, DSP, audio e modelli.
//
// È l'unico oggetto che QML deve conoscere. Non include alcun header di
// backend concreto: parla solo con IRadioBackend e con il registro
// (CONSTITUTION §4).
#pragma once

// I tipi esposti come Q_PROPERTY devono essere completi: moc genera un
// metatype per ciascun puntatore e una forward declaration non basta.
#include "audio/AudioGraph.h"
#include "audio/AudioRouter.h"
#include "audio/NetworkAudioSink.h"
#include "core/TciServer.h"
#include "core/CapabilitiesInfo.h"
#include "core/ChannelModel.h"
#include "core/DeviceListModel.h"
#include "core/IqRecorder.h"
#include "core/IqAnalysisLab.h"
#include "core/AdsbController.h"
#include "core/AdsbReceiver.h"
#include "core/AprsController.h"
#include "core/AprsReceiver.h"
#include "core/AisController.h"
#include "core/AisReceiver.h"
#include "core/PocsagController.h"
#include "core/PocsagReceiver.h"
#include "core/AcarsController.h"
#include "core/AcarsReceiver.h"
#include "core/VorController.h"
#include "core/VorAsyncReceiver.h"
#include "core/SelcalController.h"
#include "core/SelcalReceiver.h"
#include "core/DscController.h"
#include "core/DscReceiver.h"
#include "core/NavtexController.h"
#include "core/NavtexReceiver.h"
#include "core/DecoderShutdown.h"
#include "core/BackendShutdownViewModel.h"
#include "core/IqModuleManager.h"
#include "core/LanguageManager.h"
#include "core/OperationScheduler.h"
#include "core/SpectrumFeed.h"
#include "dsp/ChannelProcessor.h"
#include "hal/Frames.h"

#include <QObject>
#include <QVariantList>
#include <QTimer>
#include <QElapsedTimer>
#include <QTcpServer>

#include <vector>

namespace dsdr::hal {
class IRadioBackend;
class RadioScout;
}

class QThread;
class QTcpSocket;

namespace dsdr::audio {
class MicSource;
}

#include "dsp/neural/ModelStore.h"

namespace dsdr::dsp::neural {
class NeuralNrStage;
}

namespace dsdr::core {

class DspEngine;
class AprsReceiver;
class TxEngine;

class TxProfiles;
class BandConditions;

class SessionManager : public QObject, public TciRadio
{
    Q_OBJECT
    Q_PROPERTY(QStringList iqModuleNames READ iqModuleNames NOTIFY iqModuleNamesChanged)
    Q_PROPERTY(QVariantList iqModuleCatalog READ iqModuleCatalog NOTIFY iqModuleCatalogChanged)
    Q_PROPERTY(QStringList iqModuleDirectories READ iqModuleDirectories
               NOTIFY iqModuleCatalogChanged)
    Q_PROPERTY(QVariantList scheduledJobs READ scheduledJobs NOTIFY scheduledJobsChanged)

    Q_PROPERTY(QVariantList availableBackends READ availableBackends CONSTANT)
    Q_PROPERTY(QString backendId READ backendId NOTIFY backendChanged)
    Q_PROPERTY(QString backendName READ backendName NOTIFY backendChanged)

    Q_PROPERTY(dsdr::core::DeviceListModel *devices READ devices CONSTANT)
    Q_PROPERTY(dsdr::core::ChannelModel *channels READ channels CONSTANT)
    Q_PROPERTY(dsdr::core::CapabilitiesInfo *capabilities READ capabilities CONSTANT)
    Q_PROPERTY(dsdr::core::SpectrumFeed *spectrum READ spectrum CONSTANT)
    Q_PROPERTY(dsdr::core::SpectrumFeed *audioSpectrum READ audioSpectrum CONSTANT)

    // ── Dinamica della voce (SPEC-005 §4.1) ─────────────────────────────
    Q_PROPERTY(bool gateEnabled READ gateEnabled WRITE setGateEnabled NOTIFY dynamicsChanged)
    Q_PROPERTY(double gateThresholdDb READ gateThresholdDb WRITE setGateThresholdDb
                   NOTIFY dynamicsChanged)
    Q_PROPERTY(double gateOpening READ gateOpening NOTIFY txMetersChanged)
    Q_PROPERTY(bool levellerEnabled READ levellerEnabled WRITE setLevellerEnabled
                   NOTIFY dynamicsChanged)
    Q_PROPERTY(double levellerTargetDb READ levellerTargetDb WRITE setLevellerTargetDb
                   NOTIFY dynamicsChanged)
    Q_PROPERTY(double levellerGainDb READ levellerGainDb NOTIFY txMetersChanged)
    Q_PROPERTY(bool limiterEnabled READ limiterEnabled WRITE setLimiterEnabled
                   NOTIFY dynamicsChanged)
    Q_PROPERTY(double limiterCeilingDb READ limiterCeilingDb WRITE setLimiterCeilingDb
                   NOTIFY dynamicsChanged)
    Q_PROPERTY(double limiterReductionDb READ limiterReductionDb NOTIFY txMetersChanged)
    Q_PROPERTY(double limiterLatencyMs READ limiterLatencyMs NOTIFY dynamicsChanged)

    // ── Compressore multibanda della voce (SPEC-005 §4.1) ───────────────
    //
    // Quattro bande, un comando solo. Sedici manopole sono il motivo per cui
    // un multibanda resta spento nella maggior parte delle stazioni che ce
    // l'hanno: nessuno sa da dove cominciare.
    Q_PROPERTY(bool cfcEnabled READ cfcEnabled WRITE setCfcEnabled NOTIFY cfcChanged)
    Q_PROPERTY(double cfcPunch READ cfcPunch WRITE setCfcPunch NOTIFY cfcChanged)
    Q_PROPERTY(int cfcBandCount READ cfcBandCount CONSTANT)
    Q_PROPERTY(QVariantList cfcReduction READ cfcReduction NOTIFY txMetersChanged)

    // ── Registra e riascolta (SPEC-005 §4.3) ────────────────────────────
    //
    // Un trasmettitore non si regola ascoltandosi: mentre si parla si sente la
    // propria voce per conduzione ossea, non quella che esce dall'antenna. Il
    // rimedio classico è un secondo ricevitore; qui sono gli ultimi dieci
    // secondi, registrati da sé mentre si trasmette, riascoltabili prima e
    // dopo la catena.
    Q_PROPERTY(bool voiceRecordingReady READ voiceRecordingReady NOTIFY voicePlaybackChanged)
    Q_PROPERTY(double voiceRecordedSeconds READ voiceRecordedSeconds
                   NOTIFY voicePlaybackChanged)
    Q_PROPERTY(double voiceRecordingCapacitySeconds READ voiceRecordingCapacitySeconds
                   CONSTANT)
    Q_PROPERTY(bool voicePlaying READ voicePlaying NOTIFY voicePlaybackChanged)
    Q_PROPERTY(double voicePlaybackPosition READ voicePlaybackPosition
                   NOTIFY voicePlaybackChanged)
    Q_PROPERTY(int voicePlaybackSource READ voicePlaybackSource
                   WRITE setVoicePlaybackSource NOTIFY voicePlaybackChanged)

    // ── Monitor e confronto prima/dopo (SPEC-005 §4.3) ──────────────────
    //
    // Il monitor suona solo mentre si trasmette: in mezzo duplex la ricezione
    // tace comunque, quindi non si scontra con niente e non c'è modo di
    // lasciarlo acceso per sbaglio.
    Q_PROPERTY(bool monitorEnabled READ monitorEnabled WRITE setMonitorEnabled
                   NOTIFY voicePlaybackChanged)
    Q_PROPERTY(double monitorLevel READ monitorLevel WRITE setMonitorLevel
                   NOTIFY voicePlaybackChanged)
    Q_PROPERTY(int voiceSpectrumBins READ voiceSpectrumBins CONSTANT)
    Q_PROPERTY(double voiceSpectrumSpanHz READ voiceSpectrumSpanHz CONSTANT)
    Q_PROPERTY(QVariantList voiceSpectrumDry READ voiceSpectrumDry NOTIFY txMetersChanged)
    Q_PROPERTY(QVariantList voiceSpectrumWet READ voiceSpectrumWet NOTIFY txMetersChanged)

    // ── Equalizzatore dell'ascolto (SPEC-005 §4.1) ──────────────────────
    //
    // Cinque campane sul percorso che arriva alle cuffie. Non su quello dei
    // decoder, che resta lineare: equalizzare prima di un decodificatore non
    // migliora niente e rovina la stima del rapporto segnale-rumore.
    Q_PROPERTY(bool audioEqEnabled READ audioEqEnabled WRITE setAudioEqEnabled
                   NOTIFY audioEqChanged)
    Q_PROPERTY(int audioEqBandCount READ audioEqBandCount CONSTANT)

    // ── Equalizzatore della trasmissione (SPEC-005 §4.1) ────────────────
    //
    // Le stesse cinque campane, sull'altra catena. Sta dopo gate, leveller e
    // compressore: un equalizzatore in testa equalizzerebbe il respiro della
    // stanza insieme alla voce.
    Q_PROPERTY(bool txEqEnabled READ txEqEnabled WRITE setTxEqEnabled NOTIFY txEqChanged)
    Q_PROPERTY(int txEqBandCount READ txEqBandCount CONSTANT)

    // ── Profili di trasmissione (SPEC-005 §4.4) ─────────────────────────
    //
    // Il profilo cambia da sé quando cambia il modo, e prima di uscirne si
    // salva: non è un preset di fabbrica da cui si esce, è la memoria di come
    // piace quel modo.
    // ── Il blocco «Plugin» (SPEC-005 §4.5) ──────────────────────────────
    //
    // `pluginHostAvailable` è falso quando l'ospite non è stato costruito:
    // allora il blocco non compare affatto, invece di comparire spento
    // (CONSTITUTION §7).
    Q_PROPERTY(bool pluginHostAvailable READ pluginHostAvailable CONSTANT)
    Q_PROPERTY(bool pluginEnabled READ pluginEnabled WRITE setPluginEnabled
                   NOTIFY pluginChanged)
    Q_PROPERTY(QString pluginName READ pluginName NOTIFY pluginChanged)
    Q_PROPERTY(QString pluginPath READ pluginPath NOTIFY pluginChanged)
    Q_PROPERTY(QVariantList pluginList READ pluginList NOTIFY pluginListChanged)
    Q_PROPERTY(QVariantList pluginParameters READ pluginParameters NOTIFY pluginChanged)
    Q_PROPERTY(bool pluginScanning READ pluginScanning NOTIFY pluginListChanged)
    Q_PROPERTY(QString pluginTrouble READ pluginTrouble NOTIFY pluginChanged)

    /// Il registro delle condizioni: com'è messa la banda oggi rispetto a
    /// com'è di solito (SPEC-003 §9).
    Q_PROPERTY(dsdr::core::BandConditions *conditions READ conditions CONSTANT)

    Q_PROPERTY(int txProfile READ txProfile NOTIFY txProfileChanged)
    Q_PROPERTY(QString txProfileName READ txProfileName NOTIFY txProfileChanged)
    Q_PROPERTY(int ssbProfile READ ssbProfile WRITE setSsbProfile NOTIFY txProfileChanged)
    Q_PROPERTY(bool txProfileLocked READ txProfileLocked NOTIFY txProfileChanged)

    // ── Analisi dell'audio ──────────────────────────────────────────────
    Q_PROPERTY(double audioToneHz READ audioToneHz NOTIFY audioToneChanged)
    Q_PROPERTY(double audioToneDb READ audioToneDb NOTIFY audioToneChanged)
    Q_PROPERTY(double audioThdPercent READ audioThdPercent NOTIFY audioToneChanged)
    Q_PROPERTY(double audioPeakDb READ audioPeakDb NOTIFY audioLevelsChanged)
    Q_PROPERTY(double audioRmsDb READ audioRmsDb NOTIFY audioLevelsChanged)

    /// Lo spettro di ciò che si sta trasmettendo. In mezzo duplex la radio si
    /// assorda mentre trasmette: senza questo, il panadattatore resterebbe una
    /// riga piatta proprio nei secondi in cui servirebbe di più.
    Q_PROPERTY(dsdr::core::SpectrumFeed *txSpectrum READ txSpectrum CONSTANT)
    Q_PROPERTY(dsdr::audio::AudioRouter *audio READ audio CONSTANT)
    Q_PROPERTY(dsdr::core::IqAnalysisLab *iqAnalysis READ iqAnalysis CONSTANT)
    Q_PROPERTY(QString shutdownBackendMessage READ shutdownBackendMessage NOTIFY shutdownStateChanged)
    Q_PROPERTY(bool shutdownBackendRetryAllowed READ shutdownBackendRetryAllowed NOTIFY shutdownStateChanged)
    Q_PROPERTY(bool shutdownPending READ shutdownPending NOTIFY shutdownStateChanged)
    Q_PROPERTY(bool shutdownFencePassed READ shutdownFencePassed NOTIFY shutdownStateChanged)
    Q_PROPERTY(dsdr::core::AdsbController *adsb READ adsb CONSTANT)
    Q_PROPERTY(dsdr::core::AprsController *aprs READ aprs CONSTANT)
    Q_PROPERTY(dsdr::core::AisController *ais READ ais CONSTANT)
    Q_PROPERTY(dsdr::core::PocsagController *pocsag READ pocsag CONSTANT)
    Q_PROPERTY(dsdr::core::AcarsController *acars READ acars CONSTANT)
    Q_PROPERTY(dsdr::core::VorController *vor READ vor CONSTANT)
    Q_PROPERTY(dsdr::core::SelcalController *selcal READ selcal CONSTANT)
    Q_PROPERTY(dsdr::core::DscController *dsc READ dsc CONSTANT)
    Q_PROPERTY(dsdr::core::NavtexController *navtex READ navtex CONSTANT)
    Q_PROPERTY(dsdr::core::IqRecorder *recorder READ recorder CONSTANT)
    Q_PROPERTY(dsdr::core::IqRecorder *audioRecorder READ audioRecorder CONSTANT)
    Q_PROPERTY(bool networkAudioActive READ networkAudioActive NOTIFY networkAudioChanged)
    Q_PROPERTY(QVariantMap networkAudioStatus READ networkAudioStatus NOTIFY networkAudioChanged)
    Q_PROPERTY(dsdr::core::LanguageManager *language READ language CONSTANT)

    Q_PROPERTY(bool connected READ isConnected NOTIFY connectionChanged)
    Q_PROPERTY(bool discovering READ isDiscovering NOTIFY discoveringChanged)
    Q_PROPERTY(bool transmitting READ isTransmitting NOTIFY transmittingChanged)
    Q_PROPERTY(QString deviceName READ deviceName NOTIFY connectionChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    Q_PROPERTY(bool scanning READ isScanning NOTIFY scanningChanged)
    Q_PROPERTY(QVariantList scanResults READ scanResults NOTIFY scanResultsChanged)
    Q_PROPERTY(bool priorityScanning READ priorityScanning NOTIFY scanningChanged)
    Q_PROPERTY(QString priorityScanState READ priorityScanState NOTIFY priorityScanStateChanged)

    // ── Radio viste in rete ─────────────────────────────────────────────
    //
    // Non sono device: sono radio che esistono e che questa versione non sa
    // ancora aprire. Stanno in un elenco a parte proprio per questo — in
    // quello dei device finisce solo ciò che si può usare (CONSTITUTION §7) —
    // e servono a rispondere alla domanda «l'ho collegata, perché non la
    // vedo?», che altrimenti non ha risposta.
    Q_PROPERTY(QVariantList networkRadios READ networkRadios NOTIFY networkRadiosChanged)
    Q_PROPERTY(bool scoutingNetwork READ scoutingNetwork NOTIFY networkRadiosChanged)
    Q_PROPERTY(bool rigctlRunning READ rigctlRunning NOTIFY rigctlChanged)
    Q_PROPERTY(int rigctlPort READ rigctlPort NOTIFY rigctlChanged)
    // Il server TCI: la porta a cui si collegano logger e programmi dei
    // modi digitali, come farebbero con ExpertSDR.
    Q_PROPERTY(bool tciRunning READ tciRunning NOTIFY tciChanged)
    Q_PROPERTY(QVariantList tciPorts READ tciPorts NOTIFY tciChanged)
    Q_PROPERTY(int tciClients READ tciClients NOTIFY tciChanged)

    Q_PROPERTY(qint64 centerFrequency READ centerFrequency WRITE setCenterFrequency
                   NOTIFY centerFrequencyChanged)
    Q_PROPERTY(double sampleRate READ sampleRate WRITE setSampleRate NOTIFY sampleRateChanged)

    // ── Macchina del tempo ──────────────────────────────────────────────
    //
    // Il motore tiene in memoria gli ultimi secondi di banda: `replayDelay`
    // dice di quanto si sta ascoltando indietro, `replayHistory` fin dove si
    // potrebbe tornare. Sono due numeri diversi e vanno mostrati entrambi:
    // promettere trenta secondi dieci secondi dopo la connessione sarebbe una
    // bugia che si scopre solo premendo.
    Q_PROPERTY(double replayDelaySeconds READ replayDelaySeconds NOTIFY replayChanged)
    Q_PROPERTY(double replayHistorySeconds READ replayHistorySeconds NOTIFY replayChanged)
    Q_PROPERTY(double replayCapacitySeconds READ replayCapacitySeconds NOTIFY sampleRateChanged)
    Q_PROPERTY(bool replaying READ replaying NOTIFY replayChanged)

    // ── Noise blanker, di catena e non di canale (SPEC-003 §4) ──────────
    Q_PROPERTY(bool noiseBlanker READ noiseBlanker NOTIFY noiseBlankerChanged)
    Q_PROPERTY(double noiseBlankerThreshold READ noiseBlankerThreshold
                   NOTIFY noiseBlankerChanged)
    Q_PROPERTY(double noiseBlankerActivity READ noiseBlankerActivity NOTIFY replayChanged)

    // ── Salute del collegamento ─────────────────────────────────────────
    //
    // Quanto del flusso atteso sta arrivando davvero, da 0 a 1, e se la
    // sorgente sta dall'altra parte di una rete. Il secondo serve al primo:
    // su una radio attaccata al bus il rapporto sta incollato a uno e mostrarlo
    // sarebbe un numero che non dice mai niente.
    Q_PROPERTY(double streamHealth READ streamHealth NOTIFY streamHealthChanged)
    Q_PROPERTY(bool streamOverNetwork READ streamOverNetwork NOTIFY connectionChanged)

    // ── Guardia contro la saturazione (SPEC-003 §3) ─────────────────────
    Q_PROPERTY(bool overloaded READ overloaded NOTIFY overloadChanged)
    Q_PROPERTY(double peakDbfs READ peakDbfs NOTIFY overloadChanged)
    Q_PROPERTY(int overloadMode READ overloadMode WRITE setOverloadMode NOTIFY overloadChanged)

    /// Il device offre un modo di togliere guadagno dalla HAL. Finché è falso
    /// la guardia può solo avvertire — e la UI deve dirlo, invece di mostrare
    /// un automatismo che non scatterà mai (CONSTITUTION §7).
    Q_PROPERTY(bool canCorrectGain READ canCorrectGain NOTIFY connectionChanged)

    // ── Misure di trasmissione ──────────────────────────────────────────
    //
    // Arrivano dal seam con `meterUpdate`, e finora non le raccoglieva
    // nessuno: i campi c'erano in `MeterFrame` e si fermavano lì. Uno
    // strumento di potenza senza queste è un disegno.
    //
    // `txMetersAvailable` distingue «zero watt» da «non lo so», che su un
    // wattmetro sono cose opposte: il primo si mostra, il secondo si dichiara
    // (CONSTITUTION §7). Diventa vero quando un backend manda una misura di
    // potenza, e torna falso quando la sessione si chiude.
    Q_PROPERTY(bool txMetersAvailable READ txMetersAvailable NOTIFY txMetersChanged)
    Q_PROPERTY(double txForwardWatt READ txForwardWatt NOTIFY txMetersChanged)
    Q_PROPERTY(double txReflectedWatt READ txReflectedWatt NOTIFY txMetersChanged)
    Q_PROPERTY(double txSwr READ txSwr NOTIFY txMetersChanged)

    // ── Stadio neurale (SPEC-003 §8) ────────────────────────────────────
    //
    // `neuralAvailable` è una proprietà della compilazione: senza il motore la
    // UI non mostra l'interruttore, invece di offrirne uno che non può fare
    // nulla (CONSTITUTION §7).
    Q_PROPERTY(bool neuralAvailable READ neuralAvailable CONSTANT)
    Q_PROPERTY(bool neuralEnabled READ neuralEnabled NOTIFY neuralChanged)
    Q_PROPERTY(double neuralLoad READ neuralLoad NOTIFY neuralChanged)

    /// Lo stato dello stadio, come nome: Bypass, Warmup, Engaged, Degraded.
    /// La UI ne fa un distintivo — chi lo vede giallo sa che la macchina non
    /// ce la fa, invece di credere che la riduzione sia accesa.
    Q_PROPERTY(QString neuralState READ neuralState NOTIFY neuralChanged)
    Q_PROPERTY(double neuralLatencyMs READ neuralLatencyMs NOTIFY neuralChanged)
    Q_PROPERTY(double neuralIntensity READ neuralIntensity WRITE setNeuralIntensity
                   NOTIFY neuralChanged)
    Q_PROPERTY(dsdr::dsp::neural::ModelStore *neuralModels READ neuralModels CONSTANT)

    /// Come è collegato l'audio, in forma leggibile: serve a rispondere alla
    /// domanda «quello che sto registrando è passato dalla rete?».
    Q_PROPERTY(QStringList audioRoutes READ audioRoutes NOTIFY connectionChanged)

    // ── Trasmissione ────────────────────────────────────────────────────
    //
    // Esistono sempre, ma la UI le mostra solo se `capabilities.canTransmit`:
    // un pannello TX disabilitato su un ricevitore puro sarebbe una promessa
    // non mantenuta (CONSTITUTION §7).
    //
    // Il canale di trasmissione è uno dei canali di ricezione — il suo, non
    // un'entità separata: si trasmette dove si stava ascoltando, con il modo
    // con cui si stava ascoltando, che è ciò che l'operatore si aspetta.
    Q_PROPERTY(int txChannel READ txChannel WRITE setTxChannel NOTIFY txChanged)
    Q_PROPERTY(double micGainDb READ micGainDb WRITE setMicGainDb NOTIFY txChanged)
    Q_PROPERTY(double txCompressionDb READ txCompressionDb WRITE setTxCompressionDb
                   NOTIFY txChanged)
    Q_PROPERTY(double txDrive READ txDrive WRITE setTxDrive NOTIFY txChanged)
    Q_PROPERTY(bool micActive READ micActive NOTIFY txChanged)
    Q_PROPERTY(QString micDeviceName READ micDeviceName NOTIFY txChanged)

    /// Gli ingressi audio disponibili e quello scelto per la trasmissione.
    ///
    /// Non basta prendere il predefinito di sistema: su una macchina con dei
    /// cavi audio virtuali — e chi usa i modi digitali ne ha sempre — il
    /// predefinito è quasi mai il microfono, e si finisce a trasmettere quello
    /// che passa di lì senza capire perché.
    Q_PROPERTY(QVariantList micDevices READ micDevices NOTIFY txChanged)
    Q_PROPERTY(QString micDeviceId READ micDeviceId WRITE setMicDeviceId NOTIFY txChanged)
    Q_PROPERTY(double micLevel READ micLevel NOTIFY txMetersChanged)
    Q_PROPERTY(double txCompressionMeter READ txCompressionMeter NOTIFY txMetersChanged)
    Q_PROPERTY(double txLevel READ txLevel NOTIFY txMetersChanged)

    /// Trasmissione di prova in corso, e quanti secondi restano prima che la
    /// sicura la chiuda.
    Q_PROPERTY(bool tuning READ tuning NOTIFY txChanged)
    Q_PROPERTY(int tuneSecondsLeft READ tuneSecondsLeft NOTIFY txMetersChanged)

    /// In CW il PTT non basta: serve il tasto, e la UI deve mostrarlo. La
    /// distinzione la fa il modo del canale di trasmissione, non l'operatore.
    Q_PROPERTY(bool txCw READ txCw NOTIFY txChanged)
    /// Modo e frequenza su cui si trasmetterebbe adesso, già formattati: chi
    /// preme il PTT deve poterlo leggere senza cercarlo altrove.
    Q_PROPERTY(QString txSummary READ txSummary NOTIFY txChanged)

    /// Quanto guadagno la guardia ha tolto finora, in dB.
    Q_PROPERTY(double gainReductionDb READ gainReductionDb NOTIFY overloadChanged)
    Q_PROPERTY(int spectrumAveraging READ spectrumAveraging WRITE setSpectrumAveraging
                   NOTIFY spectrumAveragingChanged)

public:
    explicit SessionManager(QObject *parent = nullptr, std::unique_ptr<AisReceiver> aisReceiver = {},
                            std::unique_ptr<PocsagReceiver> pocsagReceiver = {},
                            std::unique_ptr<AcarsReceiver> acarsReceiver = {},
                            std::unique_ptr<VorAsyncReceiver> vorReceiver = {},
                            std::unique_ptr<SelcalReceiver> selcalReceiver = {},
                            std::unique_ptr<DscReceiver> dscReceiver = {},
                            std::unique_ptr<NavtexReceiver> navtexReceiver = {},
                            std::unique_ptr<AdsbReceiver> adsbReceiver = {},
                            std::unique_ptr<AprsReceiver> aprsReceiver = {});
    ~SessionManager() override;
    bool shutdownPending() const noexcept { return m_shutdownPending; }
    bool shutdownFencePassed() const noexcept { return m_shutdownFencePassed && !m_externalShutdownPending; }
    // External optional decoders must finish before the QML window can close.
    bool coreShutdownFencePassed() const noexcept { return m_shutdownFencePassed; }
    bool externalShutdownPending() const noexcept { return m_externalShutdownPending; }
    // Optional IQ consumers are attached on the engine's own thread.
    DspEngine *dspEngineForOptionalDecoder() const noexcept { return m_engine; }
    void setExternalShutdownPending(bool pending);
    Q_INVOKABLE void requestShutdown();
    Q_INVOKABLE void retryBackendShutdown();
    QString shutdownBackendMessage() const { return m_shutdownBackendMessage; }
    bool shutdownBackendRetryAllowed() const noexcept { return m_shutdownBackendRetryAllowed; }

    QVariantList availableBackends() const;
    QString backendId() const { return m_backendId; }
    QString backendName() const;

    DeviceListModel *devices() { return &m_devices; }
    ChannelModel *channels() { return &m_channels; }
    CapabilitiesInfo *capabilities() { return &m_capabilities; }
    SpectrumFeed *spectrum() const;

    /// Lo spettro dell'audio che si sta ascoltando: passa dai filtri del
    /// canale, dall'AGC e dalla riduzione di rumore, quindi mostra quello che
    /// esce dagli altoparlanti e non quello che arriva dall'antenna.
    SpectrumFeed *audioSpectrum() const;

    /// La riga più forte dello spettro audio, e il suo livello. Zero quando
    /// non c'è niente che emerga dal fondo: un tono inventato è peggio di
    /// nessun tono.
    double audioToneHz() const { return m_audioToneHz; }
    double audioToneDb() const { return m_audioToneDb; }

    /// Distorsione armonica totale in percentuale, o −1 quando non c'è un tono
    /// su cui misurarla. Su del rumore le «armoniche» sono altro rumore, e il
    /// numero che ne uscirebbe sarebbe preciso e privo di significato.
    double audioThdPercent() const { return m_audioThdPercent; }

    /// Picco e valore efficace dell'audio, in dBFS. La distanza fra i due è il
    /// fattore di cresta: su una voce sta attorno ai dodici decibel, su una
    /// portante a tre.
    double audioPeakDb() const { return m_audioPeakDb; }
    double audioRmsDb() const { return m_audioRmsDb; }

    bool gateEnabled() const;
    void setGateEnabled(bool enabled);
    double gateThresholdDb() const;
    void setGateThresholdDb(double db);
    double gateOpening() const;

    bool levellerEnabled() const;
    void setLevellerEnabled(bool enabled);
    double levellerTargetDb() const;
    void setLevellerTargetDb(double db);
    double levellerGainDb() const;

    bool limiterEnabled() const;
    void setLimiterEnabled(bool enabled);
    double limiterCeilingDb() const;
    void setLimiterCeilingDb(double db);
    double limiterReductionDb() const;
    double limiterLatencyMs() const;

    bool cfcEnabled() const;
    void setCfcEnabled(bool enabled);
    double cfcPunch() const;
    void setCfcPunch(double punch);
    int cfcBandCount() const;

    /// Di quanto sta abbassando ogni banda, in decibel. È la misura che dice
    /// quale parte della voce sta lavorando, ed è quella che si guarda invece
    /// di fidarsi dell'orecchio.
    QVariantList cfcReduction() const;

    bool audioEqEnabled() const;
    void setAudioEqEnabled(bool enabled);
    int audioEqBandCount() const;

    /// Una campana: frequenza in hertz, guadagno in decibel, Q.
    ///
    /// Tre numeri e non un oggetto perché sono i tre gradi di libertà di un
    /// punto trascinabile su una curva — dove sta, quanto è alto, quanto è
    /// stretto — ed è così che li manda l'editor.
    bool monitorEnabled() const;
    void setMonitorEnabled(bool enabled);
    double monitorLevel() const;
    void setMonitorLevel(double level);
    int voiceSpectrumBins() const;
    double voiceSpectrumSpanHz() const;
    QVariantList voiceSpectrumDry() const;
    QVariantList voiceSpectrumWet() const;

    bool voiceRecordingReady() const;
    double voiceRecordedSeconds() const;
    double voiceRecordingCapacitySeconds() const;
    bool voicePlaying() const;
    double voicePlaybackPosition() const;
    int voicePlaybackSource() const;
    void setVoicePlaybackSource(int source);

    /// Riascolta gli ultimi secondi: 0 la voce com'era, 1 quella che parte
    /// verso la radio. Mentre suona, la ricezione tace — un riascolto
    /// mescolato al fruscio della banda non si giudica.
    Q_INVOKABLE void playVoiceRecording(int source = 1);
    Q_INVOKABLE void stopVoiceRecording();

    BandConditions *conditions() const { return m_conditions; }

    bool pluginHostAvailable() const;
    bool pluginEnabled() const;
    void setPluginEnabled(bool enabled);
    QString pluginName() const;
    QString pluginPath() const;
    QVariantList pluginList() const { return m_pluginList; }
    QVariantList pluginParameters() const;
    bool pluginScanning() const { return m_pluginScanning; }
    QString pluginTrouble() const;

    /// Cerca i plugin installati. Asincrono: su una macchina con cento plugin
    /// vuol dire aprire cento librerie, e bloccare l'interfaccia per quel
    /// tempo non è accettabile.
    Q_INVOKABLE void scanPlugins();
    Q_INVOKABLE void loadPlugin(const QString &path);
    Q_INVOKABLE void setPluginParameter(int index, double value);

    int txProfile() const;
    QString txProfileName() const;
    int ssbProfile() const;
    void setSsbProfile(int profile);

    /// Vero quando il modo non lascia scelta: sui dati e in CW la catena va
    /// spenta, e offrire un'alternativa suggerirebbe che ci sia un caso in cui
    /// accenderla convenga.
    bool txProfileLocked() const;

    /// Riporta il profilo in corso com'era di fabbrica.
    Q_INVOKABLE void restoreTxProfile();

    bool txEqEnabled() const;
    void setTxEqEnabled(bool enabled);
    int txEqBandCount() const;
    Q_INVOKABLE void setTxEqBand(int index, double frequencyHz, double gainDb, double q);
    Q_INVOKABLE double txEqFrequency(int index) const;
    Q_INVOKABLE double txEqGainDb(int index) const;
    Q_INVOKABLE double txEqQ(int index) const;
    Q_INVOKABLE double txEqResponseDb(double frequencyHz) const;
    Q_INVOKABLE void resetTxEq();

    Q_INVOKABLE void setAudioEqBand(int index, double frequencyHz, double gainDb, double q);
    Q_INVOKABLE double audioEqFrequency(int index) const;
    Q_INVOKABLE double audioEqGainDb(int index) const;
    Q_INVOKABLE double audioEqQ(int index) const;

    /// La risposta dell'insieme, in decibel, alla frequenza data.
    ///
    /// La calcola il filtro dai propri coefficienti: una curva disegnata da
    /// una seconda formula mostrerebbe, il giorno che la campana cambia, un
    /// filtro diverso da quello che si sente.
    Q_INVOKABLE double audioEqResponseDb(double frequencyHz) const;

    /// Riporta tutte le campane a zero senza spegnere l'equalizzatore: è il
    /// gesto con cui si ricomincia, e spegnerlo sarebbe un gesto diverso.
    Q_INVOKABLE void resetAudioEq();

    /// Gli ultimi campioni audio, ridotti a `points` valori fra −1 e 1.
    ///
    /// `spanMs` è la base dei tempi: quanti millisecondi di audio stanno in
    /// tutta la larghezza. Senza, un oscilloscopio mostra sempre la stessa
    /// finestra e su un tono di ottocento hertz ci finiscono settanta cicli —
    /// che a cinquecento punti diventano una banda piena, cioè niente.
    ///
    /// `trigger` aggancia il disegno alla prima salita per lo zero. Su un
    /// segnale periodico la traccia sta ferma e si legge; senza, scivola di
    /// lato a ogni fotogramma e non si distingue una forma d'onda dal rumore.
    ///
    /// La riduzione non è una decimazione: di ogni gruppo si prende il
    /// campione di modulo maggiore, così una punta che dura un campione solo
    /// resta visibile. Prendendone uno ogni N si mostrerebbe una forma d'onda
    /// più pulita di quella che c'è, e sarebbe una bugia proprio sul dettaglio
    /// che si sta cercando.
    ///
    /// Il ring lo si svuota qui, sul thread GUI: è il suo unico consumatore.
    Q_INVOKABLE QVariantList audioWaveform(int points = 512, double spanMs = 20.0,
                                           bool trigger = true);
    SpectrumFeed *txSpectrum() const;
    audio::AudioRouter *audio() const { return m_audio; }
    IqAnalysisLab *iqAnalysis() { return &m_iqAnalysis; }
    AdsbController *adsb() const { return m_adsb; }
    AprsController *aprs() const { return m_aprs; }
    AisController *ais() const { return m_ais; }
    PocsagController *pocsag() const { return m_pocsag; }
    AcarsController *acars() const { return m_acars; }
    VorController *vor() const { return m_vor; }
    SelcalController *selcal() const { return m_selcal; }
    DscController *dsc() const { return m_dsc; }
    NavtexController *navtex() const { return m_navtex; }
    IqRecorder *recorder() { return &m_recorder; }
    IqRecorder *audioRecorder() { return &m_audioRecorder; }
    bool networkAudioActive() const { return m_networkAudio.isActive(); }
    QVariantMap networkAudioStatus() const { return m_networkAudio.status(); }
    LanguageManager *language() { return &m_language; }

    bool isConnected() const { return m_connected; }
    bool isDiscovering() const { return m_discovering; }
    bool isTransmitting() const { return m_transmitting; }
    QString deviceName() const { return m_deviceName; }
    QString statusMessage() const { return m_statusMessage; }
    bool isScanning() const { return m_scanning; }
    QVariantList scanResults() const { return m_scanResults; }
    bool priorityScanning() const { return m_scanning && m_priorityScan; }
    QString priorityScanState() const { return m_priorityScanState; }
    Q_INVOKABLE qint64 currentChannelFrequency() const;
    bool rigctlRunning() const { return m_rigctlServer.isListening(); }
    int rigctlPort() const { return m_rigctlServer.serverPort(); }
    bool tciRunning() const { return m_tciServer.isRunning(); }
    QVariantList tciPorts() const;
    int tciClients() const { return m_tciServer.clientCount(); }
    TciServer *tciServer() { return &m_tciServer; }

    // TciRadio: quello che il server TCI chiede alla sessione.
    TciRadio::State tciState() const override;
    void tciSetVfo(qint64 hz) override;
    void tciSetDds(qint64 hz) override;
    void tciSetMode(DemodMode mode) override;
    void tciSetFilter(int lowHz, int highHz) override;
    bool tciStartAudio(TciRadio::TxBuffer ring) override;
    bool tciSetPtt(bool transmit) override;
    void tciSetDrive(int percent) override;

    qint64 centerFrequency() const { return m_centerFrequency; }
    void setCenterFrequency(qint64 hz);
    double sampleRate() const { return m_sampleRate; }
    void setSampleRate(double rate);

    /// Quante FFT si mediano per riga di waterfall.
    ///
    /// Il valore vive in `SpectrumFeed`, che sta sul thread del DSP: la UI non
    /// può legarcisi direttamente — QML rifiuta di connettersi a un oggetto di
    /// un altro thread, e avrebbe ragione. Passa di qui, dove una copia sul
    /// thread della UI risponde alle letture e il feed riceve solo la scrittura,
    /// che è atomica di suo.
    int spectrumAveraging() const { return m_spectrumAveraging; }
    void setSpectrumAveraging(int frames);

    // ── Azioni dalla UI ─────────────────────────────────────────────────

    Q_INVOKABLE void selectBackend(const QString &backendId);
    Q_INVOKABLE void startDiscovery();

    /// Cerca in rete le radio delle famiglie che conosciamo, anche quelle che
    /// non sappiamo aprire.
    Q_INVOKABLE void scoutNetwork(int seconds = 6);

    /// Prova a parlare con una radio trovata in rete: apre il canale di
    /// comando, ascolta quello che la radio dice di sé e lo rimette
    /// nell'elenco. Dal «c'è» al «ci parlo», che è la differenza fra un
    /// problema di rete e un problema di programma.
    Q_INVOKABLE void probeNetworkRadio(const QString &address);
    QVariantList networkRadios() const { return m_networkRadios; }
    bool scoutingNetwork() const;
    Q_INVOKABLE void connectToDevice(int deviceRow);
    Q_INVOKABLE void disconnectDevice();
    Q_INVOKABLE bool startScan(qint64 startHz, qint64 endHz, qint64 stepHz,
                               int dwellMs = 350);
    Q_INVOKABLE void stopScan();
    Q_INVOKABLE bool startPriorityScan(qint64 startHz, qint64 endHz, qint64 stepHz,
                                       qint64 priorityHz, int dwellMs = 350,
                                       double thresholdDb = -75.0);
    Q_INVOKABLE bool startRigctl(int port = 4532);
    Q_INVOKABLE void stopRigctl();
    /// Apre il server TCI. Porta zero: quelle predefinite (50001 e 40001),
    /// o quelle di DSDR_TCI_PORT.
    Q_INVOKABLE bool startTci(int port = 0);
    Q_INVOKABLE void stopTci();

    double replayDelaySeconds() const { return m_replayDelay; }
    double replayHistorySeconds() const { return m_replayHistory; }
    double replayCapacitySeconds() const;
    bool replaying() const { return m_replayDelay > 0.05; }

    /// Quanto del flusso atteso arriva davvero, da 0 a 1.
    ///
    /// È il rapporto fra i campioni contati nell'ultimo secondo e quelli che la
    /// frequenza di campionamento dichiarata prometteva. Su una sorgente locale
    /// sta incollato a uno; su una di rete scende appena il collegamento
    /// comincia a perdere pezzi — e scende **prima** che si senta qualcosa, che
    /// è l'unico momento in cui saperlo serve.
    ///
    /// Vale −1 finché non c'è una misura: un secondo di attesa dopo la
    /// connessione, e dopo ogni riconfigurazione.
    double streamHealth() const { return m_streamHealth; }

    /// Se la sorgente aperta sta dall'altra parte di una rete.
    bool streamOverNetwork() const;

    bool overloaded() const { return m_overloaded; }
    double peakDbfs() const { return m_peakDbfs; }
    int overloadMode() const { return m_overloadMode; }
    void setOverloadMode(int mode);
    bool canCorrectGain() const;
    double gainReductionDb() const { return m_gainReductionDb; }

    bool txMetersAvailable() const { return m_txMetersAvailable; }
    double txForwardWatt() const { return m_txForwardWatt; }
    double txReflectedWatt() const { return m_txReflectedWatt; }
    double txSwr() const { return m_txSwr; }

    bool neuralAvailable() const;
    bool neuralEnabled() const { return m_neuralEnabled; }
    double neuralLoad() const;
    QString neuralState() const;
    double neuralLatencyMs() const;
    double neuralIntensity() const { return m_neuralIntensity; }
    void setNeuralIntensity(double db);
    dsp::neural::ModelStore *neuralModels() const { return m_neuralModels; }
    QStringList audioRoutes() const;

    /// Accende lo stadio neurale sull'audio. Non tocca il percorso IQ verso i
    /// decoder digitali: quello resta lineare per costruzione (SPEC-003 §8.3).
    Q_INVOKABLE void setNeuralNr(bool enabled);

    // ── Trasmissione ────────────────────────────────────────────────────

    int txChannel() const { return m_txChannel; }
    void setTxChannel(int row);
    double micGainDb() const { return m_micGainDb; }
    void setMicGainDb(double db);
    double txCompressionDb() const { return m_txCompressionDb; }
    void setTxCompressionDb(double db);
    double txDrive() const { return m_txDrive; }
    void setTxDrive(double drive);
    bool micActive() const;
    QString micDeviceName() const;
    QVariantList micDevices() const;
    QString micDeviceId() const { return m_micDeviceId; }
    void setMicDeviceId(const QString &id);
    double micLevel() const;
    double txCompressionMeter() const;
    double txLevel() const;
    bool txCw() const;
    bool tuning() const { return m_tuning; }
    int tuneSecondsLeft() const;
    QString txSummary() const;

    /// Tasto CW. Separato dal PTT perché in CW il PTT lo alza e lo abbassa il
    /// manipolatore, non l'operatore.
    Q_INVOKABLE void setCwKeyDown(bool down);

    /// Trasmissione di prova: portante per accordare, o due toni per vedere se
    /// il finale è lineare. `seconds` è la sicura — a zero vale il valore
    /// predefinito, e non esiste un modo di chiedere «per sempre».
    Q_INVOKABLE void startTune(bool twoTone = false, double seconds = 0.0);
    Q_INVOKABLE void stopTune();

    bool noiseBlanker() const { return m_nbEnabled; }
    double noiseBlankerThreshold() const { return m_nbThreshold; }
    double noiseBlankerActivity() const;

    /// Accende il soppressore di impulsi sull'intera banda. La soglia è in
    /// multipli del livello tipico: 4 di fabbrica, campo utile 2–8.
    Q_INVOKABLE void setNoiseBlanker(bool enabled, double threshold);

    /// Torna indietro di `seconds` rispetto a dove si sta ascoltando adesso.
    /// Premuto due volte riavvolge due volte, come ci si aspetta da un tasto.
    Q_INVOKABLE void rewind(double seconds);

    /// Porta l'ascolto a un ritardo preciso, per la barra di scorrimento.
    Q_INVOKABLE void setReplayDelay(double seconds);

    /// Ritorno al presente.
    Q_INVOKABLE void returnToLive();

    /// Sintonizza: sposta il centro della banda campionata e ci porta il
    /// ricevitore attivo, creandolo se non ce n'è ancora nessuno.
    ///
    /// È il gesto di chi opera, distinto da `setCenterFrequency`, che muove
    /// soltanto la finestra sullo spettro. La differenza non è teorica: un
    /// canale lasciato fuori dalla banda campionata non viene demodulato, e
    /// dal pannello non si vede che è successo.
    Q_INVOKABLE void tuneTo(qint64 hz);

    Q_INVOKABLE int addChannel(qint64 frequencyHz);
    Q_INVOKABLE void removeChannel(int row);
    Q_INVOKABLE void setChannelFrequency(int row, qint64 hz);
    Q_INVOKABLE void nudgeChannel(int row, qint64 deltaHz);
    Q_INVOKABLE void setChannelMode(int row, int mode);
    Q_INVOKABLE void setChannelFilter(int row, int lowHz, int highHz);

    /// Sposta il passa-banda senza cambiarne la larghezza (IF shift): serve
    /// quando l'interferenza sta da un lato solo.
    Q_INVOKABLE void setChannelPassbandShift(int row, double hz);
    Q_INVOKABLE void setChannelAgcMode(int row, int mode);
    Q_INVOKABLE void setChannelAgcThreshold(int row, double thresholdDb);

    /// La soglia AGC-T si regola da sé seguendo il fondo del rumore.
    Q_INVOKABLE void setChannelAgcAutoThreshold(int row, bool enabled);
    Q_INVOKABLE void setChannelAgcAttack(int row, double milliseconds);
    Q_INVOKABLE void setChannelAgcDecay(int row, double milliseconds);
    Q_INVOKABLE void setChannelAmCarrierAgc(int row, bool enabled);
    Q_INVOKABLE void setChannelVolume(int row, double volume);
    Q_INVOKABLE void setChannelMuted(int row, bool muted);
    Q_INVOKABLE void setChannelSquelch(int row, bool enabled, double thresholdDb);

    // ── Filtri di disturbo ──────────────────────────────────────────────
    //
    // Uno per comando, e ognuno acceso o spento dall'operatore. Nessuno è
    // gratis: la riduzione di rumore colora la voce, il notch automatico si
    // porta via anche le note CW. Accenderli tutti di fabbrica farebbe suonare
    // meglio il ricevitore in vetrina e peggio in aria.
    //
    // Il noise blanker non è fra questi: agisce su tutta la banda e sta nella
    // catena, non nel canale (SPEC-003 §4) — vedi `setNoiseBlanker`.
    Q_INVOKABLE void setChannelNoiseReduction(int row, bool enabled, double strength);
    Q_INVOKABLE void setChannelAutoNotch(int row, bool enabled);

    /// Filtro di picco sulla nota CW: esalta il tono di battimento e
    /// allontana il resto (SPEC-003 §7).
    Q_INVOKABLE void setChannelPeakFilter(int row, bool enabled, double q);

    /// Ascolto binaurale in CW: i due canali portano le componenti in
    /// quadratura, e le stazioni si separano nello spazio (SPEC-003 §7).
    Q_INVOKABLE void setChannelBinaural(int row, bool enabled);

    /// Banda laterale della AM sincrona: 0 entrambe, 1 inferiore, 2 superiore.
    Q_INVOKABLE void setChannelSamSideband(int row, int sideband);
    /// Mette un notch su una frequenza RF assoluta. Resta lì anche quando il
    /// ricevitore si sposta: è un disturbo, non un tono audio (SPEC-003 §5).
    Q_INVOKABLE void addChannelNotch(int row, qint64 frequencyHz, double widthHz = 120.0);
    Q_INVOKABLE void removeChannelNotch(int row, int notchIndex);
    Q_INVOKABLE void clearChannelNotches(int row);

    // ── Catena FM broadcast, RDS e CTCSS ────────────────────────────────
    Q_INVOKABLE void setChannelAudioHighPassEnabled(int row, bool enabled);
    Q_INVOKABLE void setChannelAudioHighPassHz(int row, double hertz);
    Q_INVOKABLE void setChannelFmStereo(int row, bool enabled);
    Q_INVOKABLE void setChannelFmAudioLowPass(int row, bool enabled);
    Q_INVOKABLE void setChannelFmDeemphasis(int row, double microseconds);
    Q_INVOKABLE void setChannelFmRds(int row, bool enabled);
    Q_INVOKABLE void setChannelRdsAutomaticAf(int row, bool enabled);
    Q_INVOKABLE void setChannelRdsRegion(int row, int region);
    /// Passa alla prima alternativa RDS diversa dalla frequenza corrente.
    /// È un cambio manuale: il client non interrompe l'ascolto sondando
    /// automaticamente le frequenze, comportamento potenzialmente invasivo.
    Q_INVOKABLE void followRdsAf(int row);
    Q_INVOKABLE void setChannelSquelchEnabled(int row, bool enabled);
    Q_INVOKABLE void setChannelSquelchThreshold(int row, double thresholdDb);
    Q_INVOKABLE void setChannelCtcssEnabled(int row, bool enabled);
    Q_INVOKABLE void setChannelCtcssDecodeOnly(int row, bool enabled);
    Q_INVOKABLE void setChannelCtcssTone(int row, double toneHz);
    Q_INVOKABLE void setChannelFmIfNoiseReductionEnabled(int row, bool enabled);
    Q_INVOKABLE void setChannelFmIfNoiseReductionPreset(int row, int preset);

    Q_INVOKABLE void setPtt(bool transmit);

    /// Aggiunge un indirizzo da sondare alla prossima discovery, per i backend
    /// che dichiarano `remoteCapable`. Il core non sa quale protocollo ci sia
    /// dietro: usa la convenzione "net.addEndpoint" (CONSTITUTION §7).
    Q_INVOKABLE bool addRemoteEndpoint(const QString &endpoint);
    Q_INVOKABLE QStringList remoteEndpoints() const;

    /// Avvia la registrazione del flusso IQ (RF-17). Con `path` vuoto il nome
    /// viene generato da data e frequenza nella cartella predefinita.
    Q_INVOKABLE bool startRecording(const QString &path = QString());
    Q_INVOKABLE void stopRecording();
    Q_INVOKABLE bool toggleRecording();
    Q_INVOKABLE bool startAudioRecording(const QString &path = QString());
    Q_INVOKABLE void stopAudioRecording();
    Q_INVOKABLE bool toggleAudioRecording();
    /// Esporta il mix RX lineare come PCM16 LE/48 kHz: UDP verso un endpoint,
    /// oppure listener TCP a cui un client si collega. Compatibile SDR++.
    Q_INVOKABLE bool startNetworkAudio(const QString &protocol, const QString &host,
                                       int port, bool stereo = false);
    Q_INVOKABLE void stopNetworkAudio();
    /// Pianifica soltanto operazioni RX: sintonia, scansione e registrazioni.
    /// Non esistono comandi TX/PTT in questa superficie.
    Q_INVOKABLE QString scheduleAction(const QString &action, const QString &whenUtc,
                                       const QVariantMap &arguments = {});
    Q_INVOKABLE bool cancelScheduledAction(const QString &id);
    Q_INVOKABLE bool setScheduledActionEnabled(const QString &id, bool enabled);
    Q_INVOKABLE bool removeScheduledAction(const QString &id);
    Q_INVOKABLE void clearScheduledHistory();
    QVariantList scheduledJobs() const { return m_scheduler.jobs(); }
    Q_INVOKABLE bool loadIqModule(const QString &path);
    Q_INVOKABLE void unloadIqModules();
    Q_INVOKABLE void loadIqModulesFromStandardPaths();
    Q_INVOKABLE void refreshIqModules();
    Q_INVOKABLE bool addIqModuleDirectory(const QString &path);
    Q_INVOKABLE bool removeIqModuleDirectory(const QString &path);
    Q_INVOKABLE bool addIqModuleFile(const QString &path);
    Q_INVOKABLE bool forgetIqModule(const QString &path);
    Q_INVOKABLE bool setIqModuleEnabled(const QString &path, bool enabled);
    QStringList iqModuleNames() const { return m_iqModuleNames; }
    QVariantList iqModuleCatalog() const { return m_iqModuleCatalog; }
    QStringList iqModuleDirectories() const { return m_iqModules.directories(); }

    /// Nomi dei modi, per popolare i selettori senza duplicare la tabella in QML.
    Q_INVOKABLE QStringList modeNames() const;
    Q_INVOKABLE QStringList agcModeNames() const;

    /// Comando nativo del backend: usabile SOLO dai pannelli backend-specifici.
    Q_INVOKABLE QVariant nativeCommand(const QString &command, const QVariantMap &args);

signals:
    void shutdownStateChanged();
    // Emitted only after PTT has been released and shutdown cannot be cancelled.
    void shutdownCommitted();
    void iqModuleNamesChanged();
    void iqModuleCatalogChanged();
    void scheduledJobsChanged();
    void backendChanged();
    void connectionChanged();
    void discoveringChanged();
    void scanningChanged();
    void scanResultsChanged();
    void priorityScanStateChanged();
    void rigctlChanged();
    void tciChanged();
    void transmittingChanged();
    void networkRadiosChanged();
    void txChanged();
    void txMetersChanged();
    /// La trasmissione è stata rifiutata, e per quale motivo.
    void txRefused(const QString &reason);
    void statusMessageChanged();
    void networkAudioChanged();
    void centerFrequencyChanged();
    void sampleRateChanged();
    void replayChanged();
    void noiseBlankerChanged();
    void streamHealthChanged();
    void audioToneChanged();
    void audioEqChanged();
    void cfcChanged();
    void txEqChanged();
    void txProfileChanged();
    void pluginChanged();
    void pluginListChanged();
    void voicePlaybackChanged();
    void dynamicsChanged();
    void audioLevelsChanged();
    void neuralChanged();
    void overloadChanged();
    void spectrumAveragingChanged();
    void errorReported(const QString &message, bool fatal);

private:
    void setStatus(const QString &message);
    void setDiscovering(bool discovering);
    void teardownBackend();
    void finishShutdownFences();
    void finishAisShutdownIfReady();
    void refreshBackendShutdown();
    void pushChannelToEngine(int row);

    /// Riporta al motore TX il canale su cui si trasmette: offset dal
    /// centro, modo e banda. Si chiama a ogni cosa che li cambi — anche
    /// a un cambio di centro banda, che sposta l'offset senza che il
    /// canale si sia mosso.
    void pushTxConfig();

    /// Da che parte del VFO sta il segnale, quando la sorgente è audio.
    void pushAudioSideband(DemodMode mode);

    /// Salva nello slot del profilo in corso quello che i comandi dicono
    /// adesso. Si chiama prima di uscire da un profilo, mai dopo.
    void captureTxProfile();

    /// Riversa un profilo sui comandi.
    void applyTxProfile(int profile);

    /// Sceglie il profilo che compete al modo del canale corrente e, se è
    /// cambiato, salva il vecchio e applica il nuovo.
    void syncTxProfileToMode();

    /// Apre il microfono scelto, o il predefinito se non ce n'è uno.
    bool startMicrophone();
    void refreshChannelOffsets();
    void advanceScan();
    void executeScheduledAction(const QString &id, const QString &action,
                                const QVariantMap &arguments);
    bool activateIqModule(const QString &path);
    bool deactivateIqModule(const QString &path);
    void syncIqModuleCatalog();
    void handleAutomaticRdsAf(ChannelId id, bool synced, const QString &pi);
    void probeNextRdsAf();
    void finishRdsAfProbe(bool keepCandidate);
    void handleRigctlLine(QTcpSocket *socket, const QByteArray &line);
    void onBackendError(const hal::BackendError &error);

    hal::IRadioBackend *m_backend = nullptr;
    QString m_backendId;

    DeviceListModel m_devices;
    ChannelModel m_channels;
    CapabilitiesInfo m_capabilities;
    IqAnalysisLab m_iqAnalysis;
    AdsbController *m_adsb = nullptr;
    AprsReceiver *m_aprsReceiver = nullptr;
    AprsController *m_aprs = nullptr;
    AisReceiver *m_aisReceiver = nullptr;
    PocsagReceiver *m_pocsagReceiver = nullptr;
    PocsagController *m_pocsag = nullptr;
    AcarsReceiver *m_acarsReceiver = nullptr;
    AcarsController *m_acars = nullptr;
    VorAsyncReceiver *m_vorReceiver = nullptr;
    VorController *m_vor = nullptr;
    SelcalReceiver *m_selcalReceiver = nullptr;
    SelcalController *m_selcal = nullptr;
    DscReceiver *m_dscReceiver = nullptr;
    DscController *m_dsc = nullptr;
    NavtexReceiver *m_navtexReceiver = nullptr;
    NavtexController *m_navtex = nullptr;
    AisController *m_ais = nullptr;
    std::unique_ptr<DecoderShutdown> m_aisShutdown;
    QTimer *m_aisShutdownTimer = nullptr;
    bool m_shutdownBackendDone = false, m_aisUsersFenced = false, m_aisBackendFenced = false;
    IqRecorder m_recorder;
    IqRecorder m_audioRecorder;
    audio::NetworkAudioSink m_networkAudio;
    LanguageManager m_language;

    BackendShutdownViewModel *m_backendShutdown = nullptr;
    QString m_shutdownBackendMessage;
    bool m_shutdownBackendRetryAllowed = false;
    bool m_deferBackendClose = false;
    bool m_shutdownPending = false;
    bool m_shutdownFencePassed = false;
    bool m_externalShutdownPending = false;
    bool m_shutdownDspFenced = false;
    bool m_shutdownTxFenced = false;
    DspEngine *m_engine = nullptr;
    QThread *m_dspThread = nullptr;
    TxEngine *m_tx = nullptr;
    QThread *m_txThread = nullptr;
    audio::MicSource *m_mic = nullptr;
    hal::RadioScout *m_scout = nullptr;
    QVariantList m_networkRadios;
    dsp::neural::NeuralNrStage *m_neural = nullptr;
    dsp::neural::ModelStore *m_neuralModels = nullptr;
    double m_neuralIntensity = 100.0;
    audio::AudioGraph m_audioGraph;
    QThread *m_neuralThread = nullptr;
    audio::AudioRouter *m_audio = nullptr;

    QString m_deviceName;
    QString m_statusMessage;
    qint64 m_centerFrequency = 0;
    double m_sampleRate = 0.0;
    int m_spectrumAveraging = SpectrumFeed::kDefaultAveraging;
    double m_replayDelay = 0.0;      ///< di quanto si sta ascoltando indietro
    double m_replayHistory = 0.0;    ///< fin dove si potrebbe tornare
    double m_nbThreshold = 4.0;
    double m_peakDbfs = -160.0;
    double m_gainReductionDb = 0.0;
    int m_overloadMode = 0;
    bool m_nbEnabled = false;
    bool m_neuralEnabled = false;
    double m_streamHealth = -1.0;
    double m_audioToneHz = 0.0;
    double m_audioToneDb = -140.0;
    double m_audioThdPercent = -1.0;
    double m_audioPeakDb = -140.0;
    double m_audioRmsDb = -140.0;

    /// Finestra scorrevole degli ultimi campioni audio, per l'oscilloscopio.
    /// Vive sul thread GUI e si riempie svuotando il ring del motore.
    std::vector<float> m_scopeWindow;
    std::vector<float> m_scopeScratch;
    bool m_overloaded = false;

    bool m_txMetersAvailable = false;
    double m_txForwardWatt = 0.0;
    double m_txReflectedWatt = 0.0;
    double m_txSwr = 1.0;
    bool m_connected = false;
    bool m_discovering = false;
    bool m_transmitting = false;
    int m_txChannel = 0;
    double m_micGainDb = 6.0;
    /// I profili della catena TX e quello che è in vigore adesso.
    TxProfiles *m_txProfiles = nullptr;
    BandConditions *m_conditions = nullptr;

    QVariantList m_pluginList;
    bool m_pluginScanning = false;

    /// Mentre si applica un profilo i comandi cambiano da soli, e ognuno di
    /// loro ricadrebbe qui a sporcare il profilo che si sta applicando. Questo
    /// tiene fuori il cane dalla propria coda.
    bool m_applyingProfile = false;

    double m_txCompressionDb = 6.0;
    /// Livello d'uscita di partenza per un SDR, che lavora a fondo scala.
    /// Verso una radio tradizionale si parte molto più bassi: vedi
    /// `connectToDevice`.
    static constexpr double kDefaultTxDrive = 0.9;
    double m_txDrive = kDefaultTxDrive;
    QString m_micDeviceId;   ///< vuoto = ingresso predefinito del sistema
    bool m_tuning = false;
    /// Mentre applichiamo uno stato ricevuto dal CAT aggiorniamo UI e DSP, ma
    /// non lo rimandiamo alla radio: il prossimo poll sarebbe altrimenti un
    /// ping-pong infinito fra VFO e programma.
    bool m_applyingReceiverState = false;
    QTimer m_tuneTimer;
    QTimer m_scanTimer;
    QTimer m_rdsAfProbeTimer;
    OperationScheduler m_scheduler;
    std::vector<qint64> m_rdsAfCandidates;
    std::size_t m_rdsAfCandidateIndex = 0;
    int m_rdsAfProbeRow = -1;
    qint64 m_rdsAfOriginalFrequency = 0;
    qint64 m_rdsAfCandidateFrequency = 0;
    double m_rdsAfOriginalSignalDb = -160.0;
    QString m_rdsAfOriginalPi;
    QString m_rdsAfProbeList;
    QString m_rdsAfRejectedPi;
    QString m_rdsAfRejectedList;
    qint64 m_rdsAfRejectedFrequency = 0;
    bool m_rdsAfProbeActive = false;
    QStringList m_iqModuleNames;
    QVariantList m_iqModuleCatalog;
    IqModuleManager m_iqModules;
    bool m_scanning = false;
    bool m_priorityScan = false;
    bool m_scanInternalTune = false;
    bool m_scanProbe = false;
    bool m_scanHolding = false;
    bool m_scanProbeSawSignal = false;
    bool m_scanResumeHolding = false;
    qint64 m_scanStart = 0;
    qint64 m_scanPriority = 0;
    qint64 m_scanResumeFrequency = 0;
    qint64 m_scanTunedAt = 0;
    qint64 m_scanLastStrongAt = 0;
    qint64 m_scanLastProbeAt = 0;
    QElapsedTimer m_scanClock;
    QString m_priorityScanState;
    int m_scanRow = -1;
    qint64 m_scanFrequency = 0;
    qint64 m_scanEnd = 0;
    qint64 m_scanStep = 0;
    qint64 m_scanLastHit = -1;
    double m_scanThresholdDb = -75.0;
    QVariantList m_scanResults;
    QTcpServer m_rigctlServer;
    TciServer m_tciServer;
};

} // namespace dsdr::core
