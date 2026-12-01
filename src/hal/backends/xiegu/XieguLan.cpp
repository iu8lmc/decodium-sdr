// SPDX-License-Identifier: GPL-3.0-or-later
#include "hal/backends/xiegu/XieguLan.h"

#include "hal/HalLog.h"

#include <QTimer>
#include <QUdpSocket>
#include <QVariant>
#include <QtEndian>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace dsdr::hal::xiegu {

namespace {

constexpr quint8 kHeader[4] = {0xAA, 0x55, 0x55, 0xAA};
constexpr quint16 kCommandTune = 0x0001;

/// Se l'IQ tace per tanto, si rimanda la sintonia: la radio comincia a
/// mandare quando riceve il comando, e un datagramma perso o una radio
/// riaccesa non devono lasciare lo spettro fermo.
constexpr qint64 kSilenceBeforeRetuneMs = 2000;
constexpr int kWatchIntervalMs = 1000;

qint64 nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

qint64 clampTuneFrequency(qint64 hz)
{
    return std::clamp(hz, kMinTuneHz, kMaxTuneHz);
}

QByteArray buildTuneFrame(qint64 hz)
{
    QByteArray frame(kTuneFrameBytes, '\0');
    auto *out = reinterpret_cast<uchar *>(frame.data());
    std::memcpy(out, kHeader, sizeof kHeader);
    qToBigEndian<quint16>(kCommandTune, out + 4);
    qToBigEndian<quint64>(static_cast<quint64>(clampTuneFrequency(hz)), out + 6);
    return frame;
}

bool parseTuneFrame(const QByteArray &frame, qint64 *hz)
{
    if (frame.size() != kTuneFrameBytes)
        return false;
    const auto *in = reinterpret_cast<const uchar *>(frame.constData());
    if (std::memcmp(in, kHeader, sizeof kHeader) != 0)
        return false;
    if (qFromBigEndian<quint16>(in + 4) != kCommandTune)
        return false;
    if (hz)
        *hz = static_cast<qint64>(qFromBigEndian<quint64>(in + 6));
    return true;
}

std::size_t decodeIqPayload(const char *data, std::size_t bytes, float *out, bool swapIq)
{
    const std::size_t pairs = bytes / 4;
    const auto *in = reinterpret_cast<const uchar *>(data);
    constexpr float kScale = 1.0f / 32768.0f;
    for (std::size_t i = 0; i < pairs; ++i) {
        const float a = static_cast<float>(qFromLittleEndian<qint16>(in + i * 4)) * kScale;
        const float b = static_cast<float>(qFromLittleEndian<qint16>(in + i * 4 + 2)) * kScale;
        out[i * 2] = swapIq ? b : a;
        out[i * 2 + 1] = swapIq ? a : b;
    }
    return pairs;
}

XieguLanLink::XieguLanLink(QObject *parent)
    : QObject(parent)
{
}

XieguLanLink::~XieguLanLink() = default;

qint64 XieguLanLink::msSinceLastPacket() const
{
    const qint64 last = m_lastPacketMs.load(std::memory_order_relaxed);
    return last < 0 ? -1 : nowMs() - last;
}

void XieguLanLink::start(const QString &radioAddress, quint16 radioPort, quint16 localPort,
                         bool swapIq)
{
    stop();
    m_radio = QHostAddress(radioAddress);
    if (m_radio.isNull()) {
        emit failed(tr("Indirizzo del G7250 non valido: «%1»").arg(radioAddress));
        return;
    }
    m_radioPort = radioPort;
    m_swapIq = swapIq;
    m_decoded.assign(static_cast<std::size_t>(kIqPairsPerPacket) * 2 * 4, 0.0f);
    m_datagram.resize(65536);

    m_socket = new QUdpSocket(this);
    // Grande abbastanza per qualche decimo di secondo di IQ: il thread del
    // collegamento può tardare, la radio no.
    m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, QVariant(1 << 20));
    const QHostAddress bindAddress = m_radio.isLoopback()
        ? QHostAddress(QHostAddress::LocalHost) : QHostAddress(QHostAddress::AnyIPv4);
    if (!m_socket->bind(bindAddress, localPort)) {
        const QString why = m_socket->errorString();
        delete m_socket;
        m_socket = nullptr;
        emit failed(tr("Non riesco ad ascoltare l'IQ sulla porta UDP %1 (%2). "
                       "Se è aperto HDSDR con l'ExtIO del G7250, la porta è sua.")
                        .arg(localPort).arg(why));
        return;
    }
    connect(m_socket, &QUdpSocket::readyRead, this, &XieguLanLink::onReadyRead);

    m_watch = new QTimer(this);
    m_watch->setInterval(kWatchIntervalMs);
    connect(m_watch, &QTimer::timeout, this, &XieguLanLink::onWatch);
    m_watch->start();

    qCInfo(dsdrHal) << "xiegu: IQ in ascolto su UDP" << m_socket->localPort()
                    << "— radio" << m_radio.toString() << m_radioPort;
    emit started(m_socket->localPort());
    if (m_tunedHz > 0)
        sendTune();
}

void XieguLanLink::stop()
{
    if (m_watch) {
        m_watch->stop();
        delete m_watch;
        m_watch = nullptr;
    }
    if (m_socket) {
        m_socket->close();
        delete m_socket;
        m_socket = nullptr;
    }
}

void XieguLanLink::tune(qint64 hz)
{
    if (hz <= 0)
        return;
    m_tunedHz = clampTuneFrequency(hz);
    sendTune();
}

void XieguLanLink::sendTune()
{
    if (!m_socket || m_tunedHz <= 0)
        return;
    // Dallo stesso socket che riceve: la porta di partenza è quella su cui
    // aspettiamo l'IQ, e una radio (o una radio finta) che risponde al
    // mittente la trova.
    m_socket->writeDatagram(buildTuneFrame(m_tunedHz), m_radio, m_radioPort);
}

void XieguLanLink::onReadyRead()
{
    while (m_socket && m_socket->hasPendingDatagrams()) {
        QHostAddress from;
        quint16 fromPort = 0;
        const qint64 size = m_socket->readDatagram(m_datagram.data(), m_datagram.size(),
                                                   &from, &fromPort);
        if (size <= 0)
            continue;
        // Solo la radio: su una rete di stazione possono arrivare altri
        // datagrammi sulla stessa porta, e prenderli per IQ disegnerebbe
        // rumore nello spettro.
        if (!from.isEqual(m_radio, QHostAddress::TolerantConversion)) {
            m_foreign.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (size % 4 != 0 || size > static_cast<qint64>(m_decoded.size()) * 2) {
            m_odd.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (size != kIqPayloadBytes)
            m_odd.fetch_add(1, std::memory_order_relaxed);   // si usa, ma si conta
        const std::size_t pairs = decodeIqPayload(m_datagram.constData(),
                                                  static_cast<std::size_t>(size),
                                                  m_decoded.data(), m_swapIq);
        m_packets.fetch_add(1, std::memory_order_relaxed);
        m_lastPacketMs.store(nowMs(), std::memory_order_relaxed);
        if (m_handler && pairs > 0)
            m_handler(m_decoded.data(), pairs);
    }
}

void XieguLanLink::onWatch()
{
    if (m_tunedHz <= 0)
        return;
    const qint64 silent = msSinceLastPacket();
    if (silent >= 0 && silent < kSilenceBeforeRetuneMs)
        return;
    m_retunes.fetch_add(1, std::memory_order_relaxed);
    sendTune();
}

} // namespace dsdr::hal::xiegu
