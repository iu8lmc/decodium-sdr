// SPDX-License-Identifier: GPL-3.0-or-later
// Una radio FlexRadio finta da lanciare a mano: per vedere DECODIUM SDR
// collegarsi, ricevere uno spettro, aprire il pannello e trasmettere, senza
// la radio.
//
//   flex_fake_radio --host 127.0.0.2 --port 4992 --data-port 4991
//   DSDR_FLEX_ADDRESS=127.0.0.2 decodium-sdr --backend flex --auto-connect
//
// Un indirizzo di loopback diverso da 127.0.0.1 tiene le porte vere (4992 e
// 4991) lontane da un'altra radio finta o da un SmartSDR sulla stessa
// macchina. Manda DAX IQ a 192 kS/s — rumore e tre portanti — e conta i
// pacchetti di trasmissione che riceve.
//
// Come la radio finta delle prove (FlexFakeRadio.h, da Decodium 4.0): non dice
// che una radio vera si comporti così.
#include "FlexFakeRadio.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QRandomGenerator>
#include <QTimer>

#include <cmath>
#include <cstdio>

using dsdr::test::FakeFlex;
using namespace dsdr::hal::flex;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("flex_fake_radio"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("FlexRadio finto per DECODIUM SDR."));
    parser.addHelpOption();
    const QCommandLineOption hostOption(QStringLiteral("host"),
                                        QStringLiteral("Indirizzo su cui ascoltare."),
                                        QStringLiteral("ip"), QStringLiteral("127.0.0.2"));
    const QCommandLineOption portOption(QStringLiteral("port"),
                                        QStringLiteral("Porta TCP dei comandi."),
                                        QStringLiteral("porta"), QStringLiteral("4992"));
    const QCommandLineOption dataOption(QStringLiteral("data-port"),
                                        QStringLiteral("Porta UDP dei dati."),
                                        QStringLiteral("porta"), QStringLiteral("4991"));
    const QCommandLineOption noGuiOption(QStringLiteral("no-gui"),
                                         QStringLiteral("Nessuna stazione SmartSDR già collegata."));
    const QCommandLineOption secondsOption(QStringLiteral("seconds"),
                                           QStringLiteral("Dopo quanti secondi uscire (0 = mai)."),
                                           QStringLiteral("s"), QStringLiteral("0"));
    parser.addOptions({hostOption, portOption, dataOption, noGuiOption, secondsOption});
    parser.process(app);

    FakeFlex radio;
    radio.host = QHostAddress(parser.value(hostOption));
    radio.apiPort = static_cast<quint16>(parser.value(portOption).toUInt());
    radio.wantedDataPort = static_cast<quint16>(parser.value(dataOption).toUInt());
    radio.guiStation = !parser.isSet(noGuiOption);
    if (!radio.start()) {
        std::fprintf(stderr, "flex_fake_radio: non riesco ad ascoltare %s:%u / UDP %u\n",
                     qPrintable(radio.host.toString()), radio.apiPort, radio.wantedDataPort);
        return 1;
    }
    std::printf("flex_fake_radio: comandi %s:%u, dati UDP %u\n",
                qPrintable(radio.host.toString()), radio.server.serverPort(), radio.data.localPort());
    std::fflush(stdout);

    // DAX IQ a 192 kS/s: rumore e tre portanti, al ritmo del tempo vero.
    constexpr double kRate = 192000.0;
    constexpr double kPi = 3.14159265358979323846;
    constexpr int kPairs = 256;
    const double tones[] = {20'000.0, -35'000.0, 61'500.0};
    const double levels[] = {0.02, 0.005, 0.001};
    QElapsedTimer clock;
    clock.start();
    quint64 sent = 0;
    quint8 count = 0;
    QByteArray payload(kPairs * 8, '\0');
    QTimer iq;
    iq.setInterval(5);
    QObject::connect(&iq, &QTimer::timeout, [&] {
        quint16 port = 0;
        {
            QMutexLocker lock(&radio.mutex);
            port = radio.clientUdpPort;
        }
        if (port == 0 || !radio.client || !radio.iqStreamOpen.load()) {
            clock.restart();
            sent = 0;
            return;
        }
        const quint64 due = static_cast<quint64>(clock.elapsed() * kRate / 1000.0);
        auto *rng = QRandomGenerator::global();
        while (sent + kPairs <= due) {
            auto *out = reinterpret_cast<uchar *>(payload.data());
            for (int i = 0; i < kPairs; ++i) {
                const double t = static_cast<double>(sent + static_cast<quint64>(i)) / kRate;
                double re = (rng->generateDouble() - 0.5) * 2e-4;
                double im = (rng->generateDouble() - 0.5) * 2e-4;
                for (int k = 0; k < 3; ++k) {
                    re += levels[k] * std::cos(2.0 * kPi * tones[k] * t);
                    im += levels[k] * std::sin(2.0 * kPi * tones[k] * t);
                }
                // Come la radio: scala ±32768, little-endian.
                const float fi = static_cast<float>(re * 32768.0);
                const float fq = static_cast<float>(im * 32768.0);
                quint32 bits;
                std::memcpy(&bits, &fi, sizeof bits);
                qToLittleEndian<quint32>(bits, out + i * 8);
                std::memcpy(&bits, &fq, sizeof bits);
                qToLittleEndian<quint32>(bits, out + i * 8 + 4);
            }
            const QByteArray packet = buildFlexDataPacket(VitaPacketType::IfDataWithStream,
                                                          FakeFlex::kIqStream, FlexClass::DaxIq192k,
                                                          payload.constData(), payload.size(), count,
                                                          sent);
            count = static_cast<quint8>((count + 1) & 0x0F);
            radio.data.writeDatagram(packet, radio.clientAddress(), port);
            sent += kPairs;
        }
    });
    iq.start();

    QTimer report;
    report.setInterval(5000);
    QObject::connect(&report, &QTimer::timeout, [&] {
        QMutexLocker lock(&radio.mutex);
        std::printf("flex_fake_radio: %lld comandi, %lld pacchetti di trasmissione ricevuti\n",
                    static_cast<long long>(radio.commands.size()),
                    static_cast<long long>(radio.txPackets.size()));
        std::fflush(stdout);
    });
    report.start();

    const int seconds = parser.value(secondsOption).toInt();
    if (seconds > 0)
        QTimer::singleShot(seconds * 1000, &app, &QCoreApplication::quit);
    return app.exec();
}
