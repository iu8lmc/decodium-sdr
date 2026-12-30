// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/TciServer.h"

#include "core/TciWebSocket.h"

#include <QLoggingCategory>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <cmath>
#include <QtEndian>
#include <cstring>

Q_DECLARE_LOGGING_CATEGORY(dsdrCore)

namespace dsdr::core {

namespace {

/// Poco più di un secondo di stereo: se il thread dell'interfaccia resta
/// fermo più di così l'audio salta, ma non cresce una latenza senza fine.
constexpr std::size_t kRingSamples = 1u << 17;
constexpr int kAudioPumpMs = 10;
constexpr int kTickMs = 100;
constexpr int kMinBlockFrames = 100;
constexpr int kMaxBlockFrames = 2048;

QString boolText(bool value)
{
    return value ? QStringLiteral("true") : QStringLiteral("false");
}

} // namespace

TciServer::TciServer(TciRadio *radio, QObject *parent)
    : QObject(parent)
    , m_radio(radio)
    , m_ring(kRingSamples)
{
    m_scratch.resize(kRingSamples);
    m_clock.start();

    m_audioTimer.setInterval(kAudioPumpMs);
    m_audioTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_audioTimer, &QTimer::timeout, this, &TciServer::pumpAudio);

    m_tickTimer.setInterval(kTickMs);
    connect(&m_tickTimer, &QTimer::timeout, this, &TciServer::tick);
}

TciServer::~TciServer()
{
    stop();
}

bool TciServer::start(const QHostAddress &address, const QList<quint16> &ports)
{
    stop();
    for (const quint16 port : ports) {
        auto *server = new QTcpServer(this);
        if (!server->listen(address, port)) {
            qCWarning(dsdrCore) << "TCI: impossibile aprire la porta" << port
                                << server->errorString();
            delete server;
            continue;
        }
        connect(server, &QTcpServer::newConnection, this,
                [this, server] { onNewConnection(server); });
        m_servers.append(server);
        qCInfo(dsdrCore).noquote()
            << QStringLiteral("TCI: server in ascolto su ws://%1:%2")
                   .arg(server->serverAddress().toString())
                   .arg(server->serverPort());
    }
    emit changed();
    return !m_servers.isEmpty();
}

void TciServer::stop()
{
    if (m_servers.isEmpty() && m_clients.isEmpty())
        return;
    m_audioWanted.store(false, std::memory_order_release);
    m_audioTimer.stop();
    m_tickTimer.stop();
    const QList<Client> clients = m_clients;
    m_clients.clear();
    for (const Client &client : clients) {
        releasePttOf(client);
        client.socket->disconnect(this);
        client.socket->close();
        client.socket->deleteLater();
    }
    for (QTcpServer *server : std::as_const(m_servers)) {
        server->close();
        server->deleteLater();
    }
    m_servers.clear();
    m_haveLast = false;
    qCInfo(dsdrCore) << "TCI: server arrestato";
    emit changed();
}

QList<int> TciServer::ports() const
{
    QList<int> out;
    for (const QTcpServer *server : m_servers)
        out.append(server->serverPort());
    return out;
}

int TciServer::clientCount() const
{
    int count = 0;
    for (const Client &client : m_clients) {
        if (client.socket->isOpen())
            ++count;
    }
    return count;
}

void TciServer::feedMix(const float *stereo, std::size_t frames) noexcept
{
    if (!m_audioWanted.load(std::memory_order_acquire))
        return;
    // Ring pieno: il consumatore è fermo. Si perde il blocco nuovo, e chi
    // ascolta sente un salto invece di un ritardo che si accumula.
    m_ring.write(stereo, frames * 2);
}

// ── Connessioni ─────────────────────────────────────────────────────────

