// SPDX-License-Identifier: GPL-3.0-or-later
// Il server TCI, provato da fuori: un client WebSocket scritto a mano che si
// collega davvero, e una radio di cartone al posto della sessione.
//
// Quello che si prova è il contratto che i client si aspettano da ExpertSDR —
// il saluto, l'eco di ogni comando, l'audio con la sua intestazione — perché
// un client TCI che non riceve l'eco di un comando non dà errore: resta ad
// aspettare, e chi lo usa vede solo una radio che «non comunica».
#include "core/TciProtocol.h"
#include "core/TciServer.h"
#include "core/TciWebSocket.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTcpSocket>
#include <QTest>
#include <QtEndian>

#include <cstring>
#include <vector>

using namespace dsdr;
using namespace dsdr::core;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, int timeoutMs = 3000)
{
    QElapsedTimer clock;
    clock.start();
    while (!predicate() && clock.elapsed() < timeoutMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    return predicate();
}

class CardboardRadio : public TciRadio
{
public:
    State state;
    TxBuffer tx;
    bool tciStartAudio(TxBuffer ring) override
    {
        tx = ring;
        return tciSetPtt(true);
    }
    int pttRequests = 0;

    CardboardRadio()
    {
        state.running = true;
        state.ddsHz = 14'100'000;
        state.vfoHz = 14'074'000;
        state.mode = DemodMode::Usb;
        state.filterLowHz = 300;
        state.filterHighHz = 2700;
        state.minHz = 10'000;
        state.maxHz = 55'000'000;
        state.sampleRate = 768'000.0;
        state.signalDb = -97.4;
    }

    State tciState() const override { return state; }
    void tciSetVfo(qint64 hz) override { state.vfoHz = hz; }
    void tciSetDds(qint64 hz) override { state.ddsHz = hz; }
    void tciSetMode(DemodMode mode) override { state.mode = mode; }
    void tciSetFilter(int lowHz, int highHz) override
    {
        state.filterLowHz = lowHz;
        state.filterHighHz = highHz;
    }
    bool tciSetPtt(bool transmit) override
    {
        ++pttRequests;
        if (transmit && !state.canTransmit)
            return false;
        state.transmitting = transmit;
        return true;
    }
    void tciSetDrive(int percent) override { state.drivePercent = percent; }
};

/// Il minimo di un client WebSocket: stretta di mano, frame mascherati in
/// uscita, frame in chiaro in entrata.
class WsClient
{
public:
    QTcpSocket socket;
    QStringList texts;
    QList<QByteArray> binaries;
    int pongs = 0;
    bool handshakeDone = false;
    QByteArray acceptHeader;

    bool open(quint16 port)
    {
        socket.connectToHost(QHostAddress::LocalHost, port);
        if (!socket.waitForConnected(3000))
            return false;
        socket.write("GET / HTTP/1.1\r\n"
                     "Host: 127.0.0.1\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n\r\n");
        return waitFor([this] { pump(); return handshakeDone; });
    }

    void sendFrame(quint8 firstByte, const QByteArray &payload)
    {
        QByteArray frame;
        frame.append(static_cast<char>(firstByte));
        if (payload.size() < 126) {
            frame.append(static_cast<char>(0x80 | payload.size()));
        } else {
            frame.append(static_cast<char>(0x80 | 126));
            uchar be[2];
            qToBigEndian<quint16>(static_cast<quint16>(payload.size()), be);
            frame.append(reinterpret_cast<const char *>(be), 2);
        }
        const char mask[4] = {0x11, 0x22, 0x33, 0x44};
        frame.append(mask, 4);
        QByteArray masked = payload;
        for (int i = 0; i < masked.size(); ++i)
            masked[i] = static_cast<char>(masked[i] ^ mask[i & 3]);
        frame.append(masked);
        socket.write(frame);
        socket.flush();
    }

    void sendText(const QByteArray &text) { sendFrame(0x81, text); }

    void pump()
    {
        m_buffer.append(socket.readAll());
        if (!handshakeDone) {
            const int end = m_buffer.indexOf("\r\n\r\n");
            if (end < 0)
                return;
            const QByteArray head = m_buffer.left(end);
            m_buffer.remove(0, end + 4);
            if (!head.startsWith("HTTP/1.1 101"))
                return;
            for (const QByteArray &line : head.split('\n')) {
                if (line.toLower().startsWith("sec-websocket-accept:"))
                    acceptHeader = line.mid(line.indexOf(':') + 1).trimmed();
            }
            handshakeDone = true;
        }
        for (;;) {
            if (m_buffer.size() < 2)
                return;
            const auto *p = reinterpret_cast<const uchar *>(m_buffer.constData());
            const quint8 opcode = p[0] & 0x0F;
            quint64 length = p[1] & 0x7F;
            int offset = 2;
            if (length == 126) {
                if (m_buffer.size() < 4)
                    return;
                length = qFromBigEndian<quint16>(p + 2);
                offset = 4;
            } else if (length == 127) {
                if (m_buffer.size() < 10)
                    return;
                length = qFromBigEndian<quint64>(p + 2);
                offset = 10;
            }
            if (static_cast<quint64>(m_buffer.size()) < offset + length)
                return;
            const QByteArray payload = m_buffer.mid(offset, static_cast<int>(length));
            m_buffer.remove(0, offset + static_cast<int>(length));
            if (opcode == 0x1)
                texts.append(QString::fromUtf8(payload));
            else if (opcode == 0x2)
                binaries.append(payload);
            else if (opcode == 0xA)
                ++pongs;
        }
    }

    bool waitForText(const QString &text, int timeoutMs = 3000)
    {
        return waitFor([&] { pump(); return texts.contains(text); }, timeoutMs);
    }

private:
    QByteArray m_buffer;
};

struct Rig
{
    CardboardRadio radio;
    TciServer server{&radio};
    quint16 port = 0;

    bool start()
    {
        if (!server.start(QHostAddress(QHostAddress::LocalHost), {0}))
            return false;
        port = static_cast<quint16>(server.ports().value(0));
        return port != 0;
    }
};

quint32 headerField(const QByteArray &frame, int index)
{
    return qFromLittleEndian<quint32>(
        reinterpret_cast<const uchar *>(frame.constData()) + index * 4);
}

} // namespace

