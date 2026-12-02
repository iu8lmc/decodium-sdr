// SPDX-License-Identifier: GPL-3.0-or-later
//
// Origine: Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon),
// src/net/flex/FlexVitaStream.cpp al commit a28f0551 — GPL-3.0, stesso autore
// (IU8LMC). Vedi FlexVitaStream.h per le modifiche.
#include "hal/backends/flex/FlexVitaStream.h"

#include "dsp/FirDesign.h"
#include "hal/backends/flex/FlexTrace.h"

#include <QVariant>
#include <QtEndian>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#ifdef _WIN32
// timeBeginPeriod senza tirarsi dietro windows.h qui: è in winmm.
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int);
extern "C" __declspec(dllimport) unsigned int __stdcall timeEndPeriod(unsigned int);
#endif

namespace dsdr::hal::flex {

// In FlexNativeSend.cpp, dove winsock2.h sta prima di windows.h.
bool nativeSendTo(std::intptr_t descriptor, std::uint32_t ipv4, std::uint16_t port,
                  const char* data, int length);
void* nativeCreatePrecisionTimer();
void nativePrecisionSleepUs(void* timer, int microseconds);
void nativeDestroyPrecisionTimer(void* timer);
void nativeRaiseThreadPriority();

namespace {

quint64 nowNs()
{
    return static_cast<quint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

constexpr int kDecimation = FlexTxPacer::kSourceRate / FlexTxPacer::kRate;   // 2

/// Il blocco più grande che si legge dal ring per volta: un pacchetto intero.
constexpr std::size_t kSourceChunk = static_cast<std::size_t>(FlexTxPacer::kFramesPerPacket) * kDecimation;

/// La riserva nel ring prima di partire, in campioni a 48 kHz.
constexpr std::size_t kLeadSourceSamples =
    static_cast<std::size_t>(FlexTxPacer::kSourceRate) * static_cast<std::size_t>(FlexTxPacer::kLeadNs)
    / 1'000'000'000ull;

/// Il datagramma più lungo che si aspetta: un pacchetto IQ a 192 kS/s porta
/// 512 coppie, cioè poco più di 4 KB. Il resto è margine.
constexpr int kMaxDatagram = 16 * 1024;

} // namespace

// ── FlexTxPacer ─────────────────────────────────────────────────────────────

FlexTxPacer::FlexTxPacer()
{
    // Da 48 kHz a 24, **con il passa-basso** e non prendendo un campione su
    // due: dimezzare la velocità butta la banda fra 12 e 24 kHz addosso a
    // quella che resta, e lì sopra qualcosa c'è sempre — il limiter in coda
    // alla catena TX genera armoniche fino a fondo banda per mestiere.
    // Ripiegate, si sentono come una voce sporca.
    constexpr double kCutoffHz = 10'800.0;   // sotto i 12 kHz di Nyquist a 24 kS/s
    constexpr double kTransitionHz = 2'000.0;
    m_decimator.configure(
        dsp::designLowpass(kCutoffHz, kSourceRate, dsp::estimateTaps(kTransitionHz, kSourceRate)),
        kDecimation);
    m_in.resize(kSourceChunk);
    m_complexIn.resize(kSourceChunk);
    m_complexOut.resize(kSourceChunk / kDecimation + 1);
    m_packet.resize(kFramesPerPacket);
    m_scratch.reserve(kFramesPerPacket * 8);
    m_datagram.reserve(28 + kFramesPerPacket * 8);
}

FlexTxPacer::~FlexTxPacer()
{
    stop();
}

void FlexTxPacer::start(qintptr socketDescriptor, const QHostAddress& radio, quint16 port,
                        dsp::SpscRing<float>* source)
{
    stop();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_descriptor = socketDescriptor;
        m_radio = radio;
        m_port = port;
        m_source = source;
        m_stop = false;
        m_phase = Phase::Idle;
    }
    m_thread = std::thread([this] { run(); });
}

void FlexTxPacer::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_phase = Phase::Idle;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    m_descriptor = -1;
}

void FlexTxPacer::setDrainedCallback(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_drained = std::move(callback);
}

void FlexTxPacer::beginTransmission()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_phase = Phase::Waiting;
        m_phaseSinceNs = nowNs();
        m_drainBudget = 0;
    }
    m_txStatSent.store(0);
    m_txMaxGapNs.store(0);
    m_txGapsOver15.store(0);
    m_txPrevSendNs.store(0);
    m_txPeak.store(0.0f);
    m_wake.notify_all();
}

