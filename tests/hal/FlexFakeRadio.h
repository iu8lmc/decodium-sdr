// SPDX-License-Identifier: GPL-3.0-or-later
// Una radio FlexRadio finta, per le prove e per vedere il backend lavorare
// senza la radio.
//
// Viene dalla radio finta di Decodium 4.0 (tests/test_flex_radio.cpp al commit
// a28f0551, GPL-3.0, stesso autore), che riproduce quello che ha fatto una
// FLEX-8600 vera: gli identificativi esadecimali senza "0x" nelle risposte, lo
// stato dei flussi che arriva prima della risposta, una stazione GUI
// (SmartSDR) a cui legarsi. Qui risponde anche ai comandi del DAX IQ e manda
// pacchetti IQ, che sono la parte di DECODIUM SDR.
//
// Non prova che una radio vera si comporti così. Prova il backend con una
// radio che si comporta così.
#pragma once

#include "hal/backends/flex/FlexVita.h"

#include <QHostAddress>
#include <QMutex>
#include <QNetworkDatagram>
#include <QObject>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QUdpSocket>
#include <QtEndian>

#include <atomic>
#include <cstring>

namespace dsdr::test {

using namespace dsdr::hal::flex;

// Una radio finta: API su TCP, dati su UDP 4991.
class FakeFlex : public QObject
{
public:
    QMutex mutex;   // commands, txPackets, clientUdpPort: letti dal thread del test
    QTcpServer server{this};
    QTcpSocket *client{nullptr};
    QUdpSocket data{this};
    QStringList commands;
    quint16 clientUdpPort{0};
    QList<QByteArray> txPackets;
    static constexpr quint32 kIqStream = 0x20000000;
    static constexpr quint32 kTxStream = 0x84000000;

    // Come si comporta.
    bool guiStation{true};       // SmartSDR collegato: ci si lega a lui
    bool rejectDaxIqForm{false}; // la radio non conosce la forma "type=dax_iq"
    bool sliceIsTx{true};
    // Senza stazione GUI la radio parte vuota, come una radio vera a cui non è
    // collegato SmartSDR: niente slice e niente panadapter finché il client
    // non li apre. `slice create` vuole la frequenza, e un panafall nuovo
    // porta con sé la sua slice.
    bool panBringsSlice{true};   // falso: la slice va chiesta a parte
    bool hasSlice{false};
    bool hasPan{false};
    std::atomic<bool> iqStreamOpen{false};   // letto anche da chi manda i campioni
    QString sliceMhz{QStringLiteral("14.074000")};
    QString panCenter{QStringLiteral("14.100000")};

    // Dove ascolta. Una radio vera ha i comandi sulla 4992 e i dati sulla 4991;
    // nelle prove le porte sono qualunque, perché sulla macchina che prova può
    // esserci già un'altra radio finta.
    QHostAddress host{QHostAddress::LocalHost};
    quint16 apiPort{0};
    quint16 wantedDataPort{0};

    bool start()
    {
        hasSlice = guiStation;
        hasPan = guiStation;
        if (!server.listen(host, apiPort))
            return false;
        if (!data.bind(host, wantedDataPort))
            return false;
        connect(&server, &QTcpServer::newConnection, this, [this] {
            client = server.nextPendingConnection();
            connect(client, &QTcpSocket::readyRead, this, [this] { onCommands(); });
            send(QStringLiteral("V1.4.0.0"));
            send(QStringLiteral("H1234ABCD"));
        });
        connect(&data, &QUdpSocket::readyRead, this, [this] {
            while (data.hasPendingDatagrams()) {
                const QByteArray d = data.receiveDatagram().data();
                QMutexLocker lock(&mutex);
                txPackets.append(d);
            }
        });
        return true;
    }

    // Il client a cui mandare i dati: quello collegato ai comandi.
    QHostAddress clientAddress() const
    {
        return client ? client->peerAddress() : QHostAddress(QHostAddress::LocalHost);
    }

    void send(const QString &line)
    {
        if (client)
            client->write((line + QLatin1Char('\n')).toUtf8());
    }

    // Di chi sono slice e panadapter: della stazione GUI, o nostri.
    QString owner() const
    {
        return guiStation ? QStringLiteral("11112222") : QStringLiteral("1234ABCD");
    }