void TciServer::onNewConnection(QTcpServer *server)
{
    while (server->hasPendingConnections()) {
        QTcpSocket *tcp = server->nextPendingConnection();
        if (m_clients.size() >= kMaxClients) {
            qCWarning(dsdrCore) << "TCI: troppi client, rifiuto" << tcp->peerAddress();
            tcp->abort();
            tcp->deleteLater();
            continue;
        }
        auto *socket = new TciWebSocket(tcp, this);
        Client client;
        client.socket = socket;
        m_clients.append(client);
        connect(socket, &TciWebSocket::opened, this, [this, socket] { onClientOpened(socket); });
        connect(socket, &TciWebSocket::binaryReceived, this,
                [this, socket](const QByteArray &frame) {
                    if (auto *client = clientFor(socket))
                        acceptAudio(*client, frame);
                });
        connect(socket, &TciWebSocket::textReceived, this,
                [this, socket](const QString &text) { onText(socket, text); });
        // In coda: la chiusura può arrivare mentre si sta scorrendo l'elenco
        // dei client per un annuncio.
        connect(socket, &TciWebSocket::closed, this,
                [this, socket] { onClientClosed(socket); }, Qt::QueuedConnection);
    }
}

TciServer::Client *TciServer::clientFor(TciWebSocket *socket)
{
    for (Client &client : m_clients) {
        if (client.socket == socket)
            return &client;
    }
    return nullptr;
}

void TciServer::onClientOpened(TciWebSocket *socket)
{
    Client *client = clientFor(socket);
    if (!client)
        return;
    qCInfo(dsdrCore) << "TCI: client collegato da" << socket->peer();
    // Prima si allinea lo stato annunciato: chi entra adesso lo riceve tutto
    // dal saluto, e gli altri non devono vedersi ripetere niente.
    broadcastChanges();
    sendGreeting(*client);
    updateTimers();
    emit changed();
}

void TciServer::onClientClosed(TciWebSocket *socket)
{
    for (int i = 0; i < m_clients.size(); ++i) {
        if (m_clients.at(i).socket != socket)
            continue;
        qCInfo(dsdrCore) << "TCI: client scollegato" << socket->peer();
        const Client gone = m_clients.takeAt(i);
        releasePttOf(gone);
        broadcastChanges();
        socket->deleteLater();
        break;
    }
    updateTimers();
    emit changed();
}

void TciServer::releasePttOf(const Client &client)
{
    // Chi ha messo la radio in trasmissione e poi sparisce — programma
    // chiuso, rete caduta — non la può più riportare in ricezione. Lo si fa
    // per lui: una portante dimenticata in aria è il guasto peggiore che un
    // server di controllo possa lasciarsi dietro.
    if (!client.keyed || (!client.tx && !m_radio->tciState().transmitting))
        return;
    qCWarning(dsdrCore) << "TCI: il client che trasmetteva non c'è più, si torna in ricezione";
    m_radio->tciSetPtt(false);
}

void TciServer::updateTimers()
{
    bool anyOpen = false;
    bool anyAudio = false;
    for (const Client &client : std::as_const(m_clients)) {
        anyOpen = anyOpen || client.socket->isOpen();
        anyAudio = anyAudio || (client.socket->isOpen() && client.audio);
    }

    if (anyOpen && !m_tickTimer.isActive())
        m_tickTimer.start();
    else if (!anyOpen)
        m_tickTimer.stop();

    if (anyAudio && !m_audioTimer.isActive()) {
        // Quello che è rimasto nel ring è audio di prima: non si consegna.
        m_ring.clear();
        m_audioWanted.store(true, std::memory_order_release);
        m_audioTimer.start();
    } else if (!anyAudio && m_audioTimer.isActive()) {
        m_audioWanted.store(false, std::memory_order_release);
        m_audioTimer.stop();
    }
}

// ── Righe di stato ──────────────────────────────────────────────────────

QString TciServer::ddsLine(const TciRadio::State &s)
{
    return QStringLiteral("dds:0,%1;").arg(s.ddsHz);
}

QString TciServer::vfoLine(const TciRadio::State &s)
{
    return QStringLiteral("vfo:0,0,%1;").arg(s.vfoHz);
}

QString TciServer::ifLine(const TciRadio::State &s)
{
    return QStringLiteral("if:0,0,%1;").arg(s.vfoHz - s.ddsHz);
}

QString TciServer::modeLine(const TciRadio::State &s)
{
    return QStringLiteral("modulation:0,%1;").arg(tci::modeName(s.mode));
}

QString TciServer::filterLine(const TciRadio::State &s)
{
    return QStringLiteral("rx_filter_band:0,%1,%2;").arg(s.filterLowHz).arg(s.filterHighHz);
}

QString TciServer::trxLine(const TciRadio::State &s)
{
    return QStringLiteral("trx:0,%1;").arg(boolText(s.transmitting));
}

