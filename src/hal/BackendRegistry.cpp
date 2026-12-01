// SPDX-License-Identifier: GPL-3.0-or-later
#include "hal/BackendRegistry.h"
#include "hal/HalLog.h"
#include "hal/IRadioBackend.h"

#ifdef DSDR_BACKEND_DEMO
#include "hal/backends/demo/DemoBackend.h"
#endif

#ifdef DSDR_BACKEND_NETTCP
#include "hal/backends/nettcp/NetTcpBackend.h"
#endif

#ifdef DSDR_BACKEND_SOAPY
#include "hal/backends/soapy/SoapyBackend.h"
#endif

#ifdef DSDR_BACKEND_RTLSDR
#include "hal/backends/rtlsdr/RtlSdrBackend.h"
#endif

#ifdef DSDR_BACKEND_RTLCAT
#include "hal/backends/rtlcat/RtlSdrCatBackend.h"
#endif

#ifdef DSDR_BACKEND_COLIBRI
#include "hal/backends/colibri/ColibriBackend.h"
#endif

#ifdef DSDR_BACKEND_IQFILE
#include "hal/backends/iqfile/IqFileBackend.h"
#endif

#ifdef DSDR_BACKEND_AUDIORIG
#include "hal/backends/audiorig/AudiorigBackend.h"
#endif

#ifdef DSDR_BACKEND_FLEX
#include "hal/backends/flex/FlexBackend.h"
#endif

#ifdef DSDR_BACKEND_HERMES
#include "hal/backends/hermes/HermesBackend.h"
#endif

#ifdef DSDR_BACKEND_XIEGU
#include "hal/backends/xiegu/XieguBackend.h"
#endif

namespace dsdr::hal {

BackendRegistry &BackendRegistry::instance()
{
    static BackendRegistry registry;
    return registry;
}

void BackendRegistry::registerBackend(const BackendInfo &info, Factory factory)
{
    if (info.id.isEmpty() || !factory) {
        qCWarning(dsdrHal) << "registrazione backend rifiutata: id o factory mancanti";
        return;
    }
    if (m_factories.contains(info.id)) {
        qCWarning(dsdrHal) << "backend già registrato, ignorato:" << info.id;
        return;
    }

    m_factories.insert(info.id, std::move(factory));
    m_info.insert(info.id, info);
    m_order.append(info.id);
    qCInfo(dsdrHal) << "backend registrato:" << info.id;
}

QStringList BackendRegistry::backendIds() const
{
    return m_order;
}

QList<BackendInfo> BackendRegistry::backends() const
{
    QList<BackendInfo> list;
    list.reserve(m_order.size());
    for (const QString &id : m_order)
        list.append(m_info.value(id));
    return list;
}

BackendInfo BackendRegistry::info(const QString &id) const
{
    return m_info.value(id);
}

bool BackendRegistry::contains(const QString &id) const
{
    return m_factories.contains(id);
}

IRadioBackend *BackendRegistry::create(const QString &id, QObject *parent) const
{
    const auto it = m_factories.constFind(id);
    if (it == m_factories.constEnd()) {
        qCWarning(dsdrHal) << "backend non disponibile in questa build:" << id;
        return nullptr;
    }
    return (*it)(parent);
}

void registerBuiltinBackends()
{
    static bool done = false;
    if (done)
        return;
    done = true;

    // I descrittori attraversano connessioni queued fra il thread di ingest e
    // il core: registrarli qui evita di scoprire a runtime che un signal è
    // stato silenziosamente scartato.
    qRegisterMetaType<dsdr::BackendState>("dsdr::BackendState");
    qRegisterMetaType<dsdr::DemodMode>("dsdr::DemodMode");
    qRegisterMetaType<DeviceDescriptor>("dsdr::hal::DeviceDescriptor");
    qRegisterMetaType<BackendCapabilities>("dsdr::hal::BackendCapabilities");
    qRegisterMetaType<BackendError>("dsdr::hal::BackendError");
    qRegisterMetaType<IqFrame>("dsdr::hal::IqFrame");
    qRegisterMetaType<AudioFrame>("dsdr::hal::AudioFrame");
    qRegisterMetaType<SpectrumFrame>("dsdr::hal::SpectrumFrame");
    qRegisterMetaType<MeterFrame>("dsdr::hal::MeterFrame");

#ifdef DSDR_BACKEND_DEMO
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("demo"),
                    QStringLiteral("Demo (segnali sintetici)"),
                    QStringLiteral("Banda simulata con stazioni CW, SSB e AM: "
                                   "l'applicazione è pienamente operativa senza hardware.")},
        [](QObject *parent) -> IRadioBackend * { return new DemoBackend(parent); });
#endif

#ifdef DSDR_BACKEND_NETTCP
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("nettcp"),
                    QStringLiteral("Sorgente IQ di rete (rtl_tcp)"),
                    QStringLiteral("Riceve campioni IQ da un server rtl_tcp, locale o remoto: "
                                   "è il modo in cui una chiavetta RTL-SDR da 30 € diventa "
                                   "utilizzabile, anche da un'altra stanza.")},
        [](QObject *parent) -> IRadioBackend * { return new NetTcpBackend(parent); });