class TstTciServer : public QObject
{
    Q_OBJECT

private slots:
    void acceptKeyIsTheOneOfTheRfc()
    {
        // RFC 6455 §1.3: la chiave d'esempio e la sua risposta.
        QCOMPARE(TciWebSocket::acceptKey("dGhlIHNhbXBsZSBub25jZQ=="),
                 QByteArray("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));
    }

    void commandsAreSplitAndLowercased()
    {
        const auto commands = tci::parseCommands(QStringLiteral("VFO:0,0,7074000; ;ready;Modulation:0, digu ;"));
        QCOMPARE(commands.size(), 3);
        QCOMPARE(commands.at(0).name, QStringLiteral("vfo"));
        QCOMPARE(commands.at(0).args, (QStringList{"0", "0", "7074000"}));
        QCOMPARE(commands.at(1).name, QStringLiteral("ready"));
        QVERIFY(commands.at(1).args.isEmpty());
        QCOMPARE(commands.at(2).args.at(1), QStringLiteral("digu"));
    }

    void everyModeWeAnnounceComesBack()
    {
        for (const QString &name : tci::modulationsList().split(QLatin1Char(','))) {
            DemodMode mode = DemodMode::Usb;
            QVERIFY2(tci::modeFromName(name.toLower(), mode), qPrintable(name));
            QCOMPARE(tci::modeName(mode), name);
        }
        DemodMode mode = DemodMode::Usb;
        QVERIFY(!tci::modeFromName(QStringLiteral("drm"), mode));
    }

    void streamFrameHasTheSixtyFourByteHeader()
    {
        const float samples[4] = {0.5f, -0.25f, 1.0f, -1.0f};
        const QByteArray frame = tci::streamFrame(0, 48000, tci::SampleType::Float32,
                                                  tci::StreamType::RxAudio, 2, samples, 4);
        QCOMPARE(frame.size(), 64 + 16);
        QCOMPARE(headerField(frame, 0), 0u);       // ricevitore
        QCOMPARE(headerField(frame, 1), 48000u);   // frequenza di campionamento
        QCOMPARE(headerField(frame, 2), 3u);       // float32
        QCOMPARE(headerField(frame, 5), 4u);       // campioni, non frame
        QCOMPARE(headerField(frame, 6), 1u);       // audio ricevuto
        QCOMPARE(headerField(frame, 7), 2u);       // canali
        float back[4];
        std::memcpy(back, frame.constData() + 64, sizeof(back));
        for (int i = 0; i < 4; ++i)
            QCOMPARE(back[i], samples[i]);

        const QByteArray ints = tci::streamFrame(0, 48000, tci::SampleType::Int16,
                                                 tci::StreamType::RxAudio, 2, samples, 4);
        QCOMPARE(ints.size(), 64 + 8);
        QCOMPARE(qFromLittleEndian<qint16>(reinterpret_cast<const uchar *>(ints.constData()) + 64 + 4),
                 qint16(32767));
    }

    void theGreetingDescribesTheRadio()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QCOMPARE(client.acceptHeader, QByteArray("s3pPLMBiTxaQ9kYGzzhZRbK+xOo="));

        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        QCOMPARE(client.texts.first(), QStringLiteral("protocol:ExpertSDR3,2.0;"));
        QVERIFY(client.texts.contains(QStringLiteral("receive_only:true;")));
        QVERIFY(client.texts.contains(QStringLiteral("vfo_limits:10000,55000000;")));
        QVERIFY(client.texts.contains(QStringLiteral("dds:0,14100000;")));
        QVERIFY(client.texts.contains(QStringLiteral("if:0,0,-26000;")));
        QVERIFY(client.texts.contains(QStringLiteral("vfo:0,0,14074000;")));
        QVERIFY(client.texts.contains(QStringLiteral("modulation:0,USB;")));
        QVERIFY(client.texts.contains(QStringLiteral("rx_filter_band:0,300,2700;")));
        // `start;` viene prima di `ready;`: un client che aspetta la radio
        // accesa per dirsi pronto non deve restare a metà.
        QVERIFY(client.texts.indexOf(QStringLiteral("start;")) >= 0);
        QVERIFY(client.texts.indexOf(QStringLiteral("start;"))
                < client.texts.indexOf(QStringLiteral("ready;")));
        QCOMPARE(rig.server.clientCount(), 1);
    }

    void aRadioThatIsNotOpenSaysStop()
    {
        Rig rig;
        rig.radio.state.running = false;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        QVERIFY(client.texts.contains(QStringLiteral("stop;")));
        QVERIFY(!client.texts.contains(QStringLiteral("start;")));

        // Quando la radio parte lo sanno tutti, senza che nessuno chieda.
        rig.radio.state.running = true;
        QVERIFY(client.waitForText(QStringLiteral("start;")));
    }

    void tuningIsAppliedAndEchoedToEveryone()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient first;
        WsClient second;
        QVERIFY(first.open(rig.port));
        QVERIFY(second.open(rig.port));
        QVERIFY(first.waitForText(QStringLiteral("ready;")));
        QVERIFY(second.waitForText(QStringLiteral("ready;")));
        first.texts.clear();
        second.texts.clear();

        first.sendText("vfo:0,0,7074000;");
        QVERIFY(first.waitForText(QStringLiteral("vfo:0,0,7074000;")));
        QCOMPARE(rig.radio.state.vfoHz, qint64(7'074'000));
        QVERIFY(second.waitForText(QStringLiteral("vfo:0,0,7074000;")));
        QVERIFY(first.waitForText(QStringLiteral("if:0,0,-7026000;")));
        // Una volta sola: l'annuncio a tutti vale anche per chi ha chiesto.
        QCOMPARE(first.texts.count(QStringLiteral("vfo:0,0,7074000;")), 1);
    }