void FlexTxPacer::endTransmission(int keepMs)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_phase == Phase::Idle)
            return;
        if (m_phase == Phase::Waiting) {
            // Non era ancora partito niente: non c'è niente da finire.
            m_phase = Phase::Idle;
            return;
        }
        const std::size_t keep =
            static_cast<std::size_t>(std::max(0, keepMs)) * kSourceRate / 1000;
        const std::size_t queued = m_source ? m_source->available() : 0;
        m_drainBudget = std::min(keep, queued);
        m_phase = Phase::Draining;
    }
    m_wake.notify_all();
}

bool FlexTxPacer::idle() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_phase == Phase::Idle;
}

bool FlexTxPacer::sendDatagram(const QByteArray& packet)
{
    return nativeSendTo(static_cast<std::intptr_t>(m_descriptor), m_radio.toIPv4Address(), m_port,
                        packet.constData(), packet.size());
}

bool FlexTxPacer::fillFromSource()
{
    if (!m_source)
        return false;
    const float gain = m_gain.load();
    float peak = m_txPeak.load();
    while (m_packetFill < static_cast<std::size_t>(kFramesPerPacket)) {
        const std::size_t need = (static_cast<std::size_t>(kFramesPerPacket) - m_packetFill) * kDecimation;
        std::size_t want = std::min(need, m_source->available());
        if (m_phase == Phase::Draining)
            want = std::min(want, m_drainBudget);
        want &= ~static_cast<std::size_t>(kDecimation - 1);   // multipli del fattore
        if (want == 0)
            break;
        const std::size_t got = m_source->read(m_in.data(), want);
        if (got == 0)
            break;
        m_lastAudioNs.store(nowNs());
        if (m_phase == Phase::Draining)
            m_drainBudget -= std::min(m_drainBudget, got);

        // Il decimatore del progetto lavora su segnali complessi: la voce sta
        // sulla parte reale, i tap sono reali, il risultato è quello di un FIR
        // reale senza un secondo filtro da tenere allineato al primo.
        for (std::size_t i = 0; i < got; ++i)
            m_complexIn[i] = dsp::Complex(m_in[i], 0.0f);
        const std::size_t produced = m_decimator.process(m_complexIn.data(), got, m_complexOut.data());
        for (std::size_t i = 0; i < produced && m_packetFill < m_packet.size(); ++i) {
            // Un campione oltre 1,0 nel flusso float verrebbe tagliato dalla
            // radio.
            const float v = std::clamp(m_complexOut[i].real() * gain, -1.0f, 1.0f);
            peak = std::max(peak, std::abs(v));
            m_packet[m_packetFill++] = v;
        }
    }
    m_txPeak.store(peak);
    return m_packetFill >= static_cast<std::size_t>(kFramesPerPacket);
}

void FlexTxPacer::noteSent(quint64 sentAt)
{
    m_sent.fetch_add(1);
    m_lastSendNs.store(sentAt);
    m_txStatSent.fetch_add(1);
    const quint64 prev = m_txPrevSendNs.exchange(sentAt);
    if (prev != 0) {
        const quint64 gap = sentAt - prev;
        if (gap > 15'000'000ull)
            m_txGapsOver15.fetch_add(1);
        if (gap > m_txMaxGapNs.load())
            m_txMaxGapNs.store(gap);
    }
}

void FlexTxPacer::sendCurrentPacket()
{
    // Un pacchetto corto si completa di silenzio: la radio vuole 128 campioni.
    for (std::size_t i = m_packetFill; i < m_packet.size(); ++i)
        m_packet[i] = 0.0f;
    const quint32 sid = m_streamId.load();
    if (sid != 0) {
        buildTxAudioPacket(m_datagram, m_scratch, sid, m_packetCount, m_sampleCount,
                           m_packet.data(), kFramesPerPacket);
        if (sendDatagram(m_datagram)) {
            const quint64 sentAt = nowNs();
            if (m_sent.load() == 0) {
                traceNote(QStringLiteral("primo pacchetto di trasmissione verso %1:%2, flusso 0x%3, %4 byte")
                              .arg(m_radio.toString())
                              .arg(m_port)
                              .arg(sid, 8, 16, QLatin1Char('0'))
                              .arg(m_datagram.size()));
            }
            noteSent(sentAt);
        }
    }
    m_packetCount = static_cast<quint8>((m_packetCount + 1) & 0x0F);
    m_sampleCount += kFramesPerPacket;
    m_samplesOut += kFramesPerPacket;
    m_packetFill = 0;
}

