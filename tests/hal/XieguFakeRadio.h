// SPDX-License-Identifier: GPL-3.0-or-later
// Un Xiegu G7250 finto, lato rete: ascolta la sintonia sulla sua porta UDP e,
// da quando la riceve, manda IQ a 48 kS/s a chi gliel'ha chiesta, in
// datagrammi da 768 byte come quelli della radio vera (docs/backends/xiegu.md).
//
// Dice com'è fatto il protocollo che il backend si aspetta, non che una radio
// vera si comporti così.
#pragma once

#include "hal/backends/xiegu/XieguLan.h"

#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QObject>
#include <QTimer>
#include <QUdpSocket>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <random>
#include <vector>

namespace dsdr::test {

class FakeG7250 : public QObject
{
    Q_OBJECT

public:
    QHostAddress host{QHostAddress::LocalHost};
    quint16 port = 0;                 ///< zero: una qualunque
    QList<qint64> tunes;              ///< le sintonie ricevute, in Hz
    QList<double> tonesHz{3000.0};    ///< portanti, rispetto al centro
    double toneLevel = 0.25;
    double noiseLevel = 0.0005;
    bool streaming = true;            ///< falso: riceve la sintonia e tace
    quint64 packetsSent = 0;

    bool start()
    {
        if (!m_socket.bind(host, port))
            return false;
        port = m_socket.localPort();
        connect(&m_socket, &QUdpSocket::readyRead, this, &FakeG7250::onReadyRead);
        m_timer.setInterval(4);
        connect(&m_timer, &QTimer::timeout, this, &FakeG7250::onTick);
        return true;
    }

    qint64 lastTune() const { return tunes.isEmpty() ? 0 : tunes.last(); }

private slots:
    void onReadyRead()
    {
        while (m_socket.hasPendingDatagrams()) {
            QByteArray datagram(static_cast<int>(m_socket.pendingDatagramSize()), '\0');
            QHostAddress from;
            quint16 fromPort = 0;
            m_socket.readDatagram(datagram.data(), datagram.size(), &from, &fromPort);
            qint64 hz = 0;
            if (!hal::xiegu::parseTuneFrame(datagram, &hz))
                continue;
            tunes.append(hz);
            m_client = from;
            m_clientPort = fromPort;
            if (!m_timer.isActive()) {
                m_clock.restart();
                m_sent = 0;
                m_timer.start();
            }
        }
    }

    void onTick()
    {
        if (!streaming || m_clientPort == 0)
            return;
        constexpr double kRate = hal::xiegu::kIqSampleRate;
        constexpr int kPairs = hal::xiegu::kIqPairsPerPacket;
        constexpr double kPi = 3.14159265358979323846;
        const auto due = static_cast<quint64>(static_cast<double>(m_clock.elapsed()) * kRate / 1000.0);
        QByteArray payload(hal::xiegu::kIqPayloadBytes, '\0');
        auto *out = reinterpret_cast<uchar *>(payload.data());
        while (m_sent + kPairs <= due) {
            for (int i = 0; i < kPairs; ++i) {
                const double t = static_cast<double>(m_sent + static_cast<quint64>(i)) / kRate;
                double re = noiseLevel * m_gauss(m_rng);
                double im = noiseLevel * m_gauss(m_rng);
                for (double tone : tonesHz) {
                    re += toneLevel * std::cos(2.0 * kPi * tone * t);
                    im += toneLevel * std::sin(2.0 * kPi * tone * t);
                }
                const auto toInt = [](double v) {
                    return static_cast<qint16>(std::lround(std::clamp(v, -1.0, 1.0) * 32767.0));
                };
                qToLittleEndian<qint16>(toInt(re), out + i * 4);
                qToLittleEndian<qint16>(toInt(im), out + i * 4 + 2);
            }
            m_socket.writeDatagram(payload, m_client, m_clientPort);
            m_sent += kPairs;
            ++packetsSent;
        }
    }

private:
    QUdpSocket m_socket;
    QTimer m_timer;
    QElapsedTimer m_clock;
    QHostAddress m_client;
    quint16 m_clientPort = 0;
    quint64 m_sent = 0;
    std::mt19937 m_rng{7250};
    std::normal_distribution<double> m_gauss{0.0, 1.0};
};

} // namespace dsdr::test
