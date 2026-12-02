// SPDX-License-Identifier: GPL-3.0-or-later
// SmartSDR: le righe del canale di comando e i pacchetti VITA-49.
//
// Un protocollo di testo sembra impossibile da sbagliare, e ha invece tre
// trappole precise: gli identificativi sono esadecimali anche senza "0x", le
// coppie `chiave=valore` arrivano in ordine libero, e alcuni oggetti (meter,
// profili, panadapter) non si leggono come gli altri. I casi segnati «da
// Decodium 4.0» vengono dalle sue prove (tests/test_flex_radio.cpp al commit
// a28f0551, GPL-3.0, stesso autore), scritte dopo una FLEX-8600 vera.

#include "hal/backends/flex/FlexApiClient.h"
#ifdef DSDR_BACKEND_FLEX
#    include "hal/backends/flex/FlexDiscovery.h"
#endif
#include "hal/backends/flex/FlexProtocol.h"
#include "hal/backends/flex/FlexVita.h"

#include <QtEndian>

#include <cmath>
#include <cstring>

#include <QTest>

using namespace dsdr::hal::flex;

class TestFlexProtocol : public QObject
{
    Q_OBJECT

private slots:
    // ── Il canale di comando ────────────────────────────────────────────
    void statusLinesNameTheirObject();
    void displayObjectsKeepTheirIdentifier();
    void fieldsAreReadByNameNotByPosition();
    void streamIdsAreHexadecimalWithOrWithoutPrefix();
    void theRadioIsDescribedByWhatTheOperatorWrote();
    void theAnnouncementSaysWhoIsConnected();

    // ── VITA-49 ─────────────────────────────────────────────────────────
    void theHeaderTellsWhereTheDataBegins();
    void aPacketFromSomeoneElseIsNotOurs();
    void aTruncatedPacketIsRefused();
    void theClassCodeDeclaresTheFormat();
    void daxIqSamplesAreLittleEndianAtFullScale();
    void aFormatWeCannotReadIsSkipped();
    void fixedPointIsNotMistakenForFloatingPoint();
    void theIqStreamIsOpenedInTheDaxForm();

    // ── Verso la radio ──────────────────────────────────────────────────
    void transmitPacketHasTheShapeNdaxSends();
    void theVoiceGoesOutOnBothChannels();
    void anEmptyBlockDoesNotBecomeAPacket();
    void theTransmitPortIs4991();
};

void TestFlexProtocol::statusLinesNameTheirObject()
{
    // Da Decodium 4.0.
    QString object;
    QMap<QString, QString> kvs;
    QVERIFY(FlexApiClient::parseStatusLine(
        QStringLiteral("1234ABCD|slice 0 RF_frequency=14.074000 mode=DIGU tx=1"), &object, &kvs));
    QCOMPARE(object, QStringLiteral("slice 0"));
    QCOMPARE(kvs.value(QStringLiteral("RF_frequency")), QStringLiteral("14.074000"));
    QCOMPARE(kvs.value(QStringLiteral("tx")), QStringLiteral("1"));

    QVERIFY(FlexApiClient::parseStatusLine(QStringLiteral("0|transmit freq=14.074 dax=1"), &object, &kvs));
    QCOMPARE(object, QStringLiteral("transmit"));
    QCOMPARE(kvs.value(QStringLiteral("dax")), QStringLiteral("1"));

    // I meter si separano con '#' e le descrizioni hanno spazi.
    QVERIFY(FlexApiClient::parseStatusLine(
        QStringLiteral("0|meter 7.src=SLC#7.num=0#7.nam=LEVEL#7.desc=Signal strength#"), &object, &kvs));
    QCOMPARE(object, QStringLiteral("meter"));
    QCOMPARE(kvs.value(QStringLiteral("7.nam")), QStringLiteral("LEVEL"));
    QCOMPARE(kvs.value(QStringLiteral("7.desc")), QStringLiteral("Signal strength"));

    // I nomi dei profili hanno spazi: il valore va fino a fine riga.
    QVERIFY(FlexApiClient::parseStatusLine(
        QStringLiteral("0|profile tx list=Default^Default FHM-1^SSB"), &object, &kvs));
    QCOMPARE(object, QStringLiteral("profile tx"));
    QCOMPARE(kvs.value(QStringLiteral("list")), QStringLiteral("Default^Default FHM-1^SSB"));

    QVERIFY(!FlexApiClient::parseStatusLine(QStringLiteral("senza barra"), &object, &kvs));
}