void FlexTxPacer::run()
{
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    nativeRaiseThreadPriority();
    void* const precisionTimer = nativeCreatePrecisionTimer();
    // Attesa fuori dal blocco del mutex: chi comanda la trasmissione non deve
    // aspettarla.
    const auto pause = [&](std::unique_lock<std::mutex>& lk, int microseconds) {
        lk.unlock();
        nativePrecisionSleepUs(precisionTimer, microseconds);
        lk.lock();
    };

    std::unique_lock<std::mutex> lock(m_mutex);
    Phase seen = Phase::Idle;
    while (!m_stop) {
        if (m_phase == Phase::Idle) {
            seen = Phase::Idle;
            m_wake.wait(lock, [this] { return m_stop || m_phase != Phase::Idle; });
            continue;
        }

        const quint64 now = nowNs();
        if (m_phase == Phase::Waiting) {
            if (seen != Phase::Waiting) {
                // Una trasmissione nuova parte da un filtro pulito: la coda di
                // quella prima non deve entrare nella testa di questa.
                seen = Phase::Waiting;
                m_decimator.reset();
                m_packetFill = 0;
            }
            const bool ready = m_source && m_source->available() >= kLeadSourceSamples;
            if (!ready && now - m_phaseSinceNs < static_cast<quint64>(kStartWaitNs)) {
                pause(lock, 1000);
                continue;
            }
            m_phase = Phase::Streaming;
            m_streamStartNs = now;
            m_samplesOut = 0;
        }
        seen = m_phase;

        // Quanti campioni devono essere partiti adesso, compreso l'anticipo.
        const qint64 elapsed = static_cast<qint64>(now) + kLeadNs - static_cast<qint64>(m_streamStartNs);
        const quint64 due = elapsed > 0 ? static_cast<quint64>(elapsed) * kRate / 1'000'000'000ull : 0;
        if (due > m_samplesOut + 4 * kFramesPerPacket)
            m_late.fetch_add(1);
        // Fermi per più di 200 ms (il sistema, non la voce): recuperare a
        // raffica manderebbe alla radio più di quanto il suo buffer tenga. Si
        // riparte da adesso; il timestamp continua comunque in avanti.
        if (due > m_samplesOut + static_cast<quint64>(kRate / 5))
            m_samplesOut = due - kFramesPerPacket;

        bool finished = false;
        while (m_samplesOut < due) {
            const bool full = fillFromSource();
            if (full) {
                lock.unlock();
                sendCurrentPacket();
                lock.lock();
                continue;
            }
            if (m_phase == Phase::Draining) {
                // La coda della trasmissione: quello che resta parte, e basta.
                if (m_packetFill > 0) {
                    lock.unlock();
                    sendCurrentPacket();
                    lock.lock();
                }
                finished = true;
                break;
            }
            // La voce non arriva al ritmo della radio. Si aspetta un poco; in
            // ritardo di oltre 20 ms si manda silenzio, perché una radio senza
            // pacchetti suona un buco più lungo di quello che si riempie.
            if (due > m_samplesOut + kFramesPerPacket + kRate / 50) {
                m_underruns.fetch_add(1);
                lock.unlock();
                sendCurrentPacket();
                lock.lock();
                continue;
            }
            break;
        }

        if (m_phase == Phase::Draining && m_drainBudget == 0 && m_packetFill == 0)
            finished = true;

        if (finished) {
            // Quello che il motore ha scritto dopo il rilascio non deve uscire
            // alla trasmissione dopo.
            if (m_source)
                m_source->discard(m_source->available());
            m_phase = Phase::Idle;
            seen = Phase::Idle;
            std::function<void()> drained = m_drained;
            if (drained) {
                lock.unlock();
                drained();
                lock.lock();
            }
            continue;
        }
        pause(lock, 1000);
    }
    nativeDestroyPrecisionTimer(precisionTimer);
#ifdef _WIN32
    timeEndPeriod(1);
#endif
}

// ── FlexVitaStream ──────────────────────────────────────────────────────────

FlexVitaStream::FlexVitaStream(QObject* parent)
    : QObject(parent)
{
    m_datagram.resize(kMaxDatagram);
    m_meters.reserve(64);
    connect(&m_socket, &QUdpSocket::readyRead, this, &FlexVitaStream::onDatagrams);
}

FlexVitaStream::~FlexVitaStream()
{
    stop();
}

bool FlexVitaStream::start(quint16 preferredPort)
{
    stop();
    if (!m_socket.bind(QHostAddress::AnyIPv4, preferredPort)) {
        emit errorOccurred(tr("Non riesco ad aprire la socket UDP per il VITA-49: %1")
                               .arg(m_socket.errorString()));
        return false;
    }
    // Un IQ a 192 kS/s fa un megabyte e mezzo al secondo: un ciclo degli
    // eventi fermo per un attimo non deve perdere niente di recuperabile.
    m_socket.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, QVariant(4 << 20));
    m_lastSeq.clear();
    m_classesSeen.clear();
    m_packets = 0;
    m_lost = 0;
    m_unreadable = 0;
    if (!m_radioAddress.isNull())
        m_pacer.start(m_socket.socketDescriptor(), m_radioAddress, m_radioPort, m_txSource);
    return true;
}

