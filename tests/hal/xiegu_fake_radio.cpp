// SPDX-License-Identifier: GPL-3.0-or-later
// Un Xiegu G7250 finto, lato rete, da lanciare a mano: per vedere DECODIUM SDR
// ricevere lo spettro dalla LAN senza la radio.
//
//   xiegu_fake_radio --host 127.0.0.4
//   DSDR_XIEGU_ADDRESS=127.0.0.4 decodium-sdr --backend xiegu --auto-connect
//
// Senza CI-V: il backend riceve e non trasmette, e il centro lo decide il
// client. Manda rumore e tre portanti attorno alla frequenza chiesta.
//
// Come la radio finta delle prove (XieguFakeRadio.h): non dice che una radio
// vera si comporti così.
#include "XieguFakeRadio.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QTimer>

#include <cstdio>

using dsdr::test::FakeG7250;

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("xiegu_fake_radio"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Xiegu G7250 finto (lato rete) per DECODIUM SDR."));
    parser.addHelpOption();
    const QCommandLineOption hostOption(QStringLiteral("host"),
                                        QStringLiteral("Indirizzo su cui ascoltare."),
                                        QStringLiteral("ip"), QStringLiteral("127.0.0.4"));
    const QCommandLineOption portOption(QStringLiteral("port"),
                                        QStringLiteral("Porta UDP dei comandi."),
                                        QStringLiteral("porta"), QStringLiteral("50002"));
    const QCommandLineOption secondsOption(QStringLiteral("seconds"),
                                           QStringLiteral("Dopo quanti secondi uscire (0 = mai)."),
                                           QStringLiteral("s"), QStringLiteral("0"));
    parser.addOptions({hostOption, portOption, secondsOption});
    parser.process(app);

    FakeG7250 radio;
    radio.host = QHostAddress(parser.value(hostOption));
    radio.port = static_cast<quint16>(parser.value(portOption).toUInt());
    radio.tonesHz = {3000.0, -8000.0, 15500.0};
    radio.toneLevel = 0.02;
    radio.noiseLevel = 0.0005;
    if (!radio.start()) {
        std::fprintf(stderr, "xiegu_fake_radio: non riesco ad ascoltare %s:%u\n",
                     qPrintable(radio.host.toString()), radio.port);
        return 1;
    }
    std::printf("xiegu_fake_radio: comandi su %s:%u\n", qPrintable(radio.host.toString()), radio.port);
    std::fflush(stdout);

    QTimer report;
    report.setInterval(5000);
    QObject::connect(&report, &QTimer::timeout, [&] {
        std::printf("xiegu_fake_radio: sintonia %lld Hz, %llu pacchetti IQ mandati\n",
                    static_cast<long long>(radio.lastTune()),
                    static_cast<unsigned long long>(radio.packetsSent));
        std::fflush(stdout);
    });
    report.start();

    const int seconds = parser.value(secondsOption).toInt();
    if (seconds > 0)
        QTimer::singleShot(seconds * 1000, &app, &QCoreApplication::quit);
    return app.exec();
}