void TestFlexProtocol::displayObjectsKeepTheirIdentifier()
{
    // Senza il terzo token non si saprebbe quale panadapter sta cambiando: è
    // il panadapter da cui viene l'IQ, e il suo centro è quello dello spettro.
    QString object;
    QMap<QString, QString> kvs;
    QVERIFY(FlexApiClient::parseStatusLine(
        QStringLiteral("0|display pan 0x40000000 center=14.100000 bandwidth=0.2 daxiq_channel=1"),
        &object, &kvs));
    QCOMPARE(object, QStringLiteral("display pan 0x40000000"));
    QCOMPARE(kvs.value(QStringLiteral("center")), QStringLiteral("14.100000"));
    QCOMPARE(kvs.value(QStringLiteral("daxiq_channel")), QStringLiteral("1"));
}

void TestFlexProtocol::fieldsAreReadByNameNotByPosition()
{
    // L'ordine non è garantito, e il firmware ne aggiunge di nuovi. Leggerle
    // per posizione funzionerebbe fino al primo aggiornamento della radio.
    const auto fields = parseKeyValues(
        QStringLiteral("mode=USB RF_frequency=14.074000 rxant=ANT1 wide=0"));
    QCOMPARE(fields.value(QStringLiteral("RF_frequency")), QStringLiteral("14.074000"));
    QCOMPARE(fields.value(QStringLiteral("mode")), QStringLiteral("USB"));
    QVERIFY(fields.value(QStringLiteral("inesistente")).isEmpty());

    // Un valore può contenere '=': si separa al primo.
    QCOMPARE(parseKeyValues(QStringLiteral("text=a=b")).value(QStringLiteral("text")),
             QStringLiteral("a=b"));
    // Un pezzo senza uguale non è un campo.
    QCOMPARE(parseKeyValues(QStringLiteral("slice 0 mode=CW")).size(), 1);
}

void TestFlexProtocol::streamIdsAreHexadecimalWithOrWithoutPrefix()
{
    // Da Decodium 4.0: la radio risponde "R14|0|84000002", senza "0x". Letto
    // in base 10 diventava 0x0501BD02 e la radio buttava via tutti i pacchetti
    // di trasmissione.
    QCOMPARE(parseStreamId(QStringLiteral("84000002")), 0x84000002u);
    QCOMPARE(parseStreamId(QStringLiteral("0x84000002")), 0x84000002u);
    QCOMPARE(parseStreamId(QStringLiteral(" 4000009 ")), 0x04000009u);
    // Il panadapter creato risponde con pan e waterfall: conta il primo.
    QCOMPARE(parseStreamId(QStringLiteral("0x40000000,0x42000000")), 0x40000000u);
    QCOMPARE(parseStreamId(QString()), 0u);
    QCOMPARE(parseStreamId(QStringLiteral("zz")), 0u);
    QCOMPARE(hexId(0x0400000Au), QStringLiteral("0x0400000a"));
}

void TestFlexProtocol::theRadioIsDescribedByWhatTheOperatorWrote()
{
    QMap<QString, QString> fields;
    fields.insert(QStringLiteral("model"), QStringLiteral("FLEX-6400"));
    fields.insert(QStringLiteral("nickname"), QStringLiteral("Shack"));
    fields.insert(QStringLiteral("callsign"), QStringLiteral("IU8LMC"));
    QCOMPARE(describeRadio(fields), QStringLiteral("FLEX-6400 · Shack · IU8LMC"));

    // Un soprannome uguale al modello non si ripete.
    fields.insert(QStringLiteral("nickname"), QStringLiteral("FLEX-6400"));
    QCOMPARE(describeRadio(fields), QStringLiteral("FLEX-6400 · IU8LMC"));

    QVERIFY(describeRadio(QMap<QString, QString>()).isEmpty());
}

