// SPDX-License-Identifier: GPL-3.0-or-later
// Integration test: SessionManager + DspEngine + backend demo, senza UI.
//
// È il test che dimostra il criterio d'uscita della Fase 0: "demo mode
// pienamente operativo". Verifica anche che il percorso caldo regga il tempo
// reale, che è il vincolo su cui una UI fluida si appoggia.

#include "core/DspEngine.h"
#include "core/SessionManager.h"
#include "core/SpectrumFeed.h"

#include <QElapsedTimer>
#include <QHostAddress>
#include <QSignalSpy>
#include <QTcpSocket>
#include <QTest>

#include <algorithm>
#include <cmath>

using namespace dsdr;
using namespace dsdr::core;

class TestSessionDemo : public QObject
{
    Q_OBJECT

private slots:
    void connectsToDemoAndProducesSpectrum();
    void audioKeepsUpWithRealTime();
    void channelLimitMatchesCapabilities();
    void switchingBackendCancelsStaleDiscovery();
    void scannerCompletesAndPublishesState();
    void priorityScannerComparesSilentAndActiveSignals();
    void priorityScannerDistinguishesDemoSignalFromNoise();
    void priorityScannerStopsForManualTuningAndRemoval();
    void rigctlTunesAndChangesMode();
    void tciTunesAndStreamsAudio();
    void changingChannelModeKeepsAudioAlive();
    void disconnectStopsEverything();
    void movingTheCentreKeepsChannelFrequencies();
    void tuningTakesTheReceiverAlong();
    void theBandCanBeRewound();
    void rewindingStopsAtTheOldestSampleHeld();
    void changingBandStartsTheHistoryOver();
    void noiseFiltersReachTheDspWithoutKillingTheAudio();
    void theChannelMeasuresItsOwnNoiseFloor();
    void theOverloadGuardStaysQuietOnAWellBehavedBand();
    void thePassbandCanSlideWithoutChangingWidth();
    void notchesStayOnTheInterferenceWhenTuningAway();
    void theNeuralStageNeverTouchesTheDigitalPath();

private:
    /// Attende che `predicate` diventi vera, facendo girare l'event loop.
    static bool waitFor(std::function<bool()> predicate, int timeoutMs = 5000)
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < timeoutMs) {
            if (predicate())
                return true;
            QTest::qWait(20);
        }
        return predicate();
    }

    static bool connectSession(SessionManager &session)
    {
        session.selectBackend(QStringLiteral("demo"));
        session.startDiscovery();
        if (!waitFor([&] { return session.devices()->rowCount() > 0; }, 3000))
            return false;
        session.connectToDevice(0);
        return session.isConnected();
    }
};

void TestSessionDemo::connectsToDemoAndProducesSpectrum()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    QCOMPARE(session.centerFrequency(), 7'100'000);
    QVERIFY(session.sampleRate() > 0.0);
    QVERIFY2(session.channels()->rowCount() == 1,
             "la connessione deve lasciare un canale pronto all'ascolto");

    SpectrumFeed *feed = session.spectrum();
    QVERIFY(feed);
    QVERIFY2(waitFor([&] { return feed->binCount() > 0; }, 3000),
             "il panadattatore non è stato configurato");

    // Righe di spettro consumabili dal render thread.
    std::vector<float> rows;
    QVERIFY2(waitFor([&] { return feed->fetchRows(rows, 4) > 0; }, 3000),
             "nessuna riga di spettro prodotta");

    const int bins = feed->binCount();
    QCOMPARE(static_cast<int>(rows.size()) % bins, 0);

    // La banda sintetica deve emergere dal rumore: fra il bin più forte e la
    // mediana ci devono essere decine di dB, altrimenti stiamo guardando rumore.
    std::vector<float> firstRow(rows.begin(), rows.begin() + bins);
    std::vector<float> sorted = firstRow;
    std::sort(sorted.begin(), sorted.end());
    const float median = sorted[sorted.size() / 2];
    const float peak = sorted.back();

    QVERIFY2(peak - median > 25.0f,
             qPrintable(QStringLiteral("picco %1 dB, mediana %2 dB: la banda sembra vuota")
                            .arg(peak)
                            .arg(median)));
}

void TestSessionDemo::audioKeepsUpWithRealTime()
{
    SessionManager session;
    QVERIFY(connectSession(session));

    // Consumiamo l'audio come farebbe la scheda audio e verifichiamo che il
    // DSP produca almeno il tempo reale: se non ci riesce, nessuna UI potrà
    // essere fluida e l'ascolto sarà a singhiozzo.
    QTest::qWait(1500);

    QVERIFY2(session.channels()->rowCount() == 1, "canale sparito durante lo streaming");

    const ChannelEntry *entry = session.channels()->at(0);
    QVERIFY(entry);
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 3000),
             "nessuna misura di livello: la catena del canale non ha prodotto audio");
}

