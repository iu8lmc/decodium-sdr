// SPDX-License-Identifier: GPL-3.0-or-later
// Il backend FlexRadio contro una radio finta.
//
// La radio finta viene da Decodium 4.0 (tests/test_flex_radio.cpp al commit
// a28f0551, GPL-3.0, stesso autore), dove riproduce quello che ha fatto una
// FLEX-8600 vera: risposte con gli identificativi esadecimali senza "0x", lo
// stato dei flussi che arriva prima della risposta, una stazione GUI
// (SmartSDR) a cui legarsi. Qui risponde anche ai comandi del DAX IQ e manda
// pacchetti IQ, che sono la parte di DECODIUM SDR.
//
// Quello che queste prove dicono: che il backend parla alla radio come
// Decodium 4.0 le ha parlato con successo, e che la sequenza del DAX IQ è
// quella scritta in FlexProtocol.h. Quello che non possono dire: che una radio
// vera accetti quella sequenza. Quello lo dice solo il ferro.

#include "FlexFakeRadio.h"
#include "hal/backends/flex/FlexBackend.h"
#include "hal/backends/flex/FlexVita.h"

#include <QElapsedTimer>
#include <QMutex>
#include <QNetworkDatagram>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>
#include <QUdpSocket>
#include <QtEndian>
#include <QtTest>

#include <cmath>
#include <cstring>

using namespace dsdr;
using namespace dsdr::hal;
using namespace dsdr::hal::flex;
using dsdr::test::FakeFlex;

