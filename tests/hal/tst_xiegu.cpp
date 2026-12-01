// SPDX-License-Identifier: GPL-3.0-or-later
// Il backend Xiegu G7250 contro un G7250 finto: la rete da un lato
// (XieguFakeRadio.h), il CI-V dall'altro (un driver CAT finto al posto della
// seriale). Nessuna di queste prove dice che una radio vera si comporti così:
// dicono che il backend fa quello che il protocollo documentato chiede.
#include "XieguFakeRadio.h"

#include "hal/backends/audiorig/ICatDriver.h"
#include "hal/backends/xiegu/XieguBackend.h"
#include "hal/backends/xiegu/XieguLan.h"

#include <QCoreApplication>
#include <QMutex>
#include <QMutexLocker>
#include <QSignalSpy>
#include <QtTest>

#include <cmath>
#include <complex>
#include <memory>
#include <vector>

using namespace dsdr;
using namespace dsdr::hal;
using namespace dsdr::hal::xiegu;
using dsdr::test::FakeG7250;

namespace {

/// Lo stato di una radio CI-V finta, condiviso fra la prova e il thread CAT.
struct FakeCat
{
    QMutex mutex;
    qint64 frequencyHz = 14'074'000;
    DemodMode mode = DemodMode::Usb;
    bool transmitting = false;
    bool reportPtt = true;      ///< la radio risponde alla lettura del PTT
    bool followPtt = true;      ///< il PTT chiesto diventa quello letto
    bool silent = false;        ///< la radio smette di rispondere
    QList<qint64> setFrequencies;
    QList<bool> setPtts;
    QList<DemodMode> setModes;

    QList<bool> ptts()
    {
        QMutexLocker lock(&mutex);
        return setPtts;
    }
    QList<qint64> frequencies()
    {
        QMutexLocker lock(&mutex);
        return setFrequencies;
    }
};

class FakeCatDriver final : public audiorig::ICatDriver
{
public:
    explicit FakeCatDriver(std::shared_ptr<FakeCat> radio) : m_radio(std::move(radio)) {}

    QString driverId() const override { return QStringLiteral("civ"); }
    bool open(const QString &, const audiorig::CatSerialConfig &) override
    {
        m_open = true;
        return true;
    }
    void close() override { m_open = false; }
    bool isOpen() const override { return m_open; }
    QString radioModel() const override { return QStringLiteral("Xiegu G7250"); }

    bool poll(audiorig::CatState &state) override
    {
        QMutexLocker lock(&m_radio->mutex);
        if (m_radio->silent)
            return false;
        state.frequencyHz = m_radio->frequencyHz;
        state.mode = m_radio->mode;
        state.pttKnown = m_radio->reportPtt;
        state.transmitting = m_radio->transmitting;
        state.sMeterRaw = 120;
        return true;
    }
    bool setFrequency(qint64 hz) override
    {
        QMutexLocker lock(&m_radio->mutex);
        m_radio->setFrequencies.append(hz);
        m_radio->frequencyHz = hz;
        return true;
    }
    bool setMode(DemodMode mode) override
    {
        QMutexLocker lock(&m_radio->mutex);
        m_radio->setModes.append(mode);
        m_radio->mode = mode;
        return true;
    }
    bool setPtt(bool transmit) override
    {
        QMutexLocker lock(&m_radio->mutex);
        m_radio->setPtts.append(transmit);
        if (m_radio->followPtt)
            m_radio->transmitting = transmit;
        return true;
    }
    QString errorString() const override { return QString(); }
    QList<int> candidateBaudRates() const override { return {115200}; }
    int probe(const QString &) override { return 115200; }

private:
    std::shared_ptr<FakeCat> m_radio;
    bool m_open = false;
};

/// Il backend collegato alle due radio finte.
struct Bench
{
    FakeG7250 lan;
    std::shared_ptr<FakeCat> cat = std::make_shared<FakeCat>();
    XieguBackend backend;