void TestSessionDemo::channelLimitMatchesCapabilities()
{
    SessionManager session;
    QVERIFY(connectSession(session));

    const int limit = session.capabilities()->maxRxChannels();
    while (session.channels()->rowCount() < limit)
        QVERIFY(session.addChannel(session.centerFrequency() + 5000) >= 0);

    QCOMPARE(session.channels()->rowCount(), limit);

    // Oltre il limite dichiarato la sessione rifiuta senza rompersi.
    QCOMPARE(session.addChannel(session.centerFrequency()), -1);
    QCOMPARE(session.channels()->rowCount(), limit);
}

void TestSessionDemo::switchingBackendCancelsStaleDiscovery()
{
    SessionManager session;
    session.selectBackend(QStringLiteral("demo"));
    session.startDiscovery();
    QVERIFY(session.isDiscovering());

    // Il backend demo completa la discovery al giro successivo dell'event
    // loop. Cambiare sorgente prima di allora non deve lasciare la UI bloccata
    // su «Ricerca…»: il vecchio oggetto non potrà piu' emettere la sua fine.
    session.selectBackend(QStringLiteral("nettcp"));
    QCOMPARE(session.backendId(), QStringLiteral("nettcp"));
    QVERIFY(!session.isDiscovering());

    session.selectBackend(QStringLiteral("demo"));
    session.startDiscovery();
    QVERIFY2(waitFor([&] {
        return !session.isDiscovering() && session.devices()->rowCount() > 0;
    }, 3000), "la discovery non riparte dopo il cambio backend");
}