void TestFlexProtocol::theAnnouncementSaysWhoIsConnected()
{
#ifdef DSDR_BACKEND_FLEX
    // Da Decodium 4.0: il testo dell'annuncio, con gli zeri di riempimento in
    // coda e le stazioni GUI già collegate.
    QByteArray text("discovery_protocol_version=3.0.0.2 model=FLEX-6600 serial=1234-5678-9ABC-DEF0 "
                    "version=3.4.23.13361 nickname=Shack callsign=IU8LMC ip=192.168.1.50 port=4992 "
                    "status=Available inuse_ip= inuse_host= gui_client_stations=Shack-PC,Laptop");
    text.append(QByteArray(3, '\0'));
    const RadioInfo r = FlexDiscovery::parsePayload(text);
    QCOMPARE(r.model, QStringLiteral("FLEX-6600"));
    QCOMPARE(r.serial, QStringLiteral("1234-5678-9ABC-DEF0"));
    QCOMPARE(r.address, QHostAddress(QStringLiteral("192.168.1.50")));
    QCOMPARE(r.port, quint16(4992));
    QCOMPARE(r.guiClients, (QStringList{QStringLiteral("Shack-PC"), QStringLiteral("Laptop")}));
    QVERIFY(r.isValid());
#else
    QSKIP("backend FlexRadio non compilato");
#endif
}

namespace {

/// Un pacchetto VITA-49 come lo manda un FlexRadio: intestazione, flusso,
/// classe, marcatori temporali, e valori a 32 bit in ordine di rete.
QByteArray vitaPacket(quint16 packetClass, const QVector<float> &samples,
                      bool timestamps = true, quint32 oui = 0x001C2D)
{
    const int words = 4 + (timestamps ? 3 : 0) + samples.size();

    QByteArray packet(words * 4, '\0');
    auto *p = reinterpret_cast<uchar *>(packet.data());

    quint32 header = 0x10000000        // dati con identificativo di flusso
                   | 0x08000000        // classe presente
                   | quint32(words);   // misura totale, in parole
    if (timestamps)
        header |= 0x00400000 | 0x00100000;   // TSI UTC, TSF conteggio campioni

    qToBigEndian<quint32>(header, p);
    qToBigEndian<quint32>(0x40000001u, p + 4);
    qToBigEndian<quint32>(oui, p + 8);
    qToBigEndian<quint32>((0x534Cu << 16) | packetClass, p + 12);

    const int payload = (4 + (timestamps ? 3 : 0)) * 4;
    for (int i = 0; i < samples.size(); ++i) {
        quint32 bits = 0;
        const float value = samples.at(i);
        std::memcpy(&bits, &value, sizeof(bits));
        qToBigEndian<quint32>(bits, p + payload + i * 4);
    }
    return packet;
}

/// Il codice di classe del DAX IQ a 24 kS/s: 32 bit, due canali, IEEE-754.
constexpr quint16 kIqClass = 0x02E3;

VitaPacket parsed(const QByteArray &data)
{
    VitaPacket packet;
    parseVitaPacket(data, packet);
    return packet;
}

} // namespace

void TestFlexProtocol::theHeaderTellsWhereTheDataBegins()
{
    // Con i marcatori temporali l'intestazione è di sette parole, senza di
    // quattro. Darla per fissa funziona finché una radio non ne manda uno
    // senza — e allora tutti i campioni scivolano, restando plausibili.
    VitaPacket withTs;
    QVERIFY(parseVitaPacket(vitaPacket(kIqClass, {1.0f, 0.0f}, true), withTs));
    QCOMPARE(withTs.payloadOffset, 28);
    QCOMPARE(withTs.payloadBytes, 8);

    VitaPacket withoutTs;
    QVERIFY(parseVitaPacket(vitaPacket(kIqClass, {1.0f, 0.0f}, false), withoutTs));
    QCOMPARE(withoutTs.payloadOffset, 16);
    QCOMPARE(withoutTs.payloadBytes, 8);
}

