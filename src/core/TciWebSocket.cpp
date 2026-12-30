// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/TciWebSocket.h"

#include <QCryptographicHash>
#include <QHostAddress>
#include <QTcpSocket>
#include <QtEndian>

namespace dsdr::core {

namespace {

constexpr int kMaxHandshakeBytes = 16 * 1024;
constexpr qint64 kMaxMessageBytes = 8 * 1024 * 1024;
/// Oltre questa coda in uscita i blocchi binari si scartano: mezzo secondo
/// abbondante di audio stereo in virgola mobile.
constexpr qint64 kMaxPendingBytes = 512 * 1024;

constexpr quint8 kOpContinuation = 0x0;
constexpr quint8 kOpText = 0x1;
constexpr quint8 kOpBinary = 0x2;
constexpr quint8 kOpClose = 0x8;
constexpr quint8 kOpPing = 0x9;
constexpr quint8 kOpPong = 0xA;

} // namespace

TciWebSocket::TciWebSocket(QTcpSocket *socket, QObject *parent)
    : QObject(parent)
    , m_socket(socket)
{
    m_socket->setParent(this);
    // Preso adesso: a connessione chiusa il socket non lo sa più dire.
    m_peer = QStringLiteral("%1:%2").arg(m_socket->peerAddress().toString())
                 .arg(m_socket->peerPort());
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    connect(m_socket, &QTcpSocket::readyRead, this, &TciWebSocket::onReadyRead);
    connect(m_socket, &QTcpSocket::disconnected, this, [this] {
        if (m_state == State::Closed)
            return;
        m_state = State::Closed;
        emit closed();
    });
}

TciWebSocket::~TciWebSocket() = default;

QString TciWebSocket::peer() const
{
    return m_peer;
}

QByteArray TciWebSocket::acceptKey(const QByteArray &clientKey)
{
    static const QByteArray guid("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
    return QCryptographicHash::hash(clientKey.trimmed() + guid, QCryptographicHash::Sha1)
        .toBase64();
}

void TciWebSocket::sendText(const QString &text)
{
    if (m_state == State::Open)
        writeFrame(kOpText, text.toUtf8());
}

bool TciWebSocket::sendBinary(const QByteArray &data)
{
    if (m_state != State::Open)
        return false;
    if (m_socket->bytesToWrite() > kMaxPendingBytes)
        return false;
    writeFrame(kOpBinary, data);
    return true;
}

void TciWebSocket::close()
{
    if (m_state == State::Open)
        writeFrame(kOpClose, QByteArray());
    if (m_state != State::Closed)
        m_socket->disconnectFromHost();
}

void TciWebSocket::fail()
{
    m_buffer.clear();
    m_socket->abort();
    if (m_state != State::Closed) {
        m_state = State::Closed;
        emit closed();
    }
}

void TciWebSocket::onReadyRead()
{
    m_buffer.append(m_socket->readAll());
    if (m_state == State::Handshake && !readHandshake())
        return;
    while (m_state == State::Open && readFrame()) {
    }
}

bool TciWebSocket::readHandshake()
{
    const int end = m_buffer.indexOf("\r\n\r\n");
    if (end < 0) {
        if (m_buffer.size() > kMaxHandshakeBytes)
            fail();
        return false;
    }
    const QByteArray head = m_buffer.left(end);
    m_buffer.remove(0, end + 4);

    const QList<QByteArray> lines = head.split('\n');
    QByteArray key;
    bool upgrade = false;
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        const int colon = line.indexOf(':');
        if (colon < 0)
            continue;
        const QByteArray name = line.left(colon).trimmed().toLower();
        const QByteArray value = line.mid(colon + 1).trimmed();
        // Native TCI clients omit Origin. A web page must never acquire PTT.
        if (name == "origin") {
            m_socket->write("HTTP/1.1 403 Forbidden\r\nConnection: close\r\n"
                            "Content-Length: 0\r\n\r\n");
            m_socket->disconnectFromHost();
            return false;
        }
        if (name == "sec-websocket-key")
            key = value;
        else if (name == "upgrade" && value.toLower().contains("websocket"))
            upgrade = true;
    }

    if (lines.isEmpty() || !lines.first().startsWith("GET ") || !upgrade || key.isEmpty()) {
        m_socket->write("HTTP/1.1 400 Bad Request\r\n"
                        "Connection: close\r\n"
                        "Content-Length: 0\r\n\r\n");
        m_socket->disconnectFromHost();
        return false;
    }

    m_socket->write("HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: " + acceptKey(key) + "\r\n\r\n");
    m_state = State::Open;
    emit opened();
    return m_state == State::Open;
}

bool TciWebSocket::readFrame()
{
    if (m_buffer.size() < 2)
        return false;
    const auto *p = reinterpret_cast<const uchar *>(m_buffer.constData());
    const bool fin = (p[0] & 0x80) != 0;
    const quint8 opcode = p[0] & 0x0F;
    const bool masked = (p[1] & 0x80) != 0;
    quint64 length = p[1] & 0x7F;
    int offset = 2;
    if (length == 126) {
        if (m_buffer.size() < 4)
            return false;
        length = qFromBigEndian<quint16>(p + 2);
        offset = 4;
    } else if (length == 127) {
        if (m_buffer.size() < 10)
            return false;
        length = qFromBigEndian<quint64>(p + 2);
        offset = 10;
    }
    if (length > static_cast<quint64>(kMaxMessageBytes)) {
        fail();
        return false;
    }
    const int maskBytes = masked ? 4 : 0;
    const qint64 total = offset + maskBytes + static_cast<qint64>(length);
    if (m_buffer.size() < total)
        return false;

    QByteArray payload = m_buffer.mid(offset + maskBytes, static_cast<int>(length));
    if (masked) {
        const uchar mask[4] = {p[offset], p[offset + 1], p[offset + 2], p[offset + 3]};
        auto *d = reinterpret_cast<uchar *>(payload.data());
        for (int i = 0; i < payload.size(); ++i)
            d[i] ^= mask[i & 3];
    }
    m_buffer.remove(0, static_cast<int>(total));

    switch (opcode) {
    case kOpPing:
        writeFrame(kOpPong, payload);
        return true;
    case kOpPong:
        return true;
    case kOpClose:
        writeFrame(kOpClose, payload.left(2));
        m_socket->disconnectFromHost();
        return false;
    case kOpText:
    case kOpBinary:
        m_messageOpcode = opcode;
        m_message = payload;
        break;
    case kOpContinuation:
        if (m_messageOpcode == 0) {
            fail();
            return false;
        }
        if (m_message.size() + payload.size() > kMaxMessageBytes) {
            fail();
            return false;
        }
        m_message.append(payload);
        break;
    default:
        fail();
        return false;
    }

    if (fin) {
        const quint8 kind = m_messageOpcode;
        const QByteArray message = m_message;
        m_messageOpcode = 0;
        m_message.clear();
        if (kind == kOpText)
            emit textReceived(QString::fromUtf8(message));
        else
            emit binaryReceived(message);
    }
    return m_state == State::Open;
}

void TciWebSocket::writeFrame(quint8 opcode, const QByteArray &payload)
{
    QByteArray header;
    header.reserve(10);
    header.append(static_cast<char>(0x80 | opcode));
    const quint64 length = static_cast<quint64>(payload.size());
    if (length < 126) {
        header.append(static_cast<char>(length));
    } else if (length <= 0xFFFF) {
        header.append(static_cast<char>(126));
        uchar be[2];
        qToBigEndian<quint16>(static_cast<quint16>(length), be);
        header.append(reinterpret_cast<const char *>(be), 2);
    } else {
        header.append(static_cast<char>(127));
        uchar be[8];
        qToBigEndian<quint64>(length, be);
        header.append(reinterpret_cast<const char *>(be), 8);
    }
    m_socket->write(header);
    if (!payload.isEmpty())
        m_socket->write(payload);
}

} // namespace dsdr::core
