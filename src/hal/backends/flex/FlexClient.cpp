// SPDX-License-Identifier: GPL-3.0-or-later
#include "hal/backends/flex/FlexClient.h"

#include "hal/HalLog.h"
#include "hal/backends/flex/FlexProtocol.h"

#include <QHostAddress>
#include <QStringList>

namespace dsdr::hal::flex {

namespace {

/// La risposta a `info` è una lista separata da virgole, con i valori fra
/// virgolette: `model="FLEX-6600",chassis_serial="…",name="Shack",…`.
QMap<QString, QString> parseInfoReply(const QString &body)
{
    QMap<QString, QString> fields;
    for (const QString &token : body.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const int eq = token.indexOf(QLatin1Char('='));
        if (eq <= 0)
            continue;
        QString value = token.mid(eq + 1).trimmed();
        if (value.size() >= 2 && value.startsWith(QLatin1Char('"')) && value.endsWith(QLatin1Char('"')))
            value = value.mid(1, value.size() - 2);
        fields.insert(token.left(eq).trimmed(), value);
    }
    return fields;
}

} // namespace

FlexClient::FlexClient(QObject *parent)
    : QObject(parent)
{
    // Mai GUI: una sonda non prende un posto MultiFlex.
    m_api.setRole(FlexApiClient::Role::Bound);

    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] {
        if (m_api.isConnected() || m_api.state() == LinkState::Handshaking)
            return;
        m_api.disconnectFromRadio();
        emit failed(tr("Nessuna risposta da %1 sulla porta dei comandi").arg(m_address));
    });

    connect(&m_api, &FlexApiClient::connected, this, [this] {
        m_timeout.stop();
        qCInfo(dsdrHal) << "flex: sonda collegata a" << m_address
                        << "versione" << m_api.radioVersion();
        emit connected();
        // Il modello non sta negli stati della radio: lo dice `info`.
        m_api.send(QStringLiteral("info"), [this](int code, const QString &body) {
            if (code == 0)
                noteFields(parseInfoReply(body));
        });
    });
    connect(&m_api, &FlexApiClient::disconnected, this, &FlexClient::disconnected);
    connect(&m_api, &FlexApiClient::errorOccurred, this, [this](const QString &message) {
        if (m_api.state() == LinkState::Failed || m_api.state() == LinkState::Connecting) {
            m_timeout.stop();
            emit failed(message);
        }
    });
    connect(&m_api, &FlexApiClient::statusReceived, this, &FlexClient::onStatus);
}

FlexClient::~FlexClient()
{
    disconnectFrom();
}

void FlexClient::connectTo(const QString &address, int timeoutMs)
{
    m_address = address;
    m_radio.clear();
    m_slices.clear();
    m_lastSummary.clear();

    QString host = address.trimmed();
    quint16 port = 4992;
    const int colon = host.lastIndexOf(QLatin1Char(':'));
    if (colon > 0) {
        bool ok = false;
        const uint p = host.mid(colon + 1).toUInt(&ok);
        if (ok && p > 0 && p < 65536) {
            port = static_cast<quint16>(p);
            host = host.left(colon);
        }
    }
    const QHostAddress ip(host);
    if (ip.isNull() || ip.protocol() != QAbstractSocket::IPv4Protocol) {
        emit failed(tr("Indirizzo non valido: %1").arg(address));
        return;
    }
    m_timeout.start(timeoutMs);
    m_api.connectToHost(ip, port);
}

void FlexClient::disconnectFrom()
{
    m_timeout.stop();
    if (m_api.isConnected())
        m_api.closeAfterReplies(300);
    else
        m_api.disconnectFromRadio();
}

QStringList FlexClient::slices() const
{
    QStringList list = m_slices.values();
    list.sort();
    return list;
}

void FlexClient::onStatus(const QString &object, const QMap<QString, QString> &kvs)
{
    if (object == QLatin1String("radio")) {
        noteFields(kvs);
        return;
    }
    if (object.startsWith(QLatin1String("slice "))) {
        const QString index = object.mid(6);
        if (kvs.value(QStringLiteral("in_use")) == QLatin1String("0")) {
            m_slices.remove(index);
            return;
        }
        const QString frequency = kvs.value(QStringLiteral("RF_frequency"));
        const QString mode = kvs.value(QStringLiteral("mode"));
        if (!frequency.isEmpty())
            m_slices.insert(index, QStringLiteral("%1 MHz %2").arg(frequency, mode).trimmed());
    }
}

void FlexClient::noteFields(const QMap<QString, QString> &fields)
{
    for (auto it = fields.constBegin(); it != fields.constEnd(); ++it)
        m_radio.insert(it.key(), it.value());
    // `info` chiama "name" quello che gli stati chiamano "nickname".
    if (!m_radio.contains(QStringLiteral("nickname")) && m_radio.contains(QStringLiteral("name")))
        m_radio.insert(QStringLiteral("nickname"), m_radio.value(QStringLiteral("name")));

    const QString summary = describeRadio(m_radio);
    if (!summary.isEmpty() && summary != m_lastSummary) {
        m_lastSummary = summary;
        emit described(summary);
    }
}

} // namespace dsdr::hal::flex