namespace {

constexpr double kPi = 3.14159265358979323846;

// Ampiezza di un tono alla frequenza data (Goertzel), su segnale reale.
double toneAmplitude(const std::vector<float> &x, double freq, double rate, size_t skip = 0)
{
    if (x.size() <= skip + 16)
        return 0.0;
    const double w = 2.0 * kPi * freq / rate;
    const double c = 2.0 * std::cos(w);
    double s1 = 0.0, s2 = 0.0;
    const size_t n = x.size() - skip;
    for (size_t i = skip; i < x.size(); ++i) {
        const double s0 = x[i] + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - c * s1 * s2;
    return 2.0 * std::sqrt(std::max(0.0, power)) / static_cast<double>(n);
}

// La radio finta nel suo thread: la radio vera risponde mentre il backend
// aspetta bloccato (all'uscita), e nello stesso thread del test non potrebbe.
class FakeFlexHost
{
public:
    QThread thread;
    FakeFlex *radio{new FakeFlex};
    quint16 port{0};
    quint16 dataPort{0};

    bool start(bool guiStation = true, bool rejectDaxIqForm = false, bool sliceIsTx = true,
               bool panBringsSlice = true)
    {
        radio->panBringsSlice = panBringsSlice;
        radio->guiStation = guiStation;
        radio->rejectDaxIqForm = rejectDaxIqForm;
        radio->sliceIsTx = sliceIsTx;
        radio->moveToThread(&thread);
        thread.start();
        bool ok = false;
        QMetaObject::invokeMethod(radio, [this, &ok] {
            ok = radio->start();
            port = radio->server.serverPort();
            dataPort = radio->data.localPort();
        }, Qt::BlockingQueuedConnection);
        return ok;
    }

    ~FakeFlexHost()
    {
        QMetaObject::invokeMethod(radio, [this] { delete radio; }, Qt::BlockingQueuedConnection);
        thread.quit();
        thread.wait();
    }

    QStringList commands()
    {
        QMutexLocker lock(&radio->mutex);
        return radio->commands;
    }
    QList<QByteArray> txPackets()
    {
        QMutexLocker lock(&radio->mutex);
        return radio->txPackets;
    }
    void say(const QString &line)
    {
        QMetaObject::invokeMethod(radio, [this, line] { radio->send(line); });
    }
    void sendIq(int packets)
    {
        QMetaObject::invokeMethod(radio, [this, packets] { radio->sendIq(packets); });
    }

    DeviceDescriptor device() const
    {
        DeviceDescriptor d;
        d.backendId = QStringLiteral("flex");
        d.deviceId = QStringLiteral("fake");
        d.displayName = QStringLiteral("FLEX finta");
        d.transport = QStringLiteral("tcp");
        d.address = QStringLiteral("127.0.0.1:%1").arg(port);
        return d;
    }
};

bool hasCommand(const QStringList &commands, const QString &prefix)
{
    for (const QString &c : commands)
        if (c.startsWith(prefix))
            return true;
    return false;
}

int indexOfCommand(const QStringList &commands, const QString &prefix)
{
    for (int i = 0; i < commands.size(); ++i)
        if (commands.at(i).startsWith(prefix))
            return i;
    return -1;
}

// Il motore TX finto: scrive un tono a 48 kHz nel ring di trasmissione, al
// ritmo del tempo vero.
class ToneFeeder
{
public:
    explicit ToneFeeder(SampleRing *ring, double freq = 1000.0, double amplitude = 0.5)
        : m_ring(ring), m_freq(freq), m_amplitude(amplitude)
    {
        m_timer.setInterval(5);
        QObject::connect(&m_timer, &QTimer::timeout, [this] { feed(); });
        m_clock.start();
        m_timer.start();
    }
    void stop() { m_timer.stop(); }

private:
    void feed()
    {
        const qint64 due = m_clock.elapsed() * 48;   // campioni a 48 kHz
        std::vector<float> block;
        while (m_written < due) {
            block.push_back(static_cast<float>(m_amplitude
                * std::sin(2.0 * kPi * m_freq * static_cast<double>(m_written) / 48000.0)));
            ++m_written;
        }
        if (!block.empty())
            m_ring->write(block.data(), block.size());
    }

    SampleRing *m_ring;
    double m_freq;
    double m_amplitude;
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_written{0};
};

std::vector<float> monoFromTxPackets(const QList<QByteArray> &packets)
{
    std::vector<float> mono;
    for (const QByteArray &p : packets) {
        VitaPacket packet;
        if (!parseVitaPacket(p, packet))
            continue;
        for (int i = 0; i < packet.payloadBytes / 8; ++i) {
            float v;
            const quint32 bits = qFromBigEndian<quint32>(packet.payload + i * 8);
            std::memcpy(&v, &bits, sizeof v);
            mono.push_back(v);
        }
    }
    return mono;
}

} // namespace

class TestFlexBackend : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("DecodiumSdrTest"));
        QCoreApplication::setApplicationName(QStringLiteral("tst_flex_backend"));
    }

    void bindsToSmartSdrAndOpensDaxIq()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        QSignalSpy frames(&backend, &IRadioBackend::iqFrameReady);
        backend.open(fake.device());
        // Aperto da subito, come gli altri backend di rete: il core lo chiede
        // appena `open()` ritorna, e la stretta di mano finisce dopo.
        QVERIFY(backend.isOpen());

        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        const QStringList commands = fake.commands();
        // Legato alla stazione GUI: non prende un posto MultiFlex.
        QVERIFY(commands.contains(QStringLiteral("client program DecodiumSDR")));
        QVERIFY(commands.contains(QStringLiteral("client bind client_id=AAAA-BBBB")));
        QVERIFY(!hasCommand(commands, QStringLiteral("client gui")));
        QVERIFY(commands.contains(QStringLiteral("sub pan all")));
        // La sequenza del DAX IQ, nell'ordine.
        const int udp = indexOfCommand(commands, QStringLiteral("client udpport "));
        const int bind = commands.indexOf(QStringLiteral("display pan set 0x40000000 daxiq_channel=1"));
        const int create = commands.indexOf(QStringLiteral("stream create type=dax_iq daxiq_channel=1"));
        // L'identificativo della risposta era "20000000", senza "0x": è esadecimale.
        const int rate = commands.indexOf(QStringLiteral("stream set 0x20000000 daxiq_rate=192000"));
        QVERIFY(udp >= 0);
        QVERIFY(bind > udp);
        QVERIFY(create > bind);
        QVERIFY(rate > create);
        QVERIFY(commands.contains(QStringLiteral("stream create type=dax_tx")));
        // Finché non si trasmette, la sorgente di trasmissione della radio
        // resta quella che l'operatore ha scelto.
        QVERIFY(!commands.contains(QStringLiteral("transmit set dax=1")));
        QVERIFY(!hasCommand(commands, QStringLiteral("stream set 0x84000000 tx=1")));

        fake.sendIq(10);
        QTRY_VERIFY_WITH_TIMEOUT(frames.count() >= 10, 3000);
        SampleRing *ring = backend.iqStream();
        QVERIFY(ring->available() >= 10 * 256 * 2);
        float iq[2] = {0.0f, 0.0f};
        QCOMPARE(ring->read(iq, 2), std::size_t(2));
        QCOMPARE(iq[0], 0.5f);
        QCOMPARE(iq[1], -0.25f);
        backend.close();
    }

    void theOldFormIsTriedWhenTheRadioRefuses()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start(true, true));
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        const QStringList commands = fake.commands();
        QVERIFY(hasCommand(commands, QStringLiteral("stream create daxiq=1 ip=127.0.0.1 port=")));
        QVERIFY(commands.contains(QStringLiteral(
            "dax iq s 1 pan=0x40000000 daxiq_rate=192000 client_handle=0x1234abcd")));
        QCOMPARE(backend.nativeCommand(QStringLiteral("flex.status"), {})
                     .toMap().value(QStringLiteral("formaPrecedente")).toBool(), true);
        backend.close();
    }

    void silenceAfterTheSequenceIsReported()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        QSignalSpy errors(&backend, &IRadioBackend::errorOccurred);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty(), 5000);
        const auto error = errors.last().first().value<BackendError>();
        QVERIFY(error.message.contains(QStringLiteral("firewall")));
        backend.close();
    }

    void pttSendsTheVoiceToPort4991AtTheRadioPace()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start(true, false, false));
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.status"), {})
                                     .toMap().value(QStringLiteral("flussoTx")).toString()
                                     == QStringLiteral("0x84000000"), 3000);

        ToneFeeder feeder(backend.txStream());
        QSignalSpy ptt(&backend, &IRadioBackend::pttChanged);
        backend.setPtt(true);
        QVERIFY(backend.ptt());
        QCOMPARE(ptt.count(), 1);
        QTest::qWait(1000);
        backend.setPtt(false);
        feeder.stop();
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("xmit 0")), 3000);

        const QStringList commands = fake.commands();
        // La slice in uso non trasmetteva: gliela si dà, prima del PTT.
        const int sliceTx = commands.indexOf(QStringLiteral("slice set 0 tx=1"));
        const int dax = commands.indexOf(QStringLiteral("transmit set dax=1"));
        const int claim = commands.indexOf(QStringLiteral("stream set 0x84000000 tx=1"));
        const int xmit = commands.indexOf(QStringLiteral("xmit 1"));
        QVERIFY(sliceTx >= 0 && dax >= 0 && claim >= 0 && xmit >= 0);
        QVERIFY(xmit > sliceTx && xmit > dax && xmit > claim);
        QVERIFY(commands.indexOf(QStringLiteral("xmit 0")) > xmit);

        // Un secondo di voce: 187,5 pacchetti da 128 campioni a 24 kHz.
        const QList<QByteArray> packets = fake.txPackets();
        QVERIFY2(packets.size() >= 150 && packets.size() <= 230,
                 qPrintable(QStringLiteral("%1 pacchetti").arg(packets.size())));
        VitaPacket first;
        QVERIFY(parseVitaPacket(packets.first(), first));
        QCOMPARE(first.streamId, FakeFlex::kTxStream);
        QCOMPARE(int(first.classId.flexClass()), int(FlexClass::DaxAudio));
        QCOMPARE(int(first.type), int(VitaPacketType::IfDataWithStream));
        QCOMPARE(first.payloadBytes, 128 * 8);

        // Il tono passa, al livello del guadagno DAX TX (metà, di partenza).
        // Si misura sulla finestra di 0,1 s migliore, non sulla media: su un
        // runner lento (macOS in CI) il timer che fa da motore resta indietro,
        // la radio riceve giustamente silenzio in quei tratti, e la media
        // scendeva sotto la soglia senza dire niente del guadagno.
        const std::vector<float> mono = monoFromTxPackets(packets);
        constexpr size_t kWindow = 2400;
        double tone = 0.0;
        for (size_t start = 0; start + kWindow <= mono.size(); start += kWindow / 2) {
            const std::vector<float> window(mono.begin() + static_cast<std::ptrdiff_t>(start),
                                            mono.begin() + static_cast<std::ptrdiff_t>(start + kWindow));
            tone = std::max(tone, toneAmplitude(window, 1000.0, 24000.0));
        }
        QVERIFY2(tone > 0.2 && tone < 0.3, qPrintable(QString::number(tone)));
        backend.close();
    }

    void theGuardReleasesAPttWithoutVoice()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.setPttGuardTimes(500);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.status"), {})
                                     .toMap().value(QStringLiteral("flussoTx")).toString()
                                     == QStringLiteral("0x84000000"), 3000);
        QSignalSpy ptt(&backend, &IRadioBackend::pttChanged);
        backend.setPtt(true);
        QVERIFY(backend.ptt());
        // Nessuna voce dal motore: la guardia rilascia.
        QTRY_VERIFY_WITH_TIMEOUT(!backend.ptt(), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("xmit 0")), 3000);
        QCOMPARE(ptt.count(), 2);
        backend.close();
    }

    void theRadioUnkeyingItselfReleasesOurPtt()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.status"), {})
                                     .toMap().value(QStringLiteral("flussoTx")).toString()
                                     == QStringLiteral("0x84000000"), 3000);
        ToneFeeder feeder(backend.txStream());
        backend.setPtt(true);
        QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.status"), {})
                                     .toMap().value(QStringLiteral("radioInTrasmissione")).toBool(), 3000);
        fake.say(QStringLiteral("S0|interlock state=READY reason=TIMEOUT"));
        QTRY_VERIFY_WITH_TIMEOUT(!backend.ptt(), 3000);
        feeder.stop();
        backend.close();
    }

    void closingGivesTheRadioBack()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        {
            FlexBackend backend;
            backend.setRadioDataPort(fake.dataPort);
            backend.open(fake.device());
            QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
            QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.status"), {})
                                         .toMap().value(QStringLiteral("flussoTx")).toString()
                                         == QStringLiteral("0x84000000"), 3000);
            ToneFeeder feeder(backend.txStream());
            backend.setPtt(true);
            QTest::qWait(200);
            backend.setPtt(false);
            feeder.stop();
            QTest::qWait(300);
            backend.close();
            QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("stream remove 0x84000000")), 3000);
        }
        const QStringList commands = fake.commands();
        // La sorgente di trasmissione torna quella di prima (dax=0), il
        // panadapter di SmartSDR ritrova il suo canale DAX IQ (0), i flussi
        // nostri spariscono.
        QVERIFY(commands.contains(QStringLiteral("transmit set dax=0")));
        QVERIFY(commands.contains(QStringLiteral("display pan set 0x40000000 daxiq_channel=0")));
        QVERIFY(commands.contains(QStringLiteral("stream remove 0x20000000")));
        QVERIFY(commands.contains(QStringLiteral("stream remove 0x84000000")));
    }

    void theTxFrequencyTunesTheSliceWithAutopan()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        backend.setTxFrequency(7'074'000);
        // Senza autopan la slice esce dal panadapter e la radio smette di dire
        // la frequenza (prova su una FLEX-8600, cambio da 20 a 80 m).
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("slice tune 0 7.074000 autopan=1")), 3000);
        backend.close();
    }

    void theCenterFollowsThePanadapter()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        QSignalSpy center(&backend, &IRadioBackend::centerFrequencyChanged);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        // Il panadapter è di SmartSDR: lo spettro parte dal suo centro, senza
        // spostarglielo.
        QCOMPARE(backend.centerFrequency(), qint64(14'100'000));
        QVERIFY(!hasCommand(fake.commands(), QStringLiteral("display pan set 0x40000000 center=")));
        // Spostato da SmartSDR: lo spettro segue.
        fake.say(QStringLiteral("S0|display pan 0x40000000 center=14.250000"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.centerFrequency(), qint64(14'250'000), 3000);
        QVERIFY(!center.isEmpty());
        // Chiesto da noi: il comando è in megahertz.
        backend.setCenterFrequency(7'100'000);
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(
                                     QStringLiteral("display pan set 0x40000000 center=7.100000")), 3000);
        backend.close();
    }

    void theControlsPanelSpeaksToTheRadio()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start());
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        QTRY_VERIFY_WITH_TIMEOUT(backend.state() == BackendState::Streaming, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.nativeCommand(QStringLiteral("flex.controls"), {})
                                     .toMap().value(QStringLiteral("available")).toBool(), 3000);
        QVERIFY(backend.nativeCommand(QStringLiteral("flex.controls.setSliceOption"),
                                      {{QStringLiteral("key"), QStringLiteral("nb")},
                                       {QStringLiteral("value"), true}}).toBool());
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("slice set 0 nb=1")), 3000);
        // Un nome che non è in lista non parte.
        QVERIFY(!backend.nativeCommand(QStringLiteral("flex.controls.setSliceOption"),
                                       {{QStringLiteral("key"), QStringLiteral("rm -rf")},
                                        {QStringLiteral("value"), 1}}).toBool());
        backend.close();
    }

    void aFreeRadioIsTakenAsGuiStation()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start(false));
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());
        // Nessuna stazione GUI in due secondi: ci si registra da GUI.
        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(), QStringLiteral("client gui ")), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(fake.commands().contains(QStringLiteral("client station DecodiumSDR")), 3000);
        backend.close();
    }

    // Senza SmartSDR la radio è vuota: né panadapter né slice. Il ricevitore
    // ce lo si apre da soli, e i campioni devono arrivare.
    void aloneOnAnEmptyRadioItOpensItsOwnReceiver()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start(false));
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        QSignalSpy frames(&backend, &IRadioBackend::iqFrameReady);
        backend.open(fake.device());

        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(), QStringLiteral("display panafall create")), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(),
                                            QStringLiteral("stream create type=dax_iq daxiq_channel=1")), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(), QStringLiteral("stream set 0x20000000 daxiq_rate=")),
                                 3000);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), BackendState::Streaming, 3000);
        // La slice è arrivata con il panadapter: non se ne chiede un'altra.
        QTest::qWait(1500);
        QVERIFY(!hasCommand(fake.commands(), QStringLiteral("slice create")));
        QCOMPARE(backend.nativeCommand(QStringLiteral("flex.status"), {}).toMap()
                     .value(QStringLiteral("role")).toString(),
                 QStringLiteral("gui"));

        fake.sendIq(10);
        QTRY_VERIFY_WITH_TIMEOUT(frames.count() >= 10, 3000);
        float iq[2] = {0.0f, 0.0f};
        QCOMPARE(backend.iqStream()->read(iq, 2), std::size_t(2));
        QCOMPARE(iq[0], 0.5f);
        QCOMPARE(iq[1], -0.25f);
        backend.close();
    }

    // Se il panadapter nuovo arriva senza slice, la slice si chiede su quel
    // panadapter e con la frequenza: `slice create` da solo non basta.
    void aloneAPanWithoutASliceGetsOne()
    {
        FakeFlexHost fake;
        QVERIFY(fake.start(false, false, true, false));
        FlexBackend backend;
        backend.setRadioDataPort(fake.dataPort);
        backend.open(fake.device());

        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(), QStringLiteral("display panafall create")), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(hasCommand(fake.commands(),
                                            QStringLiteral("slice create pan=0x40000000 freq=")), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), BackendState::Streaming, 3000);
        backend.close();
    }

    void aDeclaredAddressBecomesADevice()
    {
        // Una radio che gli annunci non raggiungono (VPN, rete instradata):
        // l'indirizzo dichiarato diventa un device da scegliere. E la ricerca
        // in rete si spegne, come fa la conformance suite.
        qputenv("DSDR_FLEX_NO_DISCOVERY", "1");
        qputenv("DSDR_FLEX_ADDRESS", "10.8.0.20:4992");
        FlexBackend backend;
        QSignalSpy found(&backend, &IRadioBackend::deviceFound);
        QSignalSpy finished(&backend, &IRadioBackend::discoveryFinished);
        backend.startDiscovery();
        // Mai dentro la chiamata: il core non deve dipendere dai tempi di un
        // backend.
        QCOMPARE(found.count(), 0);
        QCOMPARE(finished.count(), 0);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 1000);
        QCOMPARE(found.count(), 1);
        const auto device = found.first().first().value<DeviceDescriptor>();
        QCOMPARE(device.backendId, QStringLiteral("flex"));
        QCOMPARE(device.address, QStringLiteral("10.8.0.20:4992"));
        QVERIFY(device.isValid());
        qunsetenv("DSDR_FLEX_NO_DISCOVERY");
        qunsetenv("DSDR_FLEX_ADDRESS");
    }

    void aRadioThatDoesNotAnswerIsAnError()
    {
        // Una porta su cui non ascolta nessuno.
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
        const quint16 port = probe.serverPort();
        probe.close();

        FlexBackend backend;
        QSignalSpy errors(&backend, &IRadioBackend::errorOccurred);
        DeviceDescriptor d;
        d.backendId = QStringLiteral("flex");
        d.deviceId = QStringLiteral("nessuna");
        d.address = QStringLiteral("127.0.0.1:%1").arg(port);
        backend.open(d);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), BackendState::Error, 5000);
        QVERIFY(!errors.isEmpty());
        QVERIFY(errors.last().first().value<BackendError>().fatal);
        QVERIFY(!backend.isOpen());
    }
};

QTEST_GUILESS_MAIN(TestFlexBackend)
#include "tst_flex_backend.moc"