    void askingForWhatIsAlreadyThereStillGetsAnAnswer()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        client.texts.clear();

        // Stessa frequenza di prima: niente è cambiato, ma chi chiede aspetta
        // l'eco per smettere di aspettare.
        client.sendText("vfo:0,0,14074000;");
        QVERIFY(client.waitForText(QStringLiteral("vfo:0,0,14074000;")));
        client.sendText("vfo:0,0;");
        QVERIFY(waitFor([&] {
            client.pump();
            return client.texts.count(QStringLiteral("vfo:0,0,14074000;")) == 2;
        }));
        client.sendText("split_enable:0,false;");
        QVERIFY(client.waitForText(QStringLiteral("split_enable:0,false;")));
    }

    void modeAndFilterAndCentre()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));

        client.sendText("modulation:0,digu;");
        QVERIFY(client.waitForText(QStringLiteral("modulation:0,DIGU;")));
        QCOMPARE(rig.radio.state.mode, DemodMode::DigU);

        client.sendText("rx_filter_band:0,100,3100;");
        QVERIFY(client.waitForText(QStringLiteral("rx_filter_band:0,100,3100;")));
        QCOMPARE(rig.radio.state.filterHighHz, 3100);

        client.sendText("dds:0,14200000;");
        QVERIFY(client.waitForText(QStringLiteral("dds:0,14200000;")));
        QCOMPARE(rig.radio.state.ddsHz, qint64(14'200'000));

        client.sendText("if:0,0,1500;");
        QVERIFY(client.waitForText(QStringLiteral("vfo:0,0,14201500;")));

        // Due comandi nello stesso messaggio, e un modo che non esiste. Il
        // secondo resta senza risposta: rispondergli «LSB» farebbe ripartire
        // la richiesta in chi insiste finché non ottiene il modo che vuole.
        client.texts.clear();
        client.sendText("modulation:0,lsb;modulation:0,klingon;vfo:0,0;");
        QVERIFY(client.waitForText(QStringLiteral("vfo:0,0,14201500;")));
        QCOMPARE(client.texts.count(QStringLiteral("modulation:0,LSB;")), 1);
        QCOMPARE(rig.radio.state.mode, DemodMode::Lsb);
    }

    void aReceiverDoesNotTransmit()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        client.texts.clear();

        client.sendText("trx:0,true;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,false;")));
        QVERIFY(!rig.radio.state.transmitting);
    }

    void aTransceiverDoesButNotWithAudioItCannotTake()
    {
        Rig rig;
        rig.radio.state.canTransmit = true;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        QVERIFY(client.texts.contains(QStringLiteral("receive_only:false;")));
        client.texts.clear();

        // Con l'audio via TCI no: finché non lo sappiamo prendere, in aria
        // andrebbe il microfono.
        client.sendText("trx:0,true,tci;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,false;")));
        QVERIFY(!rig.radio.state.transmitting);
        QCOMPARE(rig.radio.pttRequests, 0);

        client.sendText("trx:0,true;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,true;")));
        QVERIFY(rig.radio.state.transmitting);

        client.texts.clear();
        client.sendText("trx:0,false;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,false;")));
        QVERIFY(!rig.radio.state.transmitting);

        client.sendText("drive:0,35;");
        QVERIFY(client.waitForText(QStringLiteral("drive:0,35;")));
        QCOMPARE(rig.radio.state.drivePercent, 35);
    }

    void aClientThatVanishesWhileTransmittingIsUnkeyed()
    {
        Rig rig;
        rig.radio.state.canTransmit = true;
        QVERIFY(rig.start());
        WsClient witness;
        QVERIFY(witness.open(rig.port));
        QVERIFY(witness.waitForText(QStringLiteral("ready;")));
        {
            WsClient client;
            QVERIFY(client.open(rig.port));
            QVERIFY(client.waitForText(QStringLiteral("ready;")));
            client.sendText("trx:0,true;");
            QVERIFY(client.waitForText(QStringLiteral("trx:0,true;")));
            QVERIFY(rig.radio.state.transmitting);
            witness.texts.clear();
            client.socket.abort();
        }
        // Nessun `trx:0,false` è mai arrivato: la radio torna giù lo stesso,
        // e chi è rimasto collegato lo viene a sapere.
        QVERIFY(waitFor([&] { return !rig.radio.state.transmitting; }));
        QVERIFY(witness.waitForText(QStringLiteral("trx:0,false;")));

        // Chi se ne va senza aver trasmesso non tocca la trasmissione altrui.
        rig.radio.state.transmitting = true;
        {
            WsClient bystander;
            QVERIFY(bystander.open(rig.port));
            QVERIFY(bystander.waitForText(QStringLiteral("ready;")));
            bystander.socket.abort();
        }
        QVERIFY(waitFor([&] { return rig.server.clientCount() == 1; }));
        QVERIFY(rig.radio.state.transmitting);
    }

    void whatChangesOnTheRadioIsAnnounced()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));

        // Qualcuno gira la manopola nel programma: il client lo deve sapere
        // senza averlo chiesto.
        rig.radio.state.vfoHz = 3'573'000;
        rig.radio.state.mode = DemodMode::DigU;
        QVERIFY(client.waitForText(QStringLiteral("vfo:0,0,3573000;")));
        QVERIFY(client.waitForText(QStringLiteral("modulation:0,DIGU;")));
    }

    void audioArrivesInBlocksOfTheAskedSize()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));

        // Senza `audio_start` non parte niente.
        std::vector<float> stereo(2 * 1024);
        for (std::size_t i = 0; i < stereo.size(); ++i)
            stereo[i] = static_cast<float>(i % 200) / 400.0f - 0.25f;
        rig.server.feedMix(stereo.data(), stereo.size() / 2);
        QTest::qWait(60);
        client.pump();
        QVERIFY(client.binaries.isEmpty());

        client.sendText("audio_samplerate:48000;");
        client.sendText("audio_stream_sample_type:float32;");
        client.sendText("audio_stream_channels:2;");
        client.sendText("audio_stream_samples:512;");
        client.sendText("audio_start:0;");
        QVERIFY(client.waitForText(QStringLiteral("audio_stream_samples:512;")));
        QVERIFY(client.waitForText(QStringLiteral("audio_start:0;")));

        rig.server.feedMix(stereo.data(), stereo.size() / 2);
        QVERIFY(waitFor([&] { client.pump(); return client.binaries.size() >= 2; }));
        QCOMPARE(client.binaries.size(), 2);

        const QByteArray &frame = client.binaries.first();
        QCOMPARE(frame.size(), 64 + 512 * 2 * 4);
        QCOMPARE(headerField(frame, 1), 48000u);
        QCOMPARE(headerField(frame, 2), 3u);
        QCOMPARE(headerField(frame, 5), 1024u);
        QCOMPARE(headerField(frame, 6), 1u);
        QCOMPARE(headerField(frame, 7), 2u);
        std::vector<float> back(1024);
        std::memcpy(back.data(), frame.constData() + 64, back.size() * sizeof(float));
        for (std::size_t i = 0; i < back.size(); ++i)
            QCOMPARE(back[i], stereo[i]);
        // Il secondo blocco continua dove finisce il primo: nessun buco.
        float next = 0.0f;
        std::memcpy(&next, client.binaries.at(1).constData() + 64, sizeof(next));
        QCOMPARE(next, stereo[1024]);

        client.binaries.clear();
        client.sendText("audio_stop:0;");
        QVERIFY(client.waitForText(QStringLiteral("audio_stop:0;")));
        rig.server.feedMix(stereo.data(), stereo.size() / 2);
        QTest::qWait(60);
        client.pump();
        QVERIFY(client.binaries.isEmpty());
    }

    void monoIsTheAverageOfTheTwo()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        client.sendText("audio_stream_channels:1;audio_stream_samples:256;audio_start:0;");
        QVERIFY(client.waitForText(QStringLiteral("audio_start:0;")));

        std::vector<float> stereo(2 * 256);
        for (std::size_t i = 0; i < 256; ++i) {
            stereo[2 * i] = 0.5f;
            stereo[2 * i + 1] = -0.25f;
        }
        rig.server.feedMix(stereo.data(), 256);
        QVERIFY(waitFor([&] { client.pump(); return !client.binaries.isEmpty(); }));
        const QByteArray &frame = client.binaries.first();
        QCOMPARE(frame.size(), 64 + 256 * 4);
        QCOMPARE(headerField(frame, 5), 256u);
        QCOMPARE(headerField(frame, 7), 1u);
        float value = 0.0f;
        std::memcpy(&value, frame.constData() + 64, sizeof(value));
        QCOMPARE(value, 0.125f);
    }

    void theSignalReadingComesWhenAsked()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));

        client.sendText("rx_smeter:0,0;");
        QVERIFY(client.waitForText(QStringLiteral("rx_smeter:0,0,-97;")));
        QVERIFY(!client.texts.contains(QStringLiteral("rx_channel_sensors:0,0,-97.4;")));
        client.sendText("rx_sensors_enable:true,100;");
        QVERIFY(client.waitForText(QStringLiteral("rx_channel_sensors:0,0,-97.4;")));
    }

    void pingsFragmentsAndWhatIsNotTciAreHandled()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        client.texts.clear();

        client.sendFrame(0x89, "eccomi");
        QVERIFY(waitFor([&] { client.pump(); return client.pongs == 1; }));

        // Un comando spezzato in due frame: testo senza FIN, poi il seguito.
        client.sendFrame(0x01, "vfo:0,0,");
        client.sendFrame(0x80, "21074000;");
        QVERIFY(client.waitForText(QStringLiteral("vfo:0,0,21074000;")));

        // Comandi senza corrispettivo: nessuna risposta inventata, e il
        // server resta in piedi.
        client.sendText("spot:IU8LMC,ft8,14074000,16711680,ciao;");
        client.sendText("iq_start:0;");
        QVERIFY(client.waitForText(QStringLiteral("iq_stop:0;")));

        // Chi bussa senza essere un WebSocket viene mandato via, e gli altri
        // non se ne accorgono.
        QTcpSocket stranger;
        stranger.connectToHost(QHostAddress::LocalHost, rig.port);
        QVERIFY(stranger.waitForConnected(3000));
        stranger.write("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(waitFor([&] {
            QCoreApplication::processEvents();
            return stranger.state() == QAbstractSocket::UnconnectedState;
        }));
        QVERIFY(stranger.readAll().startsWith("HTTP/1.1 400"));
        QVERIFY(waitFor([&] { return rig.server.clientCount() == 1; }));
    }

    void digitalAudioOwnershipAndTimeout()
    {
        Rig rig;
        QVERIFY(rig.start());
        rig.radio.state.canTransmit = true;
        WsClient client, other;
        QVERIFY(client.open(rig.port));
        QVERIFY(other.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        client.sendText("audio_start:0;trx:0,true,tci;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,true;")));
        QVERIFY(waitFor([&] { client.pump(); return !client.binaries.isEmpty(); }));
        const auto request = client.binaries.first();
        QCOMPARE(request.size(), 64);
        QCOMPARE(qFromLittleEndian<quint32>(request.constData() + 24), 3u);
        QCOMPARE(qFromLittleEndian<quint32>(request.constData() + 20), 1920u);
        const float samples[] = {0.25f, 0.75f, -0.5f, -0.25f};
        for (auto format : {tci::SampleType::Float32, tci::SampleType::Int16,
                            tci::SampleType::Int24, tci::SampleType::Int32}) {
            const auto frame = tci::streamFrame(0, 48000, format, tci::StreamType::TxAudio,
                                                2, samples, 4);
            other.sendFrame(0x82, frame);
            other.sendText("trx:0,false;vfo:0,0,7100000;");
            QVERIFY(other.waitForText(QStringLiteral("vfo:0,0,7100000;")));
            QVERIFY(rig.radio.state.transmitting);
            client.sendFrame(0x82, frame.chopped(1));
            client.sendFrame(0x82, frame);
            QVERIFY(waitFor([&] { return rig.radio.tx->available() >= 2; }));
            QCOMPARE(rig.radio.tx->available(), std::size_t(2));
            float out[2];
            rig.radio.tx->read(out, 2);
            QVERIFY(std::abs(out[0] - 0.5f) < 0.0001f);
            QVERIFY(std::abs(out[1] + 0.375f) < 0.0001f);
        }
        QVERIFY(waitFor([&] { return !rig.radio.state.transmitting; }, 1600));
        client.texts.clear();
        client.sendText("trx:0,true,tci;");
        QVERIFY(client.waitForText(QStringLiteral("trx:0,true;")));
        client.sendText("audio_stop:0;");
        QVERIFY(waitFor([&] { return !rig.radio.state.transmitting; }));
    }

    void browserCannotControlRadio()
    {
        Rig rig;
        QVERIFY(rig.start());
        QTcpSocket browser;
        browser.connectToHost(QHostAddress::LocalHost, rig.port);
        QVERIFY(browser.waitForConnected(3000));
        browser.write("GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                      "Connection: Upgrade\r\nOrigin: https://example.org\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                      "Sec-WebSocket-Version: 13\r\n\r\n");
        QTRY_VERIFY(browser.bytesAvailable() > 0);
        QVERIFY(browser.readAll().startsWith("HTTP/1.1 403"));
        QCOMPARE(rig.server.clientCount(), 0);
    }

    void stoppingClosesEveryone()
    {
        Rig rig;
        QVERIFY(rig.start());
        WsClient client;
        QVERIFY(client.open(rig.port));
        QVERIFY(client.waitForText(QStringLiteral("ready;")));
        rig.server.stop();
        QVERIFY(!rig.server.isRunning());
        QVERIFY(waitFor([&] {
            QCoreApplication::processEvents();
            return client.socket.state() == QAbstractSocket::UnconnectedState;
        }));
        QCOMPARE(rig.server.clientCount(), 0);
    }
};

QTEST_GUILESS_MAIN(TstTciServer)
#include "tst_tci_server.moc"