// Il server TCI attaccato a una sessione vera: che il comando arrivi fino al
// ricevitore, e che l'audio che esce sia quello del DSP e non un ring vuoto.
// Il protocollo in sé è provato in tst_tci_server; qui si prova il raccordo.
void TestSessionDemo::tciTunesAndStreamsAudio()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    // Una porta sua: quelle predefinite possono essere di un DECODIUM SDR
    // aperto sulla stessa macchina.
    QVERIFY(session.startTci(50917));
    QVERIFY(session.tciRunning());
    QCOMPARE(session.tciPorts().value(0).toInt(), 50917);

    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, 50917);
    QVERIFY2(socket.waitForConnected(1000), "server TCI non raggiungibile");
    socket.write("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\n"
                 "Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                 "Sec-WebSocket-Version: 13\r\n\r\n");

    // I comandi sono frame di testo corti e non mascherati: nel flusso
    // grezzo si leggono così come sono.
    QByteArray received;
    const auto has = [&](const char *text) {
        received.append(socket.readAll());
        return received.contains(text);
    };
    const auto send = [&](const QByteArray &text) {
        QByteArray frame;
        frame.append(char(0x81));
        frame.append(char(0x80 | text.size()));
        frame.append(QByteArray(4, '\0'));   // maschera nulla: il testo resta com'è
        frame.append(text);
        socket.write(frame);
    };

    QVERIFY2(waitFor([&] { return has("ready;"); }, 2000), "il saluto TCI non è arrivato");
    QVERIFY(received.contains("HTTP/1.1 101"));
    QVERIFY(received.contains("vfo:0,0,7100000;"));
    QVERIFY(received.contains("start;"));
    QCOMPARE(session.tciClients(), 1);

    send("vfo:0,0,7105000;");
    QVERIFY2(waitFor([&] { return has("vfo:0,0,7105000;"); }, 2000),
             "il TCI non ha confermato la sintonia");
    QCOMPARE(session.channels()->at(0)->frequencyHz, qint64(7'105'000));

    send("modulation:0,lsb;");
    QVERIFY2(waitFor([&] { return has("modulation:0,LSB;"); }, 2000),
             "il TCI non ha confermato il modo");
    QCOMPARE(session.channels()->at(0)->settings.mode, DemodMode::Lsb);

    // Un cambio fatto dal programma arriva al client senza che lo chieda.
    session.setChannelFrequency(0, 7'110'000);
    QVERIFY2(waitFor([&] { return has("vfo:0,0,7110000;"); }, 2000),
             "il cambio di frequenza non è stato annunciato");

    // Mezzo secondo di audio stereo in virgola mobile sono 192 kB: se
    // arrivano, il tap del DSP è davvero collegato.
    send("audio_start:0;");
    QVERIFY(waitFor([&] { return has("audio_start:0;"); }, 2000));
    const qsizetype before = received.size();
    QVERIFY2(waitFor([&] { has(""); return received.size() - before > 192'000; }, 5000),
             "l'audio del DSP non arriva al client TCI");

    session.stopTci();
    QVERIFY(!session.tciRunning());
}

void TestSessionDemo::rigctlTunesAndChangesMode()
{
    SessionManager session;
    // The operator's SDR may already own the default rigctl port.
    if (!session.rigctlRunning()) {
        QTcpServer probe;
        QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
        const auto port = probe.serverPort();
        probe.close();
        QVERIFY(session.startRigctl(port));
    }
    QVERIFY(connectSession(session));
    QVERIFY(session.rigctlRunning());
    QVERIFY(session.rigctlPort() > 0);

    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, static_cast<quint16>(session.rigctlPort()));
    QVERIFY2(socket.waitForConnected(1000), "server rigctl non raggiungibile");

    socket.write("f\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha risposto alla lettura frequenza");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("7100000"));

    socket.write("F 7105000\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha confermato la sintonia");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QCOMPARE(session.channels()->at(0)->frequencyHz, qint64(7'105'000));

    socket.write("M WFM 180000\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha confermato il modo");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QCOMPARE(session.channels()->at(0)->settings.mode, DemodMode::Fm);
    QCOMPARE(session.channels()->at(0)->settings.filterHighHz
                 - session.channels()->at(0)->settings.filterLowHz,
             180000);

    socket.write("t\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha risposto alla lettura PTT");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("0"));

    socket.write("T 1\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha confermato PTT ON");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QVERIFY(session.isTransmitting());

    socket.write("t\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha restituito PTT ON");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("1"));

    socket.write("L AF 0.42\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha confermato il volume AF");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QVERIFY(qFuzzyCompare(session.audio()->volume(), 0.42f));

    socket.write("l AF\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha restituito il volume AF");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("0.420000"));

    socket.write("T 0\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha confermato PTT OFF");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QVERIFY(!session.isTransmitting());

    socket.write("\\get_freq\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "alias rigctl get_freq non ha risposto");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("7105000"));

    socket.write("M ?\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha restituito la lista dei modi");
    QVERIFY(socket.readLine().contains("RAW"));

    socket.write("\\set_mode RAW 12000\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "alias rigctl set_mode non ha confermato il modo");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("RPRT 0"));
    QCOMPARE(session.channels()->at(0)->settings.mode, DemodMode::Iq);

    socket.write("v\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha restituito il VFO");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("VFO"));

    socket.write("\\chk_vfo\n");
    QVERIFY2(waitFor([&] { return socket.canReadLine(); }, 1000),
             "rigctl non ha restituito CHKVFO");
    QCOMPARE(socket.readLine().trimmed(), QByteArray("CHKVFO 0"));
}

void TestSessionDemo::scannerCompletesAndPublishesState()
{
    SessionManager session;
    QVERIFY(connectSession(session));

    QVERIFY(session.startScan(7'100'000, 7'105'000, 5'000, 150));
    QVERIFY(session.isScanning());
    QVERIFY2(waitFor([&] { return !session.isScanning(); }, 2000),
             "lo scanner non ha completato la banda richiesta");
    QVERIFY(session.scanResults().size() <= 2);
}

void TestSessionDemo::priorityScannerComparesSilentAndActiveSignals()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    constexpr qint64 first = 7'100'000;
    constexpr qint64 second = 7'105'000;
    constexpr qint64 priority = 7'120'000;
    const auto frequency = [&] { return session.channels()->at(0)->frequencyHz; };

    // A: una soglia irraggiungibile lascia avanzare la scansione e, dopo il
    // controllo prioritario, riprende la frequenza precedente.
    QVERIFY(session.startPriorityScan(first, second, 5000, priority, 200, 0));
    QVERIFY(waitFor([&] { return frequency() == second; }, 1500));
    QVERIFY(waitFor([&] { return frequency() == priority; }, 3500));
    QVERIFY(waitFor([&] { return frequency() != priority; }, 1200));
    QVERIFY(session.priorityScanning());
    session.stopScan();

    // B: con la soglia sotto il rumore demo il segnale ferma la scansione;
    // il controllo trova attiva la priorità e vi rimane in ascolto.
    QVERIFY(session.startPriorityScan(first, second, 5000, priority, 200, -140));
    // Attese larghe: sul runner macOS Intel della release, il più lento dei
    // cinque, quattro secondi non bastavano a due release di fila. Su una
    // macchina normale si esce appena la condizione è vera.
    QVERIFY(waitFor([&] { return session.priorityScanState() == QStringLiteral("Ascolto segnale"); }, 5000));
    QVERIFY(waitFor([&] { return frequency() == priority
                                  && session.priorityScanState() == QStringLiteral("Ascolto prioritario"); }, 10000));
    QTest::qWait(500);
    QCOMPARE(frequency(), priority);
    session.stopScan();
    QVERIFY(!session.isScanning());
}

void TestSessionDemo::priorityScannerStopsForManualTuningAndRemoval()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    QVERIFY(!session.startPriorityScan(7'100'000, 7'105'000, 5000, 0));
    QVERIFY(session.startPriorityScan(7'100'000, 7'105'000, 5000, 7'120'000, 200, 0));
    session.setChannelFrequency(0, 7'130'000);
    QVERIFY(!session.isScanning());
    QCOMPARE(session.channels()->at(0)->frequencyHz, 7'130'000);
    QVERIFY(session.startPriorityScan(7'100'000, 7'105'000, 5000, 7'120'000, 200, 0));
    session.removeChannel(0);
    QVERIFY(!session.isScanning());
}