QString TciServer::driveLine(const TciRadio::State &s)
{
    return QStringLiteral("drive:0,%1;").arg(s.drivePercent);
}

QString TciServer::limitsLine(const TciRadio::State &s)
{
    // Senza limiti dichiarati se ne danno di larghi: un client che riceve
    // `0,0` conclude che non può sintonizzare niente.
    const qint64 low = s.minHz > 0 ? s.minHz : 0;
    const qint64 high = s.maxHz > 0 ? s.maxHz : 6'000'000'000LL;
    return QStringLiteral("vfo_limits:%1,%2;").arg(low).arg(high);
}

void TciServer::sendGreeting(Client &client)
{
    const TciRadio::State s = m_radio->tciState();
    const int half = s.sampleRate > 0.0 ? static_cast<int>(s.sampleRate / 2.0) : 24000;
    const QStringList lines = {
        QStringLiteral("protocol:ExpertSDR3,2.0;"),
        QStringLiteral("device:DecodiumSDR;"),
        QStringLiteral("receive_only:%1;").arg(boolText(!s.canTransmit)),
        QStringLiteral("trx_count:1;"),
        QStringLiteral("channels_count:1;"),
        limitsLine(s),
        QStringLiteral("if_limits:%1,%2;").arg(-half).arg(half),
        QStringLiteral("modulations_list:%1;").arg(tci::modulationsList()),
        QStringLiteral("iq_samplerate:48000;"),
        QStringLiteral("audio_samplerate:%1;").arg(kAudioRate),
        ddsLine(s),
        ifLine(s),
        vfoLine(s),
        modeLine(s),
        filterLine(s),
        QStringLiteral("rx_enable:0,true;"),
        QStringLiteral("rx_channel_enable:0,0,true;"),
        QStringLiteral("split_enable:0,false;"),
        QStringLiteral("tx_enable:0,%1;").arg(boolText(s.canTransmit)),
        trxLine(s),
        QStringLiteral("tune:0,false;"),
        driveLine(s),
        s.running ? QStringLiteral("start;") : QStringLiteral("stop;"),
        QStringLiteral("ready;"),
    };
    for (const QString &line : lines)
        client.socket->sendText(line);
}

void TciServer::broadcast(const QString &line)
{
    for (const Client &client : std::as_const(m_clients)) {
        if (client.socket->isOpen())
            client.socket->sendText(line);
    }
}

unsigned TciServer::broadcastChanges()
{
    const TciRadio::State s = m_radio->tciState();
    if (!m_haveLast) {
        m_last = s;
        m_haveLast = true;
        return ChangedNone;
    }

    unsigned changed = ChangedNone;
    if (s.canTransmit != m_last.canTransmit) {
        broadcast(QStringLiteral("receive_only:%1;").arg(boolText(!s.canTransmit)));
        broadcast(QStringLiteral("tx_enable:0,%1;").arg(boolText(s.canTransmit)));
    }
    if (s.minHz != m_last.minHz || s.maxHz != m_last.maxHz)
        broadcast(limitsLine(s));
    if (s.ddsHz != m_last.ddsHz) {
        broadcast(ddsLine(s));
        changed |= ChangedDds;
    }
    if (s.vfoHz != m_last.vfoHz) {
        broadcast(vfoLine(s));
        changed |= ChangedVfo;
    }
    if (changed & (ChangedDds | ChangedVfo))
        broadcast(ifLine(s));
    if (s.mode != m_last.mode) {
        broadcast(modeLine(s));
        changed |= ChangedMode;
    }
    if (s.filterLowHz != m_last.filterLowHz || s.filterHighHz != m_last.filterHighHz) {
        broadcast(filterLine(s));
        changed |= ChangedFilter;
    }
    if (s.transmitting != m_last.transmitting) {
        broadcast(trxLine(s));
        changed |= ChangedTrx;
    }
    if (s.drivePercent != m_last.drivePercent) {
        broadcast(driveLine(s));
        changed |= ChangedDrive;
    }
    if (s.running != m_last.running) {
        broadcast(s.running ? QStringLiteral("start;") : QStringLiteral("stop;"));
        changed |= ChangedPower;
    }
    m_last = s;
    return changed;
}