void TestFlexProtocol::aPacketFromSomeoneElseIsNotOurs()
{
    // Sulla stessa porta può arrivare di tutto. L'OUI del costruttore è il
    // filtro: senza, un pacchetto VITA di un altro apparato diventerebbe
    // rumore spacciato per banda.
    const QByteArray foreign = vitaPacket(kIqClass, {1.0f, 0.0f}, true, 0x00ABCDEF);
    const VitaPacket packet = parsed(foreign);
    QVERIFY(!packet.isFlexSignalData());
    std::vector<float> out(2, 0.0f);
    QCOMPARE(decodeIq(packet, out.data()), std::size_t(0));

    VitaPacket empty;
    QVERIFY(!parseVitaPacket(QByteArray(), empty));
}

void TestFlexProtocol::aTruncatedPacketIsRefused()
{
    // Una misura dichiarata più grande del datagramma vuol dire un pacchetto
    // troncato: si rifiuta invece di leggere oltre la fine.
    QByteArray packet = vitaPacket(kIqClass, {1.0f, 0.0f, 0.5f, -0.5f});
    packet.chop(8);
    VitaPacket out;
    QVERIFY(!parseVitaPacket(packet, out));
}

void TestFlexProtocol::theClassCodeDeclaresTheFormat()
{
    // Non è un identificativo opaco da confrontare con una tabella: descrive
    // il carico. È quello che permette di verificare invece di indovinare.
    const VitaPacket iq = parsed(vitaPacket(kIqClass, {1.0f, 0.0f}));
    QVERIFY(iq.isFlexSignalData());
    QVERIFY(iq.isFloatPair());
    QCOMPARE(int(iq.classId.flexClass()), int(FlexClass::DaxIq24k));

    // I codici veri di FlexLib: le quattro velocità del DAX IQ sono coppie
    // complesse in virgola mobile, e la velocità sta nei bit bassi.
    const quint16 iqClasses[] = {0x02E3, 0x02E4, 0x02E5, 0x02E6};
    const double iqRates[] = {24000.0, 48000.0, 96000.0, 192000.0};
    for (int i = 0; i < 4; ++i) {
        const VitaPacket packet = parsed(vitaPacket(iqClasses[i], {1.0f, 0.0f}));
        QVERIFY(packet.isFloatPair());
        QVERIFY(packet.isComplex());
        QCOMPARE(classSampleRate(iqClasses[i]), iqRates[i]);
    }

    // L'audio DAX ha due valori float per campione ma non è IQ: sono due
    // canali reali. Quello a banda ridotta è un canale a 16 bit.
    const VitaPacket audio = parsed(vitaPacket(0x03E3, {1.0f, 0.0f}));
    QVERIFY(audio.isFloatPair());
    QVERIFY(!audio.isComplex());
    QVERIFY(!parsed(vitaPacket(0x0123, {1.0f, 0.0f})).isPair32());

    // Interi invece di virgola mobile: stesso numero di bit, formato diverso.
    const quint16 fixedPoint = (0x3 << 5) | (0x3 << 7);
    const VitaPacket fixed = parsed(vitaPacket(fixedPoint, {1.0f, 0.0f}));
    QVERIFY(fixed.isPair32());
    QVERIFY(!fixed.isFloat());

    // Un canale solo: è audio, non IQ.
    const quint16 mono = (0x3 << 5) | (0x1 << 9);
    QVERIFY(!parsed(vitaPacket(mono, {1.0f, 0.0f})).isFloatPair());
}

void TestFlexProtocol::daxIqSamplesAreLittleEndianAtFullScale()
{
    // Il DAX IQ è l'eccezione del protocollo: float little-endian in scala
    // ±32768 (FlexLib VitaIFDataPacket, AetherSDR DaxIqModel). Letto in
    // ordine di rete dà numeri denormalizzati: uno spettro piatto e muto.
    const QVector<float> samples = {1.0f, -1.0f, 0.25f, -0.5f};
    QByteArray data = vitaPacket(kIqClass, samples);
    auto *payload = reinterpret_cast<uchar *>(data.data()) + data.size() - samples.size() * 4;
    for (int i = 0; i < samples.size(); ++i) {
        const float wire = samples.at(i) * 32768.0f;
        quint32 bits = 0;
        std::memcpy(&bits, &wire, sizeof(bits));
        qToLittleEndian<quint32>(bits, payload + i * 4);
    }
    const VitaPacket packet = parsed(data);

    std::vector<float> out(samples.size(), 0.0f);
    QCOMPARE(decodeIq(packet, out.data()), std::size_t(2));
    for (int i = 0; i < samples.size(); ++i)
        QVERIFY(std::abs(out[i] - samples.at(i)) < 1e-6f);

    // Le altre classi a virgola mobile restano in ordine di rete.
    const quint16 otherFloatPair = 0x03E3;
    // Il pacchetto punta dentro i byte: devono restare vivi quanto lui.
    const QByteArray audioData = vitaPacket(otherFloatPair, samples);
    const VitaPacket audio = parsed(audioData);
    if (audio.isFloatPair()) {
        QCOMPARE(decodeIq(audio, out.data()), std::size_t(2));
        for (int i = 0; i < samples.size(); ++i)
            QVERIFY(std::abs(out[i] - samples.at(i)) < 1e-6f);
    }
}