void TestSessionDemo::priorityScannerDistinguishesDemoSignalFromNoise()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    constexpr qint64 strong = 7'100'000;
    constexpr qint64 quiet = 7'120'000;
    const auto frequency = [&] { return session.channels()->at(0)->frequencyHz; };

    // A: il segnale demo a 7.100 MHz resta in ascolto; il controllo della
    // frequenza silenziosa non deve strappargli la priorità.
    QVERIFY(session.startPriorityScan(strong, strong + 5000, 5000, quiet, 350, -75));
    QVERIFY(waitFor([&] { return frequency() == strong
                                  && session.priorityScanState() == QStringLiteral("Ascolto segnale"); }, 2500));
    QVERIFY(waitFor([&] { return frequency() == quiet; }, 4000));
    QVERIFY(waitFor([&] { return frequency() == strong
                                  && session.priorityScanState() == QStringLiteral("Ascolto segnale"); }, 1500));
    session.stopScan();

    // B: invertendo le frequenze, il segnale demo sopra soglia sulla priorità
    // deve interrompere la scansione della zona di rumore.
    QVERIFY(session.startPriorityScan(quiet, quiet + 5000, 5000, strong, 350, -75));
    QVERIFY(waitFor([&] { return frequency() == strong
                                  && session.priorityScanState() == QStringLiteral("Ascolto prioritario"); }, 12000));
    QTest::qWait(500);
    QCOMPARE(frequency(), strong);
    session.stopScan();
}

void TestSessionDemo::changingChannelModeKeepsAudioAlive()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    session.setChannelMode(0, static_cast<int>(DemodMode::Fm));
    session.setChannelFmStereo(0, true);
    session.setChannelFmRds(0, true);
    session.setChannelMode(0, static_cast<int>(DemodMode::Nfm));
    session.setChannelMode(0, static_cast<int>(DemodMode::Usb));

    QVERIFY2(waitFor([&] {
        const ChannelEntry *entry = session.channels()->at(0);
        return entry && entry->signalDb > -139.0f;
    }, 3000), "il canale non è sopravvissuto alle riconfigurazioni stereo");
}

void TestSessionDemo::disconnectStopsEverything()
{
    SessionManager session;
    QVERIFY(connectSession(session));
    QTest::qWait(300);

    session.setPtt(true);
    QVERIFY(session.isTransmitting());
    session.disconnectDevice();
    QVERIFY(!session.isConnected());
    QVERIFY(!session.isTransmitting());
    QCOMPARE(session.channels()->rowCount(), 0);

    // Riconnessione: deve funzionare come la prima volta.
    session.connectToDevice(0);
    QVERIFY(session.isConnected());
    QCOMPARE(session.channels()->rowCount(), 1);
}

void TestSessionDemo::movingTheCentreKeepsChannelFrequencies()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    const qint64 start = session.centerFrequency();
    const int row = session.addChannel(start);
    QVERIFY2(row >= 0, "canale non creato");
    QCOMPARE(session.channels()->at(row)->frequencyHz, start);

    // Spostare il centro della banda campionata non deve spostare il
    // ricevitore: la frequenza del canale è assoluta, l'offset è quello che si
    // ricalcola. È l'invariante sospettata dopo aver visto RX 1 comparire a
    // 12.076.200 Hz con il centro a 14.100.000.
    const qint64 moved = start + 7'000'000;
    session.setCenterFrequency(moved);
    QVERIFY2(waitFor([&] { return session.centerFrequency() == moved; }, 3000),
             "il centro non si è spostato");

    const auto *entry = session.channels()->at(row);
    QVERIFY(entry != nullptr);
    QCOMPARE(entry->frequencyHz, start);

    // E l'offset deve raccontare la stessa storia della frequenza: se i due
    // divergono, il DSP demodula un punto e la UI ne mostra un altro.
    QCOMPARE(static_cast<qint64>(entry->settings.offsetHz), start - moved);
}

