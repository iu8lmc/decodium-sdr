// SPDX-License-Identifier: GPL-3.0-or-later
// DECODIUM SDR — «Interroga»: chi è il FlexRadio che si è annunciato.
//
// La sonda del RadioScout. Apre il canale di comando, si fa dire dalla radio
// versione, soprannome, nominativo e fette aperte, e se ne va: il rilevamento
// dice «c'è», questa dice «ci parlo».
//
// Il collegamento è quello di Decodium 4.0 (`FlexApiClient`), provato su una
// radio vera, nel ruolo di **client secondario**: si lega alla stazione GUI se
// c'è, e non si registra mai come GUI. Una sonda non deve occupare uno dei posti
// MultiFlex che la radio concede, né cambiare qualcosa a SmartSDR che gira
// accanto. Prima di questa revisione la sonda non chiedeva gli stati alla
// radio (`sub radio all`) e aspettava che arrivassero da soli.
#pragma once

#include "hal/backends/flex/FlexApiClient.h"

#include <QMap>
#include <QObject>
#include <QString>
#include <QTimer>

namespace dsdr::hal::flex {

class FlexClient : public QObject
{
    Q_OBJECT

public:
    explicit FlexClient(QObject *parent = nullptr);
    ~FlexClient() override;

    /// `address` è un IPv4, con ":porta" se non è la 4992.
    void connectTo(const QString &address, int timeoutMs = 4000);
    void disconnectFrom();
    bool isConnected() const { return m_api.isConnected(); }

    QString version() const { return m_api.radioVersion(); }

    /// Quello che la radio ha detto di sé.
    QMap<QString, QString> radioFields() const { return m_radio; }
    QStringList slices() const;

signals:
    void connected();
    void disconnected();
    void failed(const QString &reason);

    /// La radio ha detto qualcosa di sé: modello, soprannome, nominativo.
    void described(const QString &summary);

private:
    void onStatus(const QString &object, const QMap<QString, QString> &kvs);
    void noteFields(const QMap<QString, QString> &fields);

    FlexApiClient m_api;
    QTimer m_timeout;
    QString m_address;
    QMap<QString, QString> m_radio;
    QMap<QString, QString> m_slices;
    QString m_lastSummary;
};

} // namespace dsdr::hal::flex