    void announceSlice()
    {
        send(QStringLiteral("S%1|slice 0 in_use=1 RF_frequency=%2 mode=USB "
                            "index_letter=A pan=0x40000000 dax=0 tx=%3 active=1 "
                            "mode_list=LSB,USB,AM,CW,DIGL,DIGU,FM rxant=ANT1 txant=ANT1 "
                            "ant_list=ANT1,ANT2,RX_A,XVTA tx_ant_list=ANT1,ANT2,XVTA "
                            "wnb=0 wnb_level=50 client_handle=0x%1")
                 .arg(owner(), sliceMhz)
                 .arg(sliceIsTx ? 1 : 0));
    }

    void announcePan()
    {
        send(QStringLiteral("S0|display pan 0x40000000 center=%1 bandwidth=0.200000 "
                            "daxiq_channel=0 client_handle=0x%2")
                 .arg(panCenter, owner()));
    }

    void onCommands()
    {
        while (client->canReadLine()) {
            const QString line = QString::fromUtf8(client->readLine()).trimmed();
            const int bar = line.indexOf(QLatin1Char('|'));
            if (!line.startsWith(QLatin1Char('C')) || bar < 0)
                continue;
            const QString seq = line.mid(1, bar - 1);
            const QString cmd = line.mid(bar + 1);
            if (cmd != QLatin1String("ping")) {
                QMutexLocker lock(&mutex);
                commands.append(cmd);
            }
            QString code = QStringLiteral("0");
            QString body;
            if (cmd.startsWith(QLatin1String("client udpport "))) {
                QMutexLocker lock(&mutex);
                clientUdpPort = static_cast<quint16>(cmd.mid(15).toUInt());
            } else if (cmd == QLatin1String("sub client all") && guiStation) {
                send(QStringLiteral("S0|client 0x11112222 connected local_ptt=1 client_id=AAAA-BBBB "
                                    "program=SmartSDR-Win station=Shack"));
            } else if (cmd == QLatin1String("sub slice all")) {
                if (hasSlice)
                    announceSlice();
            } else if (cmd == QLatin1String("sub pan all")) {
                if (hasPan)
                    announcePan();
            } else if (cmd.startsWith(QLatin1String("display panafall create"))
                       || cmd.startsWith(QLatin1String("display pan create"))) {
                hasPan = true;
                announcePan();
                // Il panafall nuovo arriva con la sua slice.
                if (!hasSlice && panBringsSlice) {
                    hasSlice = true;
                    announceSlice();
                }
                body = QStringLiteral("0x40000000,0x42000000");
            } else if (cmd.startsWith(QLatin1String("slice create"))) {
                const int at = cmd.indexOf(QLatin1String("freq="));
                if (at < 0 || !hasPan) {
                    // Senza frequenza, o senza un panadapter su cui stare.
                    code = QStringLiteral("50000016");
                } else {
                    sliceMhz = cmd.mid(at + 5).section(QLatin1Char(' '), 0, 0);
                    hasSlice = true;
                    announceSlice();
                    body = QStringLiteral("0");
                }
            } else if (cmd == QLatin1String("slice remove 0")) {
                hasSlice = false;
                send(QStringLiteral("S0|slice 0 in_use=0"));
            } else if (cmd == QLatin1String("display pan remove 0x40000000")) {
                hasPan = false;
                iqStreamOpen = false;
                send(QStringLiteral("S0|display pan 0x40000000 removed"));
            } else if (cmd.startsWith(QLatin1String("stream remove 0x20000000"))) {
                iqStreamOpen = false;
            } else if (cmd == QLatin1String("sub tx all")) {
                send(QStringLiteral("S0|transmit freq=14.074000 dax=0 mox=0 rfpower=100 tunepower=10 "
                                    "compander=0 speech_processor_enable=0"));
                send(QStringLiteral("S0|profile tx list=Default^SSB^DIGI"));
                send(QStringLiteral("S0|profile tx current=DIGI"));
            } else if (cmd == QLatin1String("sub meter all")) {
                send(QStringLiteral("S0|meter 3.src=TX-#3.num=1#3.nam=FWDPWR#3.low=0.0#3.hi=60.0"
                                    "#3.unit=dBm#4.src=TX-#4.num=1#4.nam=SWR#4.low=1.0#4.hi=99.0#4.unit=SWR#"));
            } else if (cmd.startsWith(QLatin1String("display pan set 0x40000000 daxiq_channel="))) {
                if (rejectDaxIqForm || !hasPan)
                    code = QStringLiteral("50000016");
                else
                    send(QStringLiteral("S0|display pan 0x40000000 daxiq_channel=%1").arg(cmd.section(QLatin1Char('='), 1)));
            } else if (cmd.startsWith(QLatin1String("display pan set 0x40000000 center="))) {
                panCenter = cmd.section(QLatin1Char('='), 1);
                send(QStringLiteral("S0|display pan 0x40000000 center=%1").arg(panCenter));
            } else if (cmd.startsWith(QLatin1String("stream create type=dax_iq"))) {
                if (rejectDaxIqForm || !hasPan) {
                    code = QStringLiteral("50000016");
                } else {
                    iqStreamOpen = true;
                    // Lo stato arriva prima della risposta, e la risposta è
                    // esadecimale senza "0x".
                    send(QStringLiteral("S1234ABCD|stream 0x%1 type=dax_iq daxiq_channel=1 pan=0x40000000 "
                                        "client_handle=0x1234ABCD")
                             .arg(kIqStream, 8, 16, QLatin1Char('0')));
                    body = QString::number(kIqStream, 16);
                }
            } else if (cmd.startsWith(QLatin1String("stream create daxiq="))) {
                iqStreamOpen = true;
                body = QString::number(kIqStream, 16);
            } else if (cmd == QLatin1String("stream create type=dax_tx")) {
                send(QStringLiteral("S1234ABCD|stream 0x%1 type=dax_tx client_handle=0x1234ABCD tx=0")
                         .arg(kTxStream, 8, 16, QLatin1Char('0')));
                body = QString::number(kTxStream, 16);
            } else if (cmd.startsWith(QLatin1String("stream set 0x84000000 tx=1"))) {
                send(QStringLiteral("S0|stream 0x%1 type=dax_tx client_handle=0x1234ABCD tx=1")
                         .arg(kTxStream, 8, 16, QLatin1Char('0')));
            } else if (cmd == QLatin1String("transmit set dax=1")) {
                send(QStringLiteral("S0|transmit dax=1"));
            } else if (cmd.startsWith(QLatin1String("slice tune 0 "))) {
                sliceMhz = cmd.section(QLatin1Char(' '), 3, 3);
                send(QStringLiteral("S1234ABCD|slice 0 RF_frequency=%1").arg(sliceMhz));
            } else if (cmd == QLatin1String("xmit 1")) {
                send(QStringLiteral("S0|interlock state=PTT_REQUESTED source=SW"));
                send(QStringLiteral("S0|interlock state=TRANSMITTING source=SW"));
            } else if (cmd == QLatin1String("xmit 0")) {
                send(QStringLiteral("S0|interlock state=UNKEY_REQUESTED"));
                send(QStringLiteral("S0|interlock state=READY"));
            }
            send(QStringLiteral("R%1|%2|%3").arg(seq, code, body));
        }
    }