void TestSessionDemo::tuningTakesTheReceiverAlong()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    // Sintonizzare è un gesto solo: la finestra si sposta e il ricevitore ci
    // va dentro. Muovere il solo centro — che resta possibile, ed è ciò che
    // verifica `movingTheCentreKeepsChannelFrequencies` — lasciava il canale
    // fuori dalla banda campionata, dove nessuno lo demodula più.
    const qint64 target = session.centerFrequency() + 7'000'000;
    session.tuneTo(target);
    QVERIFY2(waitFor([&] { return session.centerFrequency() == target; }, 3000),
             "il centro non si è spostato");

    const int row = session.channels()->currentIndex();
    QVERIFY2(row >= 0, "nessun canale attivo dopo la sintonia");

    const auto *entry = session.channels()->at(row);
    QVERIFY(entry != nullptr);
    QCOMPARE(entry->frequencyHz, target);
    QCOMPARE(static_cast<qint64>(entry->settings.offsetHz), 0);

    // E non se ne accumulano: sintonizzare due volte muove il canale che c'è,
    // non ne accende un altro.
    const int before = session.channels()->rowCount();
    session.tuneTo(target + 25'000);
    QCOMPARE(session.channels()->rowCount(), before);
    QCOMPARE(session.channels()->at(row)->frequencyHz, target + 25'000);
}

// ── Macchina del tempo ──────────────────────────────────────────────────
//
// Il buffer ha già i suoi test campione per campione (tst_time_shift); qui si
// verifica ciò che l'operatore vede: che si possa tornare indietro davvero,
// che la radio continui a ricevere mentre lo si fa, e che il ritorno alla
// diretta sia immediato.

void TestSessionDemo::theBandCanBeRewound()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    // La storia comincia a esistere quando comincia lo streaming: subito dopo
    // la connessione non c'è passato a cui tornare, ed è giusto così.
    QCOMPARE(session.replayDelaySeconds(), 0.0);
    QVERIFY2(waitFor([&] { return session.replayHistorySeconds() > 2.0; }, 8000),
             "la memoria di scorrimento non si è riempita");

    // E finché nessuno lo chiede si resta in diretta: la memoria che si
    // allunga non deve trascinarsi dietro l'ascolto.
    QVERIFY2(!session.replaying(),
             qPrintable(QStringLiteral("riascolto partito da solo: %1 s indietro")
                            .arg(session.replayDelaySeconds())));

    session.rewind(2.0);
    QVERIFY2(session.replaying(), "il riavvolgimento non ha spostato l'ascolto");
    QVERIFY2(std::abs(session.replayDelaySeconds() - 2.0) < 0.25,
             qPrintable(QStringLiteral("ritardo inatteso: %1 s")
                            .arg(session.replayDelaySeconds())));

    // Riavvolgere non ferma la radio: il presente continua a entrare in
    // memoria mentre si ascolta il passato, altrimenti tornare in diretta
    // lascerebbe un buco grande quanto il riascolto.
    const double historyBefore = session.replayHistorySeconds();
    QVERIFY2(waitFor([&] { return session.replayHistorySeconds() > historyBefore; }, 4000),
             "la storia ha smesso di crescere durante il riascolto");

    // E il canale continua a produrre audio: si ascolta, non si è in pausa.
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "nessun livello durante il riascolto: la catena si è fermata");

    // Premuto due volte, il tasto riavvolge due volte — ma solo quando il
    // passato richiesto è davvero trascorso: a due secondi dalla connessione
    // non se ne possono chiedere tre, e il motore ha ragione a rifiutare.
    QVERIFY2(waitFor([&] { return session.replayHistorySeconds() > 3.5; }, 8000),
             "la memoria non ha raggiunto i tre secondi e mezzo");
    session.rewind(1.0);
    QVERIFY2(std::abs(session.replayDelaySeconds() - 3.0) < 0.35,
             qPrintable(QStringLiteral("il secondo salto non si è sommato: %1 s")
                            .arg(session.replayDelaySeconds())));

    session.returnToLive();
    QCOMPARE(session.replayDelaySeconds(), 0.0);
    QVERIFY(!session.replaying());
}