void TciServer::syncState()
{
    if (!m_clients.isEmpty())
        broadcastChanges();
}

void TciServer::tick()
{
    broadcastChanges();

    const qint64 now = m_clock.elapsed();
    const TciRadio::State &s = m_last;
    for (Client &client : m_clients) {
        if (!client.rxSensors || !client.socket->isOpen())
            continue;
        if (now - client.lastSensorsMs < client.sensorsMs)
            continue;
        client.lastSensorsMs = now;
        // La lettura è in dBFS: senza una calibrazione dell'ingresso non c'è
        // un dBm vero da dare, e il numero vale come confronto, non come
        // misura.
        const QString level = QString::number(std::clamp(s.signalDb, -160.0, 0.0), 'f', 1);
        client.socket->sendText(QStringLiteral("rx_channel_sensors:0,0,%1;").arg(level));
        client.socket->sendText(QStringLiteral("rx_sensors:0,%1;").arg(level));
    }
}

// ── Comandi ─────────────────────────────────────────────────────────────

void TciServer::onText(TciWebSocket *socket, const QString &text)
{
    const QList<tci::Command> commands = tci::parseCommands(text);
    for (const tci::Command &command : commands) {
        Client *client = clientFor(socket);
        if (!client)
            return;
        handleCommand(*client, command);
    }
}

