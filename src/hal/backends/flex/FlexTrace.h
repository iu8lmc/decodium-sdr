// SPDX-License-Identifier: GPL-3.0-or-later
//
// Origine: Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon),
// src/net/flex/FlexTrace.h al commit a28f0551 — GPL-3.0, stesso autore (IU8LMC).
// Codice provato su una FLEX-8600 vera fra il 28 e il 30/11/2026.
// Modifiche per DECODIUM SDR: namespace dsdr::hal::flex, include del progetto, file di registro decodium-sdr-flex*.log.
//
// FlexRadio nativo: il registro del dialogo con la radio.
//
// Viene da DecoRTTY. Ogni comando che parte, ogni riga che torna e ogni
// decisione presa per conto nostro finiscono in un file di testo con l'ora al
// millesimo, `decodium-sdr-flex.log` nella cartella dati dell'utente. La prima
// prova su una radio vera sara' a casa di qualcun altro, in una sessione che
// non si ripete: senza registro se ne torna con un ricordo ("non si sentiva
// niente"), con il registro con un posto dove guardare.
//
// Il file si apre alla prima riga, cioe' solo se il FlexRadio si usa davvero, e
// si tronca a ogni avvio. Arrivato a 4 MB tiene l'inizio della sessione (il
// collegamento) e prosegue in `decodium-sdr-flex-recent.log`, che a sua volta a 4 MB
// diventa `decodium-sdr-flex-recent.old.log` e ricomincia: un problema arriva di
// solito dopo ore, e le righe che lo spiegano sono le ultime.
#pragma once

#include <QFile>
#include <QMutex>
#include <QString>
#include <QTextStream>

namespace dsdr::hal::flex {

class FlexTrace {
public:
    static FlexTrace& instance();

    void sent(const QString& command);
    void received(const QString& line);
    void note(const QString& text);

    QString path() const { return m_path; }
    // La cartella dei registri: da mandare tutti i decodium-sdr-flex*.log.
    QString folder() const;

private:
    FlexTrace();
    ~FlexTrace();
    FlexTrace(const FlexTrace&)            = delete;
    FlexTrace& operator=(const FlexTrace&) = delete;

    void write(QChar mark, const QString& text);
    bool openLocked(const QString& path, const QString& headline);
    void rotateLocked();

    static constexpr qint64 kMaxBytes = 4 * 1024 * 1024;

    QMutex      m_mutex;   // il thread che trasmette scrive anche lui
    QFile       m_file;
    QTextStream m_out;
    QString     m_path;
    qint64      m_written{0};
    bool        m_inRecent{false};   // si sta scrivendo nel file delle righe recenti
};

inline void traceSent(const QString& command)  { FlexTrace::instance().sent(command); }
inline void traceRecv(const QString& line)     { FlexTrace::instance().received(line); }
inline void traceNote(const QString& text)     { FlexTrace::instance().note(text); }

} // namespace dsdr::hal::flex