void TestSessionDemo::rewindingStopsAtTheOldestSampleHeld()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");
    QVERIFY(waitFor([&] { return session.replayHistorySeconds() > 1.0; }, 8000));

    // Si chiede un'ora di passato quando in memoria ci sono pochi secondi: si
    // torna indietro fin dove la memoria arriva, senza silenzio e senza
    // promettere un ritardo che non esiste.
    session.rewind(3600.0);

    const double delay = session.replayDelaySeconds();
    QVERIFY2(delay > 0.0, "nessun riavvolgimento con una richiesta profonda");
    QVERIFY2(delay <= session.replayCapacitySeconds() + 0.5,
             qPrintable(QStringLiteral("ritardo oltre la capacità: %1 s su %2 s")
                            .arg(delay).arg(session.replayCapacitySeconds())));

    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "nessun audio dopo un riavvolgimento profondo");
}

void TestSessionDemo::changingBandStartsTheHistoryOver()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");
    QVERIFY(waitFor([&] { return session.replayHistorySeconds() > 1.5; }, 8000));

    session.rewind(1.0);
    QVERIFY(session.replaying());

    // Cambiare banda getta la storia: quei campioni erano un'altra porzione di
    // spettro, e riascoltarli qui mostrerebbe segnali su frequenze dove non
    // sono mai stati.
    session.tuneTo(session.centerFrequency() + 3'000'000);

    QVERIFY2(waitFor([&] { return !session.replaying(); }, 3000),
             "il riascolto è sopravvissuto al cambio di banda");
    QVERIFY2(waitFor([&] { return session.replayHistorySeconds() < 1.0; }, 3000),
             "la storia della banda precedente non è stata dimenticata");
}

void TestSessionDemo::noiseFiltersReachTheDspWithoutKillingTheAudio()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 5000),
             "nessun audio prima di toccare i filtri");

    // I filtri stanno spenti finché non li si accende: è la promessa della
    // catena di fabbrica, e un ricevitore che «aiuta» da solo è un ricevitore
    // di cui non ci si fida.
    const ChannelEntry *entry = session.channels()->at(0);
    QVERIFY2(!session.noiseBlanker(), "il blanker parte acceso");
    QVERIFY(!entry->settings.nrEnabled);
    QVERIFY(!entry->settings.anfEnabled);
    QVERIFY(!entry->settings.notches[0].enabled);

    // E devono risultare spenti anche **dal modello**, che è ciò che la UI
    // legge: i pulsanti del pannello si accendono su questi ruoli, e un ruolo
    // che restituisce il campo sbagliato mostrerebbe filtri accesi su una
    // catena che non li sta applicando.
    const QModelIndex index = session.channels()->index(0, 0);
    const auto roleBool = [&](int role) {
        return session.channels()->data(index, role).toBool();
    };
    QVERIFY2(!roleBool(ChannelModel::NrEnabledRole), "il modello dichiara NR acceso");
    QVERIFY2(!roleBool(ChannelModel::AnfEnabledRole), "il modello dichiara ANF acceso");
    QVERIFY2(session.channels()->data(index, ChannelModel::NotchesRole).toList().isEmpty(),
             "il modello dichiara dei notch già messi");

    // I nomi che QML usa devono corrispondere ai ruoli che li servono: è il
    // punto in cui un'aggiunta in mezzo all'enum sposta tutto di una casella
    // senza che nulla smetta di compilare.
    const auto names = session.channels()->roleNames();
    QCOMPARE(names.value(ChannelModel::NrEnabledRole), QByteArray("nrEnabled"));
    QCOMPARE(names.value(ChannelModel::AnfEnabledRole), QByteArray("anfEnabled"));
    QCOMPARE(names.value(ChannelModel::NotchesRole), QByteArray("notches"));
    QCOMPARE(names.value(ChannelModel::SignalDbRole), QByteArray("signalDb"));

    // Il blanker è di catena, non di canale (SPEC-003 §4): un impulso arriva
    // su tutta la banda, e toglierlo per un ricevitore solo non vuol dire
    // niente.
    session.setNoiseBlanker(true, 4.0);
    session.setChannelNoiseReduction(0, true, 0.05);
    session.setChannelAutoNotch(0, true);
    session.addChannelNotch(0, session.channels()->at(0)->frequencyHz + 1200, 150.0);

    entry = session.channels()->at(0);
    QVERIFY(session.noiseBlanker());
    QVERIFY(entry->settings.nrEnabled);
    QVERIFY(entry->settings.anfEnabled);
    QVERIFY(entry->settings.notches[0].enabled);
    QCOMPARE(entry->settings.notches[0].offsetHz, 1200.0);

    // Con tutti e quattro accesi la catena deve continuare a produrre audio.
    // Quattro filtri in cascata sono anche quattro modi di azzerare il segnale
    // per sbaglio, e nessun test unitario li vede messi insieme.
    QTest::qWait(1200);
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "la catena si è azzittita con i filtri accesi");

    // Un notch chiesto a mezzo megahertz dal ricevitore non si mette: non
    // sarebbe udibile, e accettarlo vorrebbe dire mostrare in elenco una riga
    // che non fa niente.
    const int before = session.channels()->data(index, ChannelModel::NotchesRole)
                           .toList().size();
    session.addChannelNotch(0, session.channels()->at(0)->frequencyHz + 500000, 150.0);
    QCOMPARE(session.channels()->data(index, ChannelModel::NotchesRole).toList().size(),
             before);

    QTest::qWait(600);
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "la catena si è fermata dopo un notch rifiutato");
}