    bool start(bool withCat = true)
    {
        if (!lan.start())
            return false;
        backend.setLanPorts(lan.port, 0);
        if (withCat) {
            std::shared_ptr<FakeCat> radio = cat;
            backend.setCatDriverFactory([radio] {
                return std::make_unique<FakeCatDriver>(radio);
            });
        }
        DeviceDescriptor device;
        device.backendId = QStringLiteral("xiegu");
        device.deviceId = QStringLiteral("g7250@prova");
        device.model = QStringLiteral("Xiegu G7250");
        device.extra.insert(QStringLiteral("lanAddress"), QStringLiteral("127.0.0.1"));
        device.extra.insert(QStringLiteral("catPort"), withCat ? QStringLiteral("FINTA") : QString());
        device.extra.insert(QStringLiteral("catBaud"), 115200);
        device.extra.insert(QStringLiteral("audioOutput"), QStringLiteral("none"));
        backend.open(device);
        return true;
    }

    bool catOpen()
    {
        return backend.nativeCommand(QStringLiteral("xiegu.status"), {})
            .toMap().value(QStringLiteral("catOpen")).toBool();
    }
};

/// Svuota il ring dal lato di chi legge: il thread della rete continua a
/// scriverci, e `clear()` toccherebbe anche il suo indice.
void drain(SampleRing *ring)
{
    std::vector<float> sink(4096);
    while (ring->read(sink.data(), sink.size()) > 0) {
    }
}

/// L'angolo medio fra un campione e il successivo: dice da che parte del
/// centro sta una portante, cioè se I e Q sono nel verso giusto.
double meanPhaseStep(const std::vector<float> &interleaved)
{
    std::complex<double> acc{0.0, 0.0};
    for (std::size_t i = 2; i + 1 < interleaved.size(); i += 2) {
        const std::complex<double> a{interleaved[i - 2], interleaved[i - 1]};
        const std::complex<double> b{interleaved[i], interleaved[i + 1]};
        acc += b * std::conj(a);
    }
    return std::arg(acc);
}

} // namespace