    // Pacchetti DAX IQ verso il client, come li manda la radio: float32 I/Q
    // little-endian in scala ±32768, classe 0x02E6 (192 kS/s). `i0` e `q0`
    // sono in scala ±1, quella che il backend deve restituire.
    void sendIq(int packets, float i0 = 0.5f, float q0 = -0.25f)
    {
        quint16 port = 0;
        {
            QMutexLocker lock(&mutex);
            port = clientUdpPort;
        }
        for (int p = 0; p < packets; ++p) {
            QByteArray payload(256 * 8, '\0');
            auto *out = reinterpret_cast<uchar *>(payload.data());
            for (int i = 0; i < 256; ++i) {
                const float fi = i0 * 32768.0f;
                const float fq = q0 * 32768.0f;
                quint32 bits;
                std::memcpy(&bits, &fi, sizeof bits);
                qToLittleEndian<quint32>(bits, out + i * 8);
                std::memcpy(&bits, &fq, sizeof bits);
                qToLittleEndian<quint32>(bits, out + i * 8 + 4);
            }
            const QByteArray packet = buildFlexDataPacket(VitaPacketType::IfDataWithStream, kIqStream,
                                                          FlexClass::DaxIq192k, payload.constData(),
                                                          payload.size(), static_cast<quint8>(p & 0x0F),
                                                          static_cast<quint64>(p) * 256);
            data.writeDatagram(packet, clientAddress(), port);
        }
    }
};

} // namespace dsdr::test