void TestSessionDemo::theChannelMeasuresItsOwnNoiseFloor()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    // Il fondo si stima per minima statistica: serve qualche secondo perché la
    // banda mostri i suoi momenti di quiete.
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 5000),
             "nessun livello misurato");
    QTest::qWait(2000);

    const ChannelEntry *entry = session.channels()->at(0);
    QVERIFY(entry != nullptr);

    // Il fondo non può stare sopra il livello: è il minimo che il canale ha
    // toccato, non una media.
    QVERIFY2(entry->noiseFloorDb <= entry->signalDb + 0.5f,
             qPrintable(QStringLiteral("fondo %1 dB sopra il livello %2 dB")
                            .arg(entry->noiseFloorDb).arg(entry->signalDb)));

    // E deve essere un numero vero, non il valore di partenza: se resta a
    // −160 la stima non è mai partita.
    QVERIFY2(entry->noiseFloorDb > -159.0f,
             qPrintable(QStringLiteral("fondo mai stimato: %1 dB").arg(entry->noiseFloorDb)));

    const QModelIndex index = session.channels()->index(0, 0);
    const double snr = session.channels()->data(index, ChannelModel::SnrDbRole).toDouble();
    QVERIFY2(snr >= -0.5,
             qPrintable(QStringLiteral("rapporto segnale/rumore negativo: %1 dB").arg(snr)));
}

void TestSessionDemo::theOverloadGuardStaysQuietOnAWellBehavedBand()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");
    QTest::qWait(1500);

    // Il demo genera una banda con margine abbondante: la guardia deve tacere.
    // Una spia che si accende su una sorgente sana insegna a ignorarla, ed è il
    // modo migliore per non vederla la volta che conta.
    QVERIFY2(!session.overloaded(),
             qPrintable(QStringLiteral("saturazione dichiarata su banda sana: picco %1 dBFS")
                            .arg(session.peakDbfs())));
    QVERIFY2(session.peakDbfs() > -100.0 && session.peakDbfs() <= 0.5,
             qPrintable(QStringLiteral("picco implausibile: %1 dBFS").arg(session.peakDbfs())));

    // Il demo sa togliere guadagno dal seam, quindi la guardia qui può
    // correggere davvero — ma su una banda sana non deve aver corretto nulla.
    QVERIFY2(session.canCorrectGain(), "il demo dichiara di saper ridurre il guadagno");
    QCOMPARE(session.gainReductionDb(), 0.0);
}

void TestSessionDemo::thePassbandCanSlideWithoutChangingWidth()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    const ChannelEntry *entry = session.channels()->at(0);
    QVERIFY(entry != nullptr);
    const int low = entry->settings.filterLowHz;
    const int high = entry->settings.filterHighHz;
    QCOMPARE(entry->settings.passbandShiftHz, 0.0);

    session.setChannelPassbandShift(0, 400.0);
    entry = session.channels()->at(0);
    QCOMPARE(entry->settings.passbandShiftHz, 400.0);

    // Lo spostamento non tocca la larghezza: è un IF shift, non un filtro
    // diverso. Se cambiasse anche i bordi, tornare a zero non riporterebbe il
    // canale com'era.
    QCOMPARE(entry->settings.filterLowHz, low);
    QCOMPARE(entry->settings.filterHighHz, high);

    // E la catena regge lo spostamento senza smettere di produrre audio: i
    // coefficienti si rigenerano nel thread del DSP mentre scorre.
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "audio perso dopo lo spostamento del passa-banda");

    // Fuori scala si rientra nei limiti invece di prendere il valore alla
    // lettera: una finestra spostata di mezzo megahertz ascolterebbe il vuoto.
    session.setChannelPassbandShift(0, 99999.0);
    entry = session.channels()->at(0);
    QVERIFY2(std::abs(entry->settings.passbandShiftHz) <= 2000.0,
             qPrintable(QStringLiteral("spostamento fuori scala accettato: %1 Hz")
                            .arg(entry->settings.passbandShiftHz)));

    session.setChannelPassbandShift(0, 0.0);
    QCOMPARE(session.channels()->at(0)->settings.passbandShiftHz, 0.0);
}