void TciServer::handleCommand(Client &client, const tci::Command &command)
{
    const QString &name = command.name;
    const QStringList &args = command.args;
    const auto arg = [&args](int index) { return args.value(index); };
    const auto reply = [&client](const QString &line) { client.socket->sendText(line); };
    // Il primo argomento di quasi tutti i comandi è il ricetrasmettitore: ne
    // abbiamo uno solo, lo zero.
    const bool trxZero = args.isEmpty() || arg(0) == QLatin1String("0");

    // Chi chiede di cambiare qualcosa aspetta di rivederselo dire. Se il
    // cambio è avvenuto lo annuncia `broadcastChanges` a tutti; se non è
    // avvenuto (valore uguale, o rifiutato) lo si ripete solo a chi ha
    // chiesto, altrimenti resterebbe ad aspettare.
    const auto settle = [this, &reply](unsigned bit, QString (*line)(const TciRadio::State &)) {
        const unsigned changed = broadcastChanges();
        if (!(changed & bit))
            reply(line(m_last));
    };

    if (name == QLatin1String("vfo")) {
        if (!trxZero)
            return;
        const bool channelZero = arg(1) == QLatin1String("0");
        if (args.size() >= 3 && channelZero) {
            bool ok = false;
            const qint64 hz = static_cast<qint64>(arg(2).toDouble(&ok));
            if (ok && hz > 0)
                m_radio->tciSetVfo(hz);
        }
        if (channelZero) {
            settle(ChangedVfo, &TciServer::vfoLine);
        } else {
            // Un secondo VFO non c'è: a chi lo chiede si dice dov'è il primo.
            broadcastChanges();
            reply(QStringLiteral("vfo:0,%1,%2;").arg(arg(1)).arg(m_last.vfoHz));
        }
        return;
    }

    if (name == QLatin1String("dds")) {
        if (!trxZero)
            return;
        if (args.size() >= 2) {
            bool ok = false;
            const qint64 hz = static_cast<qint64>(arg(1).toDouble(&ok));
            if (ok && hz > 0)
                m_radio->tciSetDds(hz);
        }
        settle(ChangedDds, &TciServer::ddsLine);
        return;
    }

    if (name == QLatin1String("if")) {
        if (!trxZero || arg(1) != QLatin1String("0"))
            return;
        if (args.size() >= 3) {
            bool ok = false;
            const qint64 offset = static_cast<qint64>(arg(2).toDouble(&ok));
            if (ok)
                m_radio->tciSetVfo(m_radio->tciState().ddsHz + offset);
        }
        const unsigned changed = broadcastChanges();
        if (!(changed & (ChangedVfo | ChangedDds)))
            reply(ifLine(m_last));
        return;
    }

    if (name == QLatin1String("modulation")) {
        if (!trxZero)
            return;
        if (args.size() >= 2) {
            DemodMode mode = DemodMode::Usb;
            // Un modo che non abbiamo resta senza risposta, ed è voluto: c'è
            // chi, vedendosi rispondere un modo diverso da quello chiesto, lo
            // richiede subito — e a ogni risposta di nuovo, senza fine.
            if (!tci::modeFromName(args.last(), mode))
                return;
            m_radio->tciSetMode(mode);
        }
        settle(ChangedMode, &TciServer::modeLine);
        return;
    }

    if (name == QLatin1String("rx_filter_band")) {
        if (!trxZero)
            return;
        if (args.size() >= 3) {
            bool okLow = false;
            bool okHigh = false;
            const int low = arg(1).toInt(&okLow);
            const int high = arg(2).toInt(&okHigh);
            if (okLow && okHigh && low < high)
                m_radio->tciSetFilter(low, high);
        }
        settle(ChangedFilter, &TciServer::filterLine);
        return;
    }

    if (name == QLatin1String("trx")) {
        if (!trxZero)
            return;
        if (args.size() < 2) {
            broadcastChanges();
            reply(trxLine(m_last));
            return;
        }
        bool transmit = false;
        if (!tci::parseBool(arg(1), transmit))
            return;
        const bool digital = arg(2).compare(QLatin1String("tci"), Qt::CaseInsensitive) == 0;
        for (const Client &other : std::as_const(m_clients)) {
            if (&other != &client && other.keyed) {
                reply(trxLine(m_radio->tciState()));
                return;
            }
        }
        if (transmit && client.keyed) {
            reply(trxLine(m_radio->tciState()));
            return;
        }
        bool accepted = false;
        if (transmit && digital) {
            const auto state = m_radio->tciState();
            if (client.audio && state.running && state.canTransmit && !state.transmitting) {
                auto buffer = std::make_shared<dsp::SpscRing<float>>(16384);
                accepted = m_radio->tciStartAudio(buffer);
                if (accepted) {
                    client.tx = buffer;
                    client.lastAudioMs = m_clock.elapsed();
                    client.nextRequestMs = client.lastAudioMs - 20;
                }
            }
        } else {
            client.tx.reset();
            accepted = m_radio->tciSetPtt(transmit);
        }
        client.keyed = transmit && accepted;
        const unsigned changed = broadcastChanges();
        // Accettato ma non ancora avvenuto: si tace, e lo dirà il prossimo
        // giro. Ripetere adesso lo stato vecchio farebbe credere al client
        // che la richiesta sia stata respinta.
        if (!(changed & ChangedTrx) && (!accepted || m_last.transmitting == transmit))
            reply(trxLine(m_last));
        return;
    }

    if (name == QLatin1String("drive")) {
        // Protocollo 2.0: `drive:trx,valore;` imposta, `drive:trx;` chiede.
        if (args.size() >= 2) {
            bool ok = false;
            const int percent = static_cast<int>(std::lround(arg(1).toDouble(&ok)));
            if (ok)
                m_radio->tciSetDrive(std::clamp(percent, 0, 100));
        }
        settle(ChangedDrive, &TciServer::driveLine);
        return;
    }

    if (name == QLatin1String("split_enable")) {
        reply(QStringLiteral("split_enable:0,false;"));
        return;
    }
    if (name == QLatin1String("rx_enable")) {
        reply(QStringLiteral("rx_enable:%1,%2;").arg(trxZero ? QStringLiteral("0") : arg(0))
                  .arg(boolText(trxZero)));
        return;
    }
    if (name == QLatin1String("rx_channel_enable")) {
        const bool first = trxZero && arg(1) == QLatin1String("0");
        reply(QStringLiteral("rx_channel_enable:%1,%2,%3;")
                  .arg(arg(0).isEmpty() ? QStringLiteral("0") : arg(0))
                  .arg(arg(1).isEmpty() ? QStringLiteral("0") : arg(1))
                  .arg(boolText(first)));
        return;
    }
    if (name == QLatin1String("tune")) {
        reply(QStringLiteral("tune:0,false;"));
        return;
    }
    if (name == QLatin1String("start") || name == QLatin1String("stop")) {
        // Aprire o chiudere la radio resta un gesto di chi sta davanti al
        // programma: al client si dice come stanno le cose.
        broadcastChanges();
        reply(m_last.running ? QStringLiteral("start;") : QStringLiteral("stop;"));
        return;
    }

    // ── Audio ───────────────────────────────────────────────────────────
    if (name == QLatin1String("audio_samplerate")) {
        reply(QStringLiteral("audio_samplerate:%1;").arg(kAudioRate));
        return;
    }
    if (name == QLatin1String("audio_stream_sample_type")) {
        tci::SampleType type = client.format;
        if (tci::sampleTypeFromName(arg(0), type))
            client.format = type;
        reply(QStringLiteral("audio_stream_sample_type:%1;").arg(tci::sampleTypeName(client.format)));
        return;
    }
    if (name == QLatin1String("audio_stream_channels")) {
        const int channels = arg(0).toInt();
        if (channels == 1 || channels == 2)
            client.channels = channels;
        reply(QStringLiteral("audio_stream_channels:%1;").arg(client.channels));
        return;
    }
    if (name == QLatin1String("audio_stream_samples")) {
        bool ok = false;
        const int frames = arg(0).toInt(&ok);
        if (ok)
            client.blockFrames = std::clamp(frames, kMinBlockFrames, kMaxBlockFrames);
        reply(QStringLiteral("audio_stream_samples:%1;").arg(client.blockFrames));
        return;
    }
    if (name == QLatin1String("tx_stream_audio_buffering")) {
        reply(QStringLiteral("tx_stream_audio_buffering:%1;").arg(arg(0)));
        return;
    }
    if (name == QLatin1String("audio_start")) {
        if (!trxZero)
            return;
        client.audio = true;
        client.pending.clear();
        updateTimers();
        reply(QStringLiteral("audio_start:0;"));
        return;
    }
    if (name == QLatin1String("audio_stop")) {
        if (!trxZero)
            return;
        if (client.tx)
            stopAudioTx(client);
        client.audio = false;
        client.pending.clear();
        updateTimers();
        reply(QStringLiteral("audio_stop:0;"));
        return;
    }

    // ── IQ: non ancora ──────────────────────────────────────────────────
    if (name == QLatin1String("iq_samplerate")) {
        reply(QStringLiteral("iq_samplerate:48000;"));
        return;
    }
    if (name == QLatin1String("iq_start") || name == QLatin1String("iq_stop")) {
        reply(QStringLiteral("iq_stop:%1;").arg(arg(0).isEmpty() ? QStringLiteral("0") : arg(0)));
        return;
    }

    // ── Letture ─────────────────────────────────────────────────────────
    if (name == QLatin1String("rx_smeter")) {
        if (!trxZero)
            return;
        broadcastChanges();
        const TciRadio::State s = m_radio->tciState();
        reply(QStringLiteral("rx_smeter:0,%1,%2;")
                  .arg(arg(1).isEmpty() ? QStringLiteral("0") : arg(1))
                  .arg(static_cast<int>(std::lround(std::clamp(s.signalDb, -160.0, 0.0)))));
        return;
    }
    if (name == QLatin1String("rx_sensors_enable")) {
        bool enabled = false;
        if (!tci::parseBool(arg(0), enabled))
            return;
        client.rxSensors = enabled;
        bool ok = false;
        const int interval = arg(1).toInt(&ok);
        if (ok)
            client.sensorsMs = std::clamp(interval, 30, 1000);
        // Subito la prima lettura, senza aspettare un intervallo intero.
        client.lastSensorsMs = m_clock.elapsed() - client.sensorsMs;
        return;
    }

    // Tutto il resto (spot, cw_*, volume, tx_sensors_enable…) si lascia
    // cadere in silenzio: sono comandi che non hanno un corrispettivo qui, e
    // rispondere con un valore inventato sarebbe peggio di non rispondere.
}

