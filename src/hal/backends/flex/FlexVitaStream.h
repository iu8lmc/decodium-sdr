// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — il piano dati VITA-49 di un FlexRadio.
//
// Origine: Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon),
// src/net/flex/FlexVitaStream.h/.cpp al commit a28f0551 — GPL-3.0, stesso
// autore (IU8LMC). Provato su una FLEX-8600 vera fra il 28 e il 30/11/2026.
//
// Modifiche per DECODIUM SDR:
//  - in ricezione si consegna **IQ** e non audio DAX, e i campioni non passano
//    da un signal (CLAUDE.md, regola 2): chi possiede il flusso registra un
//    gestore che li scrive nel suo ring;
//  - i datagrammi si leggono in un buffer preparato una volta, non uno nuovo
//    per pacchetto (CONSTITUTION §5);
//  - il thread della trasmissione non riceve blocchi di audio già pronti: li
//    prende da sé dal ring in cui il motore TX scrive la voce (48 kHz mono),
//    li porta a 24 kHz con il passa-basso che DECODIUM SDR aveva già, e li
//    manda al ritmo della radio. Lo scheduling — l'anticipo di 30 ms, i
//    pacchetti da 128 campioni, il timer di precisione, la priorità del
//    thread, l'invio dalla stessa socket — è quello di Decodium 4.0.
//
// Una socket UDP porta tutti i flussi che la radio manda a questo client
// (DAX IQ, meter); la radio sa dove mandarli dal comando `client udpport`.
// Dalla stessa socket partono i pacchetti di trasmissione, verso la porta 4991
// della radio: la 4992 è quella dei comandi in TCP e dell'annuncio in UDP, e
// un pacchetto mandato lì parte senza errori e nessuno lo ascolta.
//
// La trasmissione ha un suo thread: l'audio DAX va consegnato al ritmo a cui
// la radio lo suona, 128 campioni ogni 5,33 ms, e il thread dell'interfaccia
// può fermarsi per centinaia di millisecondi. Un buco nell'audio trasmesso è
// uno schiocco in aria.
#pragma once

#include "dsp/FirDecimator.h"
#include "dsp/SpscRing.h"
#include "hal/backends/flex/FlexVita.h"

#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QSet>
#include <QUdpSocket>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace dsdr::hal::flex {

// Il ritmo della trasmissione DAX.
class FlexTxPacer {
public:
    static constexpr int kRate = kTxAudioRate;
    static constexpr int kFramesPerPacket = kTxAudioSamplesPerPacket;
    /// La frequenza a cui il motore TX scrive la voce nel ring.
    static constexpr int kSourceRate = 48000;
    // Quanto prima del suo istante parte un pacchetto: la riserva nel buffer
    // della radio contro i ritardi della rete e del sistema.
    static constexpr qint64 kLeadNs = 30'000'000;
    /// Quanto si aspetta la voce dopo il PTT prima di cominciare comunque.
    static constexpr qint64 kStartWaitNs = 100'000'000;

    FlexTxPacer();
    ~FlexTxPacer();

    // `socketDescriptor` è quello della socket VITA-49 già aperta: si
    // trasmette dalla stessa porta da cui si riceve, come fanno FlexLib e nDAX.
    // `source` è il ring della voce; il thread ne diventa l'unico lettore.
    void start(qintptr socketDescriptor, const QHostAddress& radio, quint16 port,
               dsp::SpscRing<float>* source);
    void stop();
    bool running() const { return m_thread.joinable(); }

    void setStreamId(quint32 id) { m_streamId.store(id); }
    quint32 streamId() const { return m_streamId.load(); }

    /// Il livello dell'audio mandato alla radio, 0–1. Un audio a fondo scala
    /// manda in compressione l'ALC del FlexRadio e sporca la trasmissione.
    void setGain(float gain) { m_gain.store(gain); }

    /// Comincia una trasmissione: il filtro riparte pulito, e il primo
    /// pacchetto parte quando nel ring c'è la riserva (o dopo 100 ms).
    void beginTransmission();
    /// Finisce: esce al più quello che sta nei prossimi `keepMs` millisecondi,
    /// poi la coda si chiude e si chiama il callback di fine.
    void endTransmission(int keepMs);
    bool idle() const;

    // Chiamata dal thread della trasmissione quando la coda si svuota.
    void setDrainedCallback(std::function<void()> callback);

    quint64 packetsSent() const { return m_sent.load(); }
    quint64 lateTicks() const { return m_late.load(); }
    quint64 underruns() const { return m_underruns.load(); }
    // Quando è partito l'ultimo pacchetto (Unix, ns; 0 = mai): la guardia del
    // PTT lo usa per capire da quanto la radio trasmette senza audio.
    quint64 lastSendNs() const { return m_lastSendNs.load(); }
    // Quando è arrivata dal ring l'ultima voce vera (Unix, ns; 0 = mai): i
    // pacchetti di silenzio che riempiono un ritardo non contano.
    quint64 lastAudioNs() const { return m_lastAudioNs.load(); }
    // Statistiche di una trasmissione, azzerate a ogni beginTransmission().
    quint64 txStatSent() const { return m_txStatSent.load(); }
    quint64 txMaxGapNs() const { return m_txMaxGapNs.load(); }
    quint64 txGapsOver15() const { return m_txGapsOver15.load(); }
    float   txPeak() const { return m_txPeak.load(); }

private:
    enum class Phase { Idle, Waiting, Streaming, Draining };