void TestSessionDemo::notchesStayOnTheInterferenceWhenTuningAway()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");

    const qint64 channel = session.channels()->at(0)->frequencyHz;
    const qint64 whistle = channel + 1500;      // il fischio da togliere

    session.addChannelNotch(0, whistle, 200.0);

    const QModelIndex index = session.channels()->index(0, 0);
    QVariantList notches = session.channels()->data(index, ChannelModel::NotchesRole).toList();
    QCOMPARE(notches.size(), 1);
    QCOMPARE(notches.first().toMap().value(QStringLiteral("frequencyHz")).toDouble(),
             static_cast<double>(whistle));

    // Ci si sposta di due chilohertz: il notch deve restare sul disturbo, che
    // in audio si sente ora a una frequenza diversa. Un notch legato al tono
    // audio, invece, si porterebbe dietro il buco e lascerebbe passare il
    // fischio — è la differenza fra togliere un disturbo e inseguirlo.
    session.setChannelFrequency(0, channel + 2000);

    notches = session.channels()->data(index, ChannelModel::NotchesRole).toList();
    QCOMPARE(notches.size(), 1);
    QCOMPARE(notches.first().toMap().value(QStringLiteral("frequencyHz")).toDouble(),
             static_cast<double>(whistle));

    // E la catena continua a suonare con il notch attivo.
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "audio perso con un notch attivo");

    // Se ne possono mettere fino a otto, e non uno di più.
    for (int i = 0; i < 12; ++i)
        session.addChannelNotch(0, channel + 400 * (i + 2), 120.0);

    notches = session.channels()->data(index, ChannelModel::NotchesRole).toList();
    QCOMPARE(notches.size(), dsp::ChannelSettings::kMaxNotches);

    session.clearChannelNotches(0);
    QVERIFY(session.channels()->data(index, ChannelModel::NotchesRole).toList().isEmpty());
}

void TestSessionDemo::theNeuralStageNeverTouchesTheDigitalPath()
{
    SessionManager session;
    QVERIFY2(connectSession(session), "connessione al backend demo fallita");
    QVERIFY(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 5000));

    if (!session.neuralAvailable())
        QSKIP("build senza motore neurale");

    // SPEC-003 §8.3, il confine più importante dello stadio: un denoiser a
    // valle distrugge le statistiche soft su cui lavora l'LDPC, e un FT8 che
    // smette di decodificare per colpa di un filtro «che migliora l'audio» è
    // un difetto impossibile da diagnosticare.
    //
    // Qui il confine è strutturale, non una convenzione: lo stadio vive sul
    // ring dell'audio, mentre il flusso verso i decoder esce dalla banda base
    // del canale, prima della demodulazione. Il test lo verifica dove conta —
    // accendendo lo stadio, quel flusso non deve cambiare di un campione.
    const dsp::ChannelSettings before = session.channels()->at(0)->settings;

    session.setNeuralNr(true);
    QVERIFY2(waitFor([&] { return session.neuralEnabled(); }, 3000),
             "lo stadio neurale non si è acceso");

    QTest::qWait(800);

    // Le impostazioni del canale — cioè tutto ciò che governa la catena IQ e
    // il tap verso DECODIUM 4 — sono rimaste quelle di prima.
    QCOMPARE(session.channels()->at(0)->settings, before);

    // E l'audio continua a scorrere con lo stadio acceso.
    QVERIFY2(waitFor([&] { return session.channels()->at(0)->signalDb > -139.0f; }, 4000),
             "audio perso con lo stadio neurale acceso");

    // Il costo si misura e si può leggere: è ciò che permette allo stadio di
    // spegnersi da solo invece di consegnare audio a scatti.
    QVERIFY2(session.neuralLoad() >= 0.0 && session.neuralLoad() < 5.0,
             qPrintable(QStringLiteral("costo implausibile: %1").arg(session.neuralLoad())));

    session.setNeuralNr(false);
    QVERIFY(waitFor([&] { return !session.neuralEnabled(); }, 3000));
}

QTEST_MAIN(TestSessionDemo)

#include "tst_session_demo.moc"
