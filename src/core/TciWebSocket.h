// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — un capo di WebSocket, dal lato del server.
//
// Il TCI viaggia su WebSocket (RFC 6455). Di quel protocollo qui c'è solo la
// parte che serve a un server senza estensioni: la stretta di mano HTTP, i
// frame di testo e binari, la frammentazione, ping/pong e la chiusura. È
// scritto sopra QTcpSocket invece di aggiungere il modulo Qt WebSockets: un
// modulo in più sono cinque pacchetti da rifare, e quello che serve sta in
// duecento righe.
#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>

class QTcpSocket;

namespace dsdr::core {

class TciWebSocket : public QObject
{
    Q_OBJECT

public:
    /// Prende possesso del socket.
    explicit TciWebSocket(QTcpSocket *socket, QObject *parent = nullptr);
    ~TciWebSocket() override;

    bool isOpen() const { return m_state == State::Open; }
    QString peer() const;

    void sendText(const QString &text);
    /// `false` se il client è rimasto indietro e il blocco è stato scartato:
    /// l'audio non si accoda senza fine dietro a chi non legge.
    bool sendBinary(const QByteArray &data);
    void close();

    /// La risposta `Sec-WebSocket-Accept` a una chiave. Pubblica per le prove.
    static QByteArray acceptKey(const QByteArray &clientKey);

signals:
    void opened();
    void textReceived(const QString &text);
    void binaryReceived(const QByteArray &data);
    void closed();

private:
    enum class State { Handshake, Open, Closed };

    void onReadyRead();
    bool readHandshake();
    bool readFrame();
    void writeFrame(quint8 opcode, const QByteArray &payload);
    void fail();

    QTcpSocket *m_socket = nullptr;
    State m_state = State::Handshake;
    QString m_peer;
    QByteArray m_buffer;
    QByteArray m_message;       ///< messaggio frammentato in arrivo
    quint8 m_messageOpcode = 0;
};

} // namespace dsdr::core
