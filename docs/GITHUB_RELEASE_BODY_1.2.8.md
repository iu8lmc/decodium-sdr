# DECODIUM SDR 1.2.8 «Hertz»

## Italiano

Dopo Goldsmith viene la H. Heinrich **Hertz**, fra il 1886 e il 1888, costruì
sullo stesso tavolo un trasmettitore a scintilla e l'anello che ne riceveva le
onde: la prima volta che onde radio furono prodotte e ricevute di proposito.
Questa è la release in cui DECODIUM SDR si collega a una FlexRadio in tutte e
due le direzioni.

È la prima release pubblicata qui dopo la 1.2.5 «Goldsmith», e comprende anche
le 1.2.6 e 1.2.7 di elisir80, uscite là con il nome «Baird».

### FlexRadio: collegamento e gestione da Decodium 4.0

Il backend `flex` ora usa il codice FlexRadio di Decodium 4.0, provato su una
FLEX-8600 vera fra il 28 e il 30 novembre 2026.

- **Rilevamento**: le radio in rete compaiono da sole nell'elenco, dagli
  annunci su UDP 4992. Per una radio che gli annunci non raggiungono basta
  `DSDR_FLEX_ADDRESS=<ip>`.
- **Collegamento**: DECODIUM SDR si lega a SmartSDR da client secondario, quindi
  non occupa un posto MultiFlex. Ping ogni 5 s, e se la connessione cade
  riprova da solo.
- **Trasmissione DAX**: l'audio va alla radio sulla porta 4991, nella forma di
  nDAX e al ritmo della radio. Il flusso DAX si prende solo al PTT e alla
  chiusura torna com'era.
- **PTT**: si rilascia dopo la coda dell'audio. Una guardia lo rilascia se per
  6 s non arriva voce, e un watchdog dopo 120 s. Se la radio torna in
  ricezione da sola, il PTT scende anche qui, e all'uscita `xmit 0` aspetta la
  conferma della radio.
- **Pannello FlexRadio**: modo e antenne della slice, potenza e potenza di
  accordo, livello DAX, profilo TX, ATU, misure in trasmissione e Tuner Genius
  XL.
- **Registro**: il dialogo con la radio si scrive in `decodium-sdr-flex.log`.

> **Da provare su una radio vera:** la ricezione **DAX IQ** (lo spettro e
> l'audio da IQ della Flex). In Decodium 4.0 non era mai servita: qui è
> scritta sui comandi dell'API SmartSDR e provata contro una radio finta, non
> contro una FLEX. Chi ha una Flex e la prova, ci dica com'è
> andata. Dettagli in `docs/backends/flex.md`.

### Dalle 1.2.6 e 1.2.7 (elisir80)

- **Profilo CAT RTL-SDR**: la porta seriale scelta si dichiara da sola al
  backend, senza dover premere «SALVA PROFILO CAT».
- **Decoder di ricezione**, attivabili uno per uno: ADS-B, APRS, POCSAG, AIS;
  e, sperimentali, ACARS e VDL Mode 2, NAVTEX e DSC, VOR e SELCAL.
- Analisi delle registrazioni IQ, segnali sintetici per prove ripetibili, e
  chiusura dei decoder più robusta.

Il VOR è sperimentale e **non va usato per la navigazione**. Nessuna di
queste funzioni è uno strumento per la sicurezza della vita umana.

### Pacchetti

- **Windows x64**: installer (NSIS o Inno Setup) e ZIP portable. Da questa
  versione il pacchetto si costruisce su MSYS2 UCRT64 con Qt 6.12, perché
  MSYS2 non pubblica più Qt Multimedia per MINGW64.
- **macOS**: DMG per Apple Silicon e per Intel, firmati ad-hoc ma non con
  Developer ID né notarizzati: Gatekeeper può chiedere una conferma esplicita
  al primo avvio.
- **Linux**: AppImage x86-64 e ARM64.

## English (United Kingdom)

After Goldsmith comes H. Between 1886 and 1888 Heinrich **Hertz** built a
spark transmitter and the loop that received its waves on the same bench: the
first time radio waves were produced and received on purpose. This is the
release in which DECODIUM SDR connects to a FlexRadio in both directions.

It is the first release published here since 1.2.5 «Goldsmith», and it also
includes elisir80's 1.2.6 and 1.2.7, released there under the name «Baird».

### FlexRadio: connection and control from Decodium 4.0

The `flex` backend now uses the FlexRadio code from Decodium 4.0, tested on a
real FLEX-8600 between 28 and 30 November 2026.

- **Discovery**: radios on the network appear in the list on their own, from
  their UDP 4992 announcements. For a radio whose announcements do not reach
  you, set `DSDR_FLEX_ADDRESS=<ip>`.
- **Connection**: DECODIUM SDR binds to SmartSDR as a secondary client, so it
  does not take a MultiFlex seat. It pings every 5 s and reconnects on its own
  if the link drops.
- **DAX transmit**: audio goes to the radio on port 4991, in nDAX form and at
  the radio's pace. The DAX stream is taken only on PTT and handed back on
  close.
- **PTT**: released after the audio tail. A guard releases it when no voice
  arrives for 6 s, and a watchdog after 120 s. If the radio returns to receive
  by itself, our PTT drops too, and on exit `xmit 0` waits for the radio to
  confirm.
- **FlexRadio panel**: slice mode and antennas, RF and tune power, DAX level,
  TX profile, ATU, transmit meters and the Tuner Genius XL.
- **Log**: the conversation with the radio is written to
  `decodium-sdr-flex.log`.

> **Still to be tried on a real radio:** **DAX IQ** reception (spectrum and
> audio from the Flex's IQ). Decodium 4.0 never used it: here it is written on the
> SmartSDR API commands and has been tested against a simulated radio, not a
> FLEX. If you own a Flex and try it, please tell us how it went.
> Details in `docs/backends/flex.md`.

### From 1.2.6 and 1.2.7 (elisir80)

- **RTL-SDR CAT profile**: the selected serial port is passed to the backend
  automatically, without having to press «SALVA PROFILO CAT».
- **Receive decoders**, each enabled separately: ADS-B, APRS, POCSAG, AIS;
  and, experimental, ACARS and VDL Mode 2, NAVTEX and DSC, VOR and SELCAL.
- IQ recording analysis, synthetic signals for repeatable tests, and sturdier
  decoder shutdown.

VOR is experimental and **must not be used for navigation**. None of these
functions is safety-of-life equipment.

### Packages

- **Windows x64**: installer (NSIS or Inno Setup) and portable ZIP. From this
  version the package is built on MSYS2 UCRT64 with Qt 6.12, because MSYS2 no
  longer publishes Qt Multimedia for MINGW64.
- **macOS**: DMG for Apple Silicon and for Intel, signed ad hoc but neither
  Developer ID signed nor notarised: Gatekeeper may ask for an explicit
  confirmation on first launch.
- **Linux**: AppImage for x86-64 and ARM64.