void FlexVitaStream::knock(quint16 radioPort)
{
    if (!isRunning() || m_radioAddress.isNull())
        return;
    m_socket.writeDatagram(QByteArray(1, '\0'), m_radioAddress, radioPort);
}

void FlexVitaStream::stop()
{
    m_pacer.stop();
    m_socket.close();
    m_iqStreamId = 0;
    m_pacer.setStreamId(0);
    m_lastSeq.clear();
    m_classesSeen.clear();
}

void FlexVitaStream::setRadioEndpoint(const QHostAddress& address, quint16 port,
                                      dsp::SpscRing<float>* txSource)
{
    m_radioAddress = address;
    m_radioPort    = port;
    m_txSource     = txSource;
    if (isRunning())
        m_pacer.start(m_socket.socketDescriptor(), m_radioAddress, m_radioPort, m_txSource);
}

void FlexVitaStream::onDatagrams()
{
    while (m_socket.hasPendingDatagrams()) {
        const qint64 size = m_socket.readDatagram(m_datagram.data(), m_datagram.size());
        if (size <= 0)
            continue;
        VitaPacket packet;
        if (!parseVitaPacket(reinterpret_cast<const uint8_t*>(m_datagram.constData()),
                             static_cast<int>(size), packet))
            continue;
        handlePacket(packet);
    }
}

void FlexVitaStream::handlePacket(const VitaPacket& packet)
{
    if (!packet.hasClassId || !packet.classId.isFlex())
        return;

    ++m_packets;
    trackSequence(packet);

    const quint16 klass = packet.classId.packetClass;
    if (!m_classesSeen.contains(klass)) {
        m_classesSeen.insert(klass);
        traceNote(QStringLiteral("primo pacchetto di classe 0x%1 sul flusso 0x%2, %3 byte utili")
                      .arg(klass, 4, 16, QLatin1Char('0'))
                      .arg(packet.streamId, 8, 16, QLatin1Char('0'))
                      .arg(packet.payloadBytes));
    }

    const FlexClass flexClass = packet.classId.flexClass();
    if (flexClass == FlexClass::Meter) {
        handleMeters(packet);
        return;
    }
    if (packet.type != VitaPacketType::IfDataWithStream)
        return;
    // L'audio DAX ha quasi la stessa forma di un IQ (due valori float per
    // campione): lo separa il flusso, e finché il flusso non si sa, la classe,
    // che per l'IQ dice «complesso».
    if (m_iqStreamId != 0) {
        if (packet.streamId != m_iqStreamId)
            return;
    } else if (!packet.isComplex() || flexClass == FlexClass::DaxAudio) {
        return;
    }
    if (!packet.isPair32()) {
        // Un formato che non sappiamo leggere si salta, e si conta: campioni
        // plausibili sono rumore che sembra una banda.
        ++m_unreadable;
        return;
    }
    if (m_iqHandler)
        m_iqHandler(packet);
}

void FlexVitaStream::trackSequence(const VitaPacket& packet)
{
    // Il contatore da 4 bit gira ogni 16 pacchetti: un salto è un pacchetto
    // perso dalla rete, che sullo spettro si vede come rumore in più — e si
    // darebbe la colpa all'antenna.
    const auto it = m_lastSeq.constFind(packet.streamId);
    if (it != m_lastSeq.constEnd()) {
        const quint8 expected = static_cast<quint8>((*it + 1) & 0x0F);
        if (packet.packetCount != expected)
            m_lost += static_cast<quint64>((static_cast<int>(packet.packetCount) - static_cast<int>(expected) + 16) % 16);
    }
    m_lastSeq.insert(packet.streamId, packet.packetCount);
}

void FlexVitaStream::handleMeters(const VitaPacket& packet)
{
    m_meters.clear();
    const int count = packet.payloadBytes / 4;
    for (int i = 0; i < count; ++i) {
        const quint16 id    = qFromBigEndian<quint16>(packet.payload + i * 4);
        const qint16  value = qFromBigEndian<qint16>(packet.payload + i * 4 + 2);
        m_meters.insert(id, value);
    }
    if (!m_meters.isEmpty())
        emit metersReceived(m_meters);
}

} // namespace dsdr::hal::flex