// ── Audio ───────────────────────────────────────────────────────────────

void TciServer::stopAudioTx(Client &client)
{
    client.tx.reset();
    client.keyed = false;
    m_radio->tciSetPtt(false);
    broadcastChanges();
}

void TciServer::acceptAudio(Client &client, const QByteArray &frame)
{
    if (!client.tx || frame.size() < tci::kStreamHeaderBytes)
        return;
    const auto *data = reinterpret_cast<const uchar *>(frame.constData());
    const auto field = [data](int index) { return qFromLittleEndian<quint32>(data + 4 * index); };
    const quint32 count = field(5);
    const quint32 channels = field(7);
    if (field(0) != 0 || field(1) != kAudioRate || field(2) > 3 || field(3) != 0
        || field(6) != quint32(tci::StreamType::TxAudio)
        || (channels != 1 && channels != 2) || !count || count > 8192 || count % channels)
        return;
    const auto format = static_cast<tci::SampleType>(field(2));
    const int width = tci::bytesPerSample(format);
    if (frame.size() != tci::kStreamHeaderBytes + int(count) * width
        || client.tx->space() < count / channels)
        return;

    const uchar *p = data + tci::kStreamHeaderBytes;
    for (quint32 i = 0; i < count; ++i, p += width) {
        float value = 0;
        switch (format) {
        case tci::SampleType::Float32: {
            const auto bits = qFromLittleEndian<quint32>(p);
            std::memcpy(&value, &bits, sizeof(value));
            if (!std::isfinite(value))
                return;
            break;
        }
        case tci::SampleType::Int16:
            value = qFromLittleEndian<qint16>(p) / 32768.0f;
            break;
        case tci::SampleType::Int24:
            value = (int(p[0]) + int(p[1]) * 256 + (int(p[2]) - (p[2] >= 128 ? 256 : 0)) * 65536)
                    / 8388608.0f;
            break;
        case tci::SampleType::Int32:
            value = float(qFromLittleEndian<qint32>(p)) / 2147483648.0f;
            break;
        }
        value = std::clamp(value, -1.0f, 1.0f);
        if (channels == 1 || i % 2 == 0)
            m_scratch[i / channels] = value;
        else
            m_scratch[i / channels] = (m_scratch[i / channels] + value) * 0.5f;
    }
    client.tx->write(m_scratch.data(), count / channels);
    client.lastAudioMs = m_clock.elapsed();
}