void TestFlexProtocol::aFormatWeCannotReadIsSkipped()
{
    std::vector<float> out(2, 0.0f);

    const quint16 mono = (0x3 << 5) | (0x1 << 9);
    QCOMPARE(decodeIq(parsed(vitaPacket(mono, {1.0f, 0.0f})), out.data()), std::size_t(0));

    const quint16 sixteenBits = (0x2 << 5) | (0x3 << 7) | (0x1 << 9);
    QCOMPARE(decodeIq(parsed(vitaPacket(sixteenBits, {1.0f, 0.0f})), out.data()), std::size_t(0));
}

void TestFlexProtocol::fixedPointIsNotMistakenForFloatingPoint()
{
    // FlexLib stessa ha avuto questo difetto: trattava come virgola mobile un
    // flusso che la radio mandava in virgola fissa.
    const quint16 fixedClass = (0x3 << 5) | (0x3 << 7);   // niente bit IEEE-754

    QByteArray data(7 * 4 + 8, '\0');
    auto *p = reinterpret_cast<uchar *>(data.data());
    qToBigEndian<quint32>(0x10000000u | 0x08000000u | 0x00400000u | 0x00100000u | quint32(9), p);
    qToBigEndian<quint32>(0x40000001u, p + 4);
    qToBigEndian<quint32>(0x001C2Du, p + 8);
    qToBigEndian<quint32>((0x534Cu << 16) | fixedClass, p + 12);
    qToBigEndian<quint32>(quint32(0x40000000), p + 28);   // +0,5
    qToBigEndian<quint32>(quint32(0xC0000000), p + 32);   // −0,5

    const VitaPacket packet = parsed(data);
    QVERIFY(packet.isPair32());
    QVERIFY(!packet.isFloat());

    std::vector<float> out(2, 0.0f);
    QCOMPARE(decodeIq(packet, out.data()), std::size_t(1));
    QVERIFY(std::abs(out[0] - 0.5f) < 1e-6f);
    QVERIFY(std::abs(out[1] + 0.5f) < 1e-6f);
}

void TestFlexProtocol::theIqStreamIsOpenedInTheDaxForm()
{
    QCOMPARE(commandUdpPort(7791), QStringLiteral("client udpport 7791"));

    // La forma dei flussi DAX provata su una FLEX-8600 (dax_rx), per l'IQ.
    QCOMPARE(commandSetPanDaxIq(QStringLiteral("0x40000000"), 1),
             QStringLiteral("display pan set 0x40000000 daxiq_channel=1"));
    QCOMPARE(commandCreateDaxIqStream(1), QStringLiteral("stream create type=dax_iq daxiq_channel=1"));
    QCOMPARE(commandSetDaxIqRate(0x20000000u, 192000),
             QStringLiteral("stream set 0x20000000 daxiq_rate=192000"));
    QCOMPARE(commandCreatePanafall(800, 200), QStringLiteral("display panafall create x=800 y=200"));

    // Le forme precedenti restano come seconda prova.
    QCOMPARE(commandCreateDaxIqStreamLegacy(1, QStringLiteral("192.168.1.10"), 7791),
             QStringLiteral("stream create daxiq=1 ip=192.168.1.10 port=7791"));
    QCOMPARE(commandBindDaxIqLegacy(1, QStringLiteral("0x40000000"), 48000, 0x36A13007u),
             QStringLiteral("dax iq s 1 pan=0x40000000 daxiq_rate=48000 client_handle=0x36a13007"));

    // Il centro in megahertz: in hertz la radio andrebbe a sintonizzarsi
    // quattordici milioni di megahertz più in là.
    QCOMPARE(commandPanCenter(QStringLiteral("0x40000000"), 14'074'000),
             QStringLiteral("display pan set 0x40000000 center=14.074000"));
    QCOMPARE(commandRemoveStream(0x84000001u), QStringLiteral("stream remove 0x84000001"));
}