class TestXiegu : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        // Le impostazioni delle prove non toccano quelle di chi le lancia.
        QCoreApplication::setOrganizationName(QStringLiteral("DECODIUM-prove"));
        QCoreApplication::setApplicationName(QStringLiteral("tst_xiegu"));
        qRegisterMetaType<dsdr::hal::IqFrame>();
        qRegisterMetaType<dsdr::hal::BackendError>();
        qRegisterMetaType<dsdr::DemodMode>();
        qRegisterMetaType<dsdr::hal::DeviceDescriptor>();
    }

    // ── Protocollo ──────────────────────────────────────────────────────

    void theTuneFrameIsTheDocumentedOne()
    {
        // L'esempio del protocollo: 14,074 MHz.
        QCOMPARE(buildTuneFrame(14'074'000).toHex(' '),
                 QByteArray("aa 55 55 aa 00 01 00 00 00 00 00 d6 c0 90"));
        qint64 hz = 0;
        QVERIFY(parseTuneFrame(buildTuneFrame(7'100'000), &hz));
        QCOMPARE(hz, qint64(7'100'000));
        // Fuori dai limiti del DLL di Xiegu si ferma al bordo.
        QVERIFY(parseTuneFrame(buildTuneFrame(10), &hz));
        QCOMPARE(hz, kMinTuneHz);
        QVERIFY(parseTuneFrame(buildTuneFrame(144'000'000), &hz));
        QCOMPARE(hz, kMaxTuneHz);
        // Non è un comando di sintonia.
        QVERIFY(!parseTuneFrame(QByteArray(14, '\0'), &hz));
        QVERIFY(!parseTuneFrame(buildTuneFrame(7'100'000).left(13), &hz));
    }

    void theIqIsLittleEndianIThenQ()
    {
        // 0x4000 = +0,5 e 0xC000 = −0,5, little-endian.
        const QByteArray payload = QByteArray::fromHex("004000c0" "00c00040");
        float out[4] = {};
        QCOMPARE(decodeIqPayload(payload.constData(), payload.size(), out, false), std::size_t(2));
        QCOMPARE(out[0], 0.5f);
        QCOMPARE(out[1], -0.5f);
        QCOMPARE(out[2], -0.5f);
        QCOMPARE(out[3], 0.5f);
        // Scambiati, se lo spettro esce specchiato.
        QCOMPARE(decodeIqPayload(payload.constData(), payload.size(), out, true), std::size_t(2));
        QCOMPARE(out[0], -0.5f);
        QCOMPARE(out[1], 0.5f);
        // Un byte dispari in coda non è una coppia.
        QCOMPARE(decodeIqPayload(payload.constData(), 7, out, false), std::size_t(1));
    }

    // ── Backend ─────────────────────────────────────────────────────────

    void theRadioVfoTunesTheNetworkAndIqFlows()
    {
        Bench b;
        QSignalSpy frames(&b.backend, &IRadioBackend::iqFrameReady);
        QSignalSpy centers(&b.backend, &IRadioBackend::centerFrequencyChanged);
        QVERIFY(b.start());
        QCOMPARE(b.backend.state(), BackendState::Streaming);
        // Il VFO letto in CI-V centra lo spettro: la sintonia va in rete.
        QTRY_COMPARE_WITH_TIMEOUT(b.backend.centerFrequency(), qint64(14'074'000), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.lan.lastTune(), qint64(14'074'000), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(frames.count() > 20, 3000);
        const IqFrame frame = frames.last().first().value<IqFrame>();
        QCOMPARE(frame.sampleRate, 48000.0);
        QCOMPARE(frame.centerFrequencyHz, qint64(14'074'000));
        QCOMPARE(frame.frameCount, quint32(192));
        QVERIFY(!centers.isEmpty());

        // La portante a +3 kHz sta sopra il centro: I e Q nel verso giusto.
        SampleRing *ring = b.backend.iqStream();
        QVERIFY(ring);
        std::vector<float> samples(ring->available());
        ring->read(samples.data(), samples.size());
        QVERIFY(samples.size() > 4096);
        const double expected = 2.0 * 3.14159265358979323846 * 3000.0 / 48000.0;
        QVERIFY2(std::abs(meanPhaseStep(samples) - expected) < 0.02,
                 qPrintable(QString::number(meanPhaseStep(samples))));

        const QVariantMap status = b.backend.nativeCommand(QStringLiteral("xiegu.status"), {}).toMap();
        QCOMPARE(status.value(QStringLiteral("radio")).toString(), QStringLiteral("Xiegu G7250"));
        QVERIFY(status.value(QStringLiteral("catOpen")).toBool());
        QVERIFY(status.value(QStringLiteral("iqPackets")).toULongLong() > 20);
        b.backend.close();
        QCOMPARE(b.backend.state(), BackendState::Idle);
    }

    void theSwappedIqMirrorsTheSpectrum()
    {
        Bench b;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.lan.packetsSent > 10, 3000);
        QVERIFY(b.backend.nativeCommand(QStringLiteral("xiegu.setSwapIq"),
                                        {{QStringLiteral("swap"), true}}).toBool());
        QTest::qWait(200);
        SampleRing *ring = b.backend.iqStream();
        drain(ring);
        QTRY_VERIFY_WITH_TIMEOUT(ring->available() > 8192, 3000);
        std::vector<float> samples(ring->available());
        ring->read(samples.data(), samples.size());
        QVERIFY(meanPhaseStep(samples) < 0.0);
        b.backend.nativeCommand(QStringLiteral("xiegu.setSwapIq"), {{QStringLiteral("swap"), false}});
    }

    void theKnobOnTheRadioMovesTheSpectrum()
    {
        Bench b;
        QSignalSpy receiver(&b.backend, &IRadioBackend::receiverStateChanged);
        QVERIFY(b.start());
        QTRY_COMPARE_WITH_TIMEOUT(b.backend.centerFrequency(), qint64(14'074'000), 3000);
        const ChannelId channel = b.backend.createRxChannel(RxChannelConfig{});
        QVERIFY(channel != kInvalidChannel);
        {
            QMutexLocker lock(&b.cat->mutex);
            b.cat->frequencyHz = 7'074'000;
            b.cat->mode = DemodMode::Lsb;
        }
        QTRY_COMPARE_WITH_TIMEOUT(b.backend.centerFrequency(), qint64(7'074'000), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.lan.lastTune(), qint64(7'074'000), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(!receiver.isEmpty()
                                     && receiver.last().at(0).toLongLong() == 7'074'000, 3000);
        QCOMPARE(receiver.last().at(1).value<DemodMode>(), DemodMode::Lsb);
    }

    void tuningFromTheClientGoesToTheRadio()
    {
        Bench b;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        const ChannelId channel = b.backend.createRxChannel(RxChannelConfig{});
        b.backend.setFrequency(channel, 14'080'000);
        // Il VFO è della radio: lo si chiede in CI-V, e lo spettro segue
        // quando la radio lo conferma.
        QTRY_VERIFY_WITH_TIMEOUT(b.cat->frequencies().contains(14'080'000), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.backend.centerFrequency(), qint64(14'080'000), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.lan.lastTune(), qint64(14'080'000), 3000);
        b.backend.setDemod(channel, DemodMode::Cw);
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                QMutexLocker lock(&b.cat->mutex);
                return b.cat->setModes.contains(DemodMode::Cw);
            }(),
            3000);
    }

    void pttKeysTheRadioAndTheGuardReleasesWithoutVoice()
    {
        Bench b;
        b.backend.setPttGuardTimes(500, 60000);
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        QSignalSpy ptt(&b.backend, &IRadioBackend::pttChanged);
        QSignalSpy errors(&b.backend, &IRadioBackend::errorOccurred);
        b.backend.setPtt(true);
        QVERIFY(b.backend.ptt());
        QTRY_VERIFY_WITH_TIMEOUT(b.cat->ptts().contains(true), 2000);
        // Nessuna voce nel ring TX: la guardia rilascia.
        QTRY_VERIFY_WITH_TIMEOUT(!b.backend.ptt(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.cat->ptts().last(), false, 2000);
        QCOMPARE(ptt.count(), 2);
        QVERIFY(!errors.isEmpty());
        QVERIFY(errors.last().first().value<BackendError>().message.contains(QStringLiteral("voce")));
    }

    void theWatchdogEndsAnEndlessTransmission()
    {
        Bench b;
        b.backend.setPttGuardTimes(60000, 800);
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        // Voce nel ring (senza uscita audio nessuno la consuma): la guardia
        // della voce tace, resta il tetto alla durata.
        const std::vector<float> voice(4800, 0.1f);
        b.backend.txStream()->write(voice.data(), voice.size());
        b.backend.setPtt(true);
        QTRY_VERIFY_WITH_TIMEOUT(!b.backend.ptt(), 3000);
        QTRY_COMPARE_WITH_TIMEOUT(b.cat->ptts().last(), false, 2000);
    }

    void theRadioUnkeyingItselfReleasesOurPtt()
    {
        Bench b;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        const std::vector<float> voice(48000, 0.1f);
        b.backend.txStream()->write(voice.data(), voice.size());
        b.backend.setPtt(true);
        QTRY_VERIFY_WITH_TIMEOUT(b.cat->ptts().contains(true), 2000);
        // Dopo la grazia del primo secondo e mezzo, la radio dice RX.
        QTest::qWait(1700);
        QVERIFY(b.backend.ptt());
        {
            QMutexLocker lock(&b.cat->mutex);
            b.cat->transmitting = false;
            b.cat->followPtt = false;
        }
        QTRY_VERIFY_WITH_TIMEOUT(!b.backend.ptt(), 3000);
    }

    void losingTheCatReleasesThePttButNotTheReception()
    {
        Bench b;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        const std::vector<float> voice(48000, 0.1f);
        b.backend.txStream()->write(voice.data(), voice.size());
        QSignalSpy errors(&b.backend, &IRadioBackend::errorOccurred);
        b.backend.setPtt(true);
        QTRY_VERIFY_WITH_TIMEOUT(b.cat->ptts().contains(true), 2000);
        {
            QMutexLocker lock(&b.cat->mutex);
            b.cat->silent = true;
        }
        QTRY_VERIFY_WITH_TIMEOUT(!b.backend.ptt(), 5000);
        QVERIFY(!errors.isEmpty());
        QVERIFY(!errors.last().first().value<BackendError>().fatal);
        // L'IQ continua ad arrivare dalla rete.
        QCOMPARE(b.backend.state(), BackendState::Streaming);
        drain(b.backend.iqStream());
        QTRY_VERIFY_WITH_TIMEOUT(b.backend.iqStream()->available() > 0, 2000);
        // E un nuovo PTT si rifiuta.
        b.backend.setPtt(true);
        QVERIFY(!b.backend.ptt());
    }

    void closingUnkeysTheRadio()
    {
        Bench b;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(b.catOpen(), 3000);
        const std::vector<float> voice(48000, 0.1f);
        b.backend.txStream()->write(voice.data(), voice.size());
        b.backend.setPtt(true);
        QTRY_VERIFY_WITH_TIMEOUT(b.cat->ptts().contains(true), 2000);
        b.backend.close();
        // La chiusura aspetta che il PTT sia partito.
        QCOMPARE(b.cat->ptts().last(), false);
        QVERIFY(!b.backend.ptt());
    }

    void withoutCatItReceivesButDoesNotTransmit()
    {
        Bench b;
        QSignalSpy errors(&b.backend, &IRadioBackend::errorOccurred);
        QVERIFY(b.start(false));
        QCOMPARE(b.backend.state(), BackendState::Streaming);
        QVERIFY(!errors.isEmpty());
        // Il centro lo decide il client.
        b.backend.setCenterFrequency(10'136'000);
        QTRY_COMPARE_WITH_TIMEOUT(b.lan.lastTune(), qint64(10'136'000), 3000);
        QTRY_VERIFY_WITH_TIMEOUT(b.backend.iqStream()->available() > 0, 3000);
        b.backend.setPtt(true);
        QVERIFY(!b.backend.ptt());
    }

    void datagramsFromAnotherAddressAreNotIq()
    {
        Bench b;
        b.lan.streaming = false;
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(!b.lan.tunes.isEmpty(), 3000);
        // Il backend ascolta su una porta qualunque: la si legge dalla sintonia
        // arrivata alla radio finta, che risponde al mittente.
        QUdpSocket stranger;
        QVERIFY(stranger.bind(QHostAddress(QStringLiteral("127.0.0.2")), 0));
        // La porta del backend non è esposta: la si scopre facendogli mandare
        // una sintonia a un socket nostro.
        QUdpSocket spy;
        QVERIFY(spy.bind(QHostAddress::LocalHost, 0));
        b.backend.close();
        b.backend.setLanPorts(spy.localPort(), 0);
        DeviceDescriptor device;
        device.backendId = QStringLiteral("xiegu");
        device.deviceId = QStringLiteral("g7250@prova");
        device.extra.insert(QStringLiteral("lanAddress"), QStringLiteral("127.0.0.1"));
        device.extra.insert(QStringLiteral("audioOutput"), QStringLiteral("none"));
        b.backend.open(device);
        b.backend.setCenterFrequency(14'074'000);
        QTRY_VERIFY_WITH_TIMEOUT(spy.hasPendingDatagrams(), 3000);
        QHostAddress from;
        quint16 backendPort = 0;
        QByteArray tune(64, '\0');
        spy.readDatagram(tune.data(), tune.size(), &from, &backendPort);
        QVERIFY(backendPort != 0);

        stranger.writeDatagram(QByteArray(kIqPayloadBytes, '\x10'), QHostAddress::LocalHost,
                               backendPort);
        QTRY_VERIFY_WITH_TIMEOUT(b.backend.nativeCommand(QStringLiteral("xiegu.status"), {})
                                         .toMap().value(QStringLiteral("iqForeign")).toULongLong()
                                     == 1,
                                 3000);
        QCOMPARE(b.backend.iqStream()->available(), std::size_t(0));
        // Dalla radio sì.
        spy.writeDatagram(QByteArray(kIqPayloadBytes, '\0'), QHostAddress::LocalHost, backendPort);
        QTRY_COMPARE_WITH_TIMEOUT(b.backend.iqStream()->available(),
                                  std::size_t(kIqPairsPerPacket * 2), 3000);
    }

    void aSilentRadioIsReported()
    {
        Bench b;
        b.lan.streaming = false;
        QSignalSpy errors(&b.backend, &IRadioBackend::errorOccurred);
        QVERIFY(b.start());
        QTRY_VERIFY_WITH_TIMEOUT(!errors.isEmpty()
                                     && errors.last().first().value<BackendError>().message.contains(
                                         QStringLiteral("Nessun IQ")),
                                 6000);
        QVERIFY(!errors.last().first().value<BackendError>().fatal);
        // Mentre tace, la sintonia si rimanda: la radio comincia quando la riceve.
        QTRY_VERIFY_WITH_TIMEOUT(b.lan.tunes.size() >= 2, 5000);
    }

    void aDeclaredRadioBecomesADevice()
    {
        XieguBackend backend;
        QSignalSpy found(&backend, &IRadioBackend::deviceFound);
        QVERIFY(backend.capabilities().manualDeviceEntry);
        const QVariantMap defaults =
            backend.nativeCommand(QStringLiteral("device.catDefaults"),
                                  {{QStringLiteral("driver"), QStringLiteral("civ")}})
                .toMap();
        QCOMPARE(defaults.value(QStringLiteral("baud")).toInt(), 115200);
        QVERIFY(!backend.nativeCommand(QStringLiteral("device.declare"), {}).toBool());
        QVERIFY(backend.nativeCommand(QStringLiteral("device.declare"),
                                      {{QStringLiteral("driver"), QStringLiteral("civ")},
                                       {QStringLiteral("port"), QStringLiteral("COM7")},
                                       {QStringLiteral("baud"), 115200}})
                    .toBool());
        QCOMPARE(found.count(), 1);
        const DeviceDescriptor device = found.first().first().value<DeviceDescriptor>();
        QCOMPARE(device.backendId, QStringLiteral("xiegu"));
        QCOMPARE(device.extra.value(QStringLiteral("catPort")).toString(), QStringLiteral("COM7"));
        QCOMPARE(device.extra.value(QStringLiteral("catBaud")).toInt(), 115200);
        QVERIFY(!device.extra.value(QStringLiteral("lanAddress")).toString().isEmpty());
    }

    void aWrongAddressIsAnError()
    {
        XieguBackend backend;
        backend.setLanPorts(50002, 0);
        DeviceDescriptor device;
        device.backendId = QStringLiteral("xiegu");
        device.deviceId = QStringLiteral("g7250@sbagliato");
        device.extra.insert(QStringLiteral("lanAddress"), QStringLiteral("non-un-indirizzo"));
        device.extra.insert(QStringLiteral("audioOutput"), QStringLiteral("none"));
        backend.open(device);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), BackendState::Error, 3000);
    }
};

QTEST_GUILESS_MAIN(TestXiegu)
#include "tst_xiegu.moc"