#endif

#ifdef DSDR_BACKEND_SOAPY
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("soapy"),
                    QStringLiteral("SoapySDR (hardware locale)"),
                    QStringLiteral("Un solo backend per decine di radio: RTL-SDR, Airspy, "
                                   "HackRF, LimeSDR, PlutoSDR, USRP. Ogni device con un "
                                   "driver SoapySDR funziona senza scrivere altro codice.")},
        [](QObject *parent) -> IRadioBackend * { return new SoapyBackend(parent); });
#endif

#ifdef DSDR_BACKEND_RTLSDR
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("rtlsdr"),
                    QStringLiteral("RTL-SDR (librtlsdr nativo)"),
                    QStringLiteral("Percorso nativo diretto per RTL-SDR Blog V4 e ricevitori "
                                   "compatibili: discovery USB, sintonia, sample rate, gain, "
                                   "PPM, bias-tee e direct sampling. SoapySDR resta disponibile "
                                   "come fallback per altri hardware.")},
        [](QObject *parent) -> IRadioBackend * { return new RtlSdrBackend(parent); });
#endif

#ifdef DSDR_BACKEND_RTLCAT
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("rtlcat"),
                    QStringLiteral("RTL-SDR + CAT (panadapter IF)"),
                    QStringLiteral("L'RTL-SDR riceve l'uscita IF della radio; Hamlib/rigctld "
                                   "mantiene radio, VFO e panadapter sincronizzati. In TX il "
                                   "flusso IQ viene bloccato in fail-safe.")},
        [](QObject *parent) -> IRadioBackend * { return new RtlSdrCatBackend(parent); });
#endif

#ifdef DSDR_BACKEND_COLIBRI
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("colibri"),
                    QStringLiteral("ColibriNANO"),
                    QStringLiteral("Ricevitore USB a campionamento diretto di Expert "
                                   "Electronics: 0,1–55 MHz, ADC a 14 bit. Sola ricezione.")},
        [](QObject *parent) -> IRadioBackend * { return new ColibriBackend(parent); });
#endif

#ifdef DSDR_BACKEND_IQFILE
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("iqfile"),
                    QStringLiteral("Registrazione IQ"),
                    QStringLiteral("Riapre una registrazione fatta con DECODIUM SDR — o con "
                                   "un altro programma — e la tratta come una radio: "
                                   "sintonizzabile, demodulabile, con il suo waterfall. "
                                   "Con la differenza che il tempo si può riavvolgere.")},
        [](QObject *parent) -> IRadioBackend * { return new IqFileBackend(parent); });
#endif

#ifdef DSDR_BACKEND_FLEX
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("flex"),
                    QStringLiteral("FlexRadio serie 6000 (SmartSDR)"),
                    QStringLiteral("Canale di comando su TCP e flusso IQ in VITA-49 "
                                   "attraverso DAX. La sequenza che apre il flusso non "
                                   "è ancora stata provata su una radio vera: se non "
                                   "passa, il backend dice su quale comando si è "
                                   "fermato invece di restare zitto.")},
        [](QObject *parent) -> IRadioBackend * { return new FlexBackend(parent); });
#endif

#ifdef DSDR_BACKEND_HERMES
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("hermes"),
                    QStringLiteral("Hermes-Lite 2 (OpenHPSDR)"),
                    QStringLiteral("Ricevitore di rete a campionamento diretto: "
                                   "protocollo aperto, nessuna libreria del "
                                   "costruttore. Si trova da sé sulla rete locale.")},
        [](QObject *parent) -> IRadioBackend * { return new HermesBackend(parent); });
#endif

#ifdef DSDR_BACKEND_AUDIORIG
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("audiorig"),
                    QStringLiteral("Radio tradizionale (audio + CAT)"),
                    QStringLiteral("Una radio senza uscita IF — un FT-991A, un IC-7300, "
                                   "un TS-590 — trattata per quello che è: la radio "
                                   "demodula, noi riceviamo audio e comandiamo via CAT. "
                                   "Panadattatore ancorato al VFO, largo quanto la "
                                   "passata.")},
        [](QObject *parent) -> IRadioBackend * { return new AudiorigBackend(parent); });
#endif

#ifdef DSDR_BACKEND_XIEGU
    BackendRegistry::instance().registerBackend(
        BackendInfo{QStringLiteral("xiegu"),
                    QStringLiteral("Xiegu G7250 (rete + CI-V)"),
                    QStringLiteral("Spettro IQ di 48 kHz dalla porta di rete del corpo "
                                   "radio, frequenza, modo e PTT in CI-V e trasmissione "
                                   "dalla scheda audio USB del pannello. Il protocollo di "
                                   "rete non è pubblicato da Xiegu, e niente è ancora "
                                   "stato provato su un G7250 vero.")},
        [](QObject *parent) -> IRadioBackend * { return new XieguBackend(parent); });
#endif

    // Gli altri backend si aggiungono qui, uno per fase (§9). Ogni blocco è
    // protetto dalla propria opzione di build: il core non cambia mai.
}

} // namespace dsdr::hal