    void run();
    bool sendDatagram(const QByteArray& packet);
    /// Porta nel pacchetto in costruzione quello che il ring ha, al più fino a
    /// riempirlo. Vero se il pacchetto è pieno.
    bool fillFromSource();
    void sendCurrentPacket();
    void noteSent(quint64 sentAt);

    std::thread m_thread;
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    bool m_stop {false};

    qintptr m_descriptor {-1};
    QHostAddress m_radio;
    quint16 m_port {kVitaDataPort};
    dsp::SpscRing<float>* m_source {nullptr};
    std::atomic<quint32> m_streamId {0};
    std::atomic<float> m_gain {0.5f};

    // Stato della trasmissione, sotto m_mutex.
    Phase m_phase {Phase::Idle};
    quint64 m_phaseSinceNs {0};
    std::size_t m_drainBudget {0};   // campioni a 48 kHz ancora da mandare in chiusura
    std::function<void()> m_drained;

    // Solo del thread della trasmissione: tutto nasce nel costruttore.
    dsp::FirDecimator m_decimator;
    std::vector<float> m_in;
    std::vector<dsp::Complex> m_complexIn;
    std::vector<dsp::Complex> m_complexOut;
    std::vector<float> m_packet;     // il pacchetto in costruzione, a 24 kHz
    std::size_t m_packetFill {0};
    QByteArray m_datagram;
    QByteArray m_scratch;
    quint64 m_streamStartNs {0};
    quint64 m_samplesOut {0};
    quint8 m_packetCount {0};
    quint64 m_sampleCount {0};       // per il timestamp: non torna mai indietro

    std::atomic<quint64> m_sent {0};
    std::atomic<quint64> m_late {0};
    std::atomic<quint64> m_underruns {0};
    std::atomic<quint64> m_lastSendNs {0};
    std::atomic<quint64> m_lastAudioNs {0};
    std::atomic<quint64> m_txStatSent {0};
    std::atomic<quint64> m_txMaxGapNs {0};
    std::atomic<quint64> m_txPrevSendNs {0};
    std::atomic<quint64> m_txGapsOver15 {0};
    std::atomic<float> m_txPeak {0.0f};
};

class FlexVitaStream : public QObject {
    Q_OBJECT

public:
    /// Chi riceve i pacchetti IQ: il pacchetto vale solo durante la chiamata.
    using IqHandler = std::function<void(const VitaPacket& packet)>;

    explicit FlexVitaStream(QObject* parent = nullptr);
    ~FlexVitaStream() override;

    // Apre la socket; 0 = porta scelta dal sistema, da registrare con
    // `client udpport`.
    bool start(quint16 preferredPort = 0);
    void stop();

    quint16 boundPort() const { return m_socket.localPort(); }

    /// Un datagramma di un byte dalla nostra porta dati alla radio. Fa due
    /// cose che `client udpport` da solo non garantisce: apre la strada nel
    /// firewall di questa macchina (che lascia rientrare le risposte a un
    /// pacchetto uscito) e dice alla radio da quale porta ascoltiamo. È
    /// quello che fa AetherSDR sulle FLEX-8000.
    void knock(quint16 radioPort);
    bool    isRunning() const { return m_socket.state() == QAbstractSocket::BoundState; }

    /// Dove mandare la trasmissione, e da quale ring prenderla.
    void setRadioEndpoint(const QHostAddress& address, quint16 port,
                          dsp::SpscRing<float>* txSource);

    // Solo i pacchetti di questo flusso sono il nostro IQ. Zero accetta il
    // primo flusso IQ che arriva, che è quello che serve nei primi istanti dopo
    // `stream create`: i campioni possono arrivare prima della risposta con
    // l'identificativo.
    void setIqStreamId(quint32 id)       { m_iqStreamId = id; }
    void setTransmitStreamId(quint32 id) { m_pacer.setStreamId(id); }
    quint32 iqStreamId() const       { return m_iqStreamId; }
    quint32 transmitStreamId() const { return m_pacer.streamId(); }
    void setIqHandler(IqHandler handler) { m_iqHandler = std::move(handler); }

    FlexTxPacer& pacer() { return m_pacer; }
    const FlexTxPacer& pacer() const { return m_pacer; }

    quint64 packetsReceived() const { return m_packets; }
    quint64 packetsLost() const     { return m_lost; }
    quint64 packetsSent() const     { return m_pacer.packetsSent(); }
    /// Pacchetti IQ in un formato che non sappiamo leggere: si saltano.
    quint64 packetsUnreadable() const { return m_unreadable; }

signals:
    // Meter della radio: valori grezzi per id. Non sono campioni: una decina di
    // numeri ogni cento millisecondi.
    void metersReceived(const QHash<quint16, qint16>& meters);
    void errorOccurred(const QString& message);

private slots:
    void onDatagrams();

private:
    void handlePacket(const VitaPacket& packet);
    void handleMeters(const VitaPacket& packet);
    void trackSequence(const VitaPacket& packet);

    QUdpSocket   m_socket;
    QHostAddress m_radioAddress;
    quint16      m_radioPort{kVitaDataPort};
    dsp::SpscRing<float>* m_txSource{nullptr};
    FlexTxPacer  m_pacer;
    IqHandler    m_iqHandler;

    quint32 m_iqStreamId{0};
    QSet<quint16>          m_classesSeen;
    QHash<quint32, quint8> m_lastSeq;
    quint64 m_packets{0};
    quint64 m_lost{0};
    quint64 m_unreadable{0};
    QByteArray m_datagram;
    QHash<quint16, qint16> m_meters;
};

} // namespace dsdr::hal::flex