void TciServer::pumpAudio()
{
    const auto now = m_clock.elapsed();
    for (Client &client : m_clients) {
        if (!client.tx)
            continue;
        const auto state = m_radio->tciState();
        if (!state.running || !state.canTransmit || now - client.lastAudioMs >= 750) {
            stopAudioTx(client);
            continue;
        }
        // 960 mono frames per 20 ms. Request a small initial reserve for jitter.
        if (now >= client.nextRequestMs && client.tx->available() < 3840) {
            const auto count = quint32(960 * client.channels);
            auto request = tci::streamFrame(0, kAudioRate, client.format,
                tci::StreamType::TxChrono, client.channels, nullptr, 0);
            qToLittleEndian<quint32>(count, request.data() + 20);
            if (client.socket->sendBinary(request))
                client.nextRequestMs = std::max(now - 20, client.nextRequestMs) + 20;
        }
    }
    const std::size_t available = std::min(m_ring.available(), m_scratch.size()) & ~std::size_t(1);
    if (available == 0)
        return;
    const std::size_t got = m_ring.read(m_scratch.data(), available);
    if (got < 2)
        return;

    for (Client &client : m_clients) {
        if (!client.audio || !client.socket->isOpen())
            continue;
        client.pending.insert(client.pending.end(), m_scratch.begin(),
                              m_scratch.begin() + static_cast<std::ptrdiff_t>(got));

        const std::size_t blockStereo = static_cast<std::size_t>(client.blockFrames) * 2;
        std::size_t offset = 0;
        while (client.pending.size() - offset >= blockStereo) {
            const float *block = client.pending.data() + offset;
            QByteArray frame;
            if (client.channels == 2) {
                frame = tci::streamFrame(0, kAudioRate, client.format, tci::StreamType::RxAudio,
                                         2, block, static_cast<quint32>(blockStereo));
            } else {
                std::vector<float> mono(static_cast<std::size_t>(client.blockFrames));
                for (std::size_t i = 0; i < mono.size(); ++i)
                    mono[i] = 0.5f * (block[2 * i] + block[2 * i + 1]);
                frame = tci::streamFrame(0, kAudioRate, client.format, tci::StreamType::RxAudio,
                                         1, mono.data(), static_cast<quint32>(mono.size()));
            }
            client.socket->sendBinary(frame);
            offset += blockStereo;
        }
        if (offset > 0) {
            client.pending.erase(client.pending.begin(),
                                 client.pending.begin() + static_cast<std::ptrdiff_t>(offset));
        }
    }
}

} // namespace dsdr::core