void TestFlexProtocol::transmitPacketHasTheShapeNdaxSends()
{
    // Da Decodium 4.0 — nDAX (kc2g-flex-tools): 0x18, 0xD0|contatore,
    // dimensione in parole = carico/4 + 7, flusso, class ID
    // 0x00001C2D534C03E3, tre parole di timestamp. È la forma che la FLEX-8600
    // ha suonato; quella che DECODIUM SDR mandava prima (senza timestamp, con
    // una classe ricavata dai bit) non è mai stata provata.
    std::vector<float> mono(128);
    for (int i = 0; i < 128; ++i)
        mono[static_cast<size_t>(i)] = static_cast<float>(i) / 256.0f;
    const QByteArray p = buildTxAudioPacket(0x84000001u, 5, 256, mono.data(), 128);
    QCOMPARE(p.size(), 28 + 1024);
    const auto *b = reinterpret_cast<const uchar *>(p.constData());
    QCOMPARE(int(b[0]), 0x18);
    QCOMPARE(int(b[1]), 0xD5);
    QCOMPARE(qFromBigEndian<quint16>(b + 2), quint16(1024 / 4 + 7));
    QCOMPARE(qFromBigEndian<quint32>(b + 4), 0x84000001u);
    QCOMPARE(qFromBigEndian<quint32>(b + 8), 0x00001C2Du);
    QCOMPARE(qFromBigEndian<quint32>(b + 12), 0x534C03E3u);

    VitaPacket packet;
    QVERIFY(parseVitaPacket(p, packet));
    QCOMPARE(int(packet.type), int(VitaPacketType::IfDataWithStream));
    QCOMPARE(int(packet.classId.flexClass()), int(FlexClass::DaxAudio));
    QCOMPARE(packet.payloadBytes, 1024);
    QCOMPARE(packet.fractionalTimestamp, quint64(256));
    QCOMPARE(packet.packetCount, quint8(5));
}

void TestFlexProtocol::theVoiceGoesOutOnBothChannels()
{
    // Il flusso è stereo perché il formato lo è; la voce è una sola. Mandarla
    // su un canale e lasciare l'altro a zero darebbe metà livello.
    const float samples[] = {0.25f, -0.75f};
    const QByteArray data = buildTxAudioPacket(0x84000001u, 0, 0, samples, 2);
    const VitaPacket packet = parsed(data);

    std::vector<float> out(4, 0.0f);
    QCOMPARE(decodeIq(packet, out.data()), std::size_t(2));
    QVERIFY(std::abs(out[0] - 0.25f) < 1e-6f);
    QVERIFY(std::abs(out[1] - 0.25f) < 1e-6f);
    QVERIFY(std::abs(out[2] + 0.75f) < 1e-6f);
    QVERIFY(std::abs(out[3] + 0.75f) < 1e-6f);
}

void TestFlexProtocol::anEmptyBlockDoesNotBecomeAPacket()
{
    QVERIFY(buildTxAudioPacket(0x84000001u, 0, 0, nullptr, 4).isEmpty());
    const float one = 1.0f;
    QVERIFY(buildTxAudioPacket(0x84000001u, 0, 0, &one, 0).isEmpty());
}

void TestFlexProtocol::theTransmitPortIs4991()
{
    // La 4992 è quella dei comandi e dell'annuncio: un pacchetto mandato lì
    // parte senza errori e nessuno lo ascolta.
    QCOMPARE(kVitaDataPort, quint16(4991));
}

QTEST_MAIN(TestFlexProtocol)
#include "tst_flex_protocol.moc"
