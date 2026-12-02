# FlexRadio serie 6000 e 8000 — a che punto siamo

**Collegamento e gestione della radio vengono da Decodium 4.0, dove sono stati
provati su una FLEX-8600 vera fra il 28 e il 30 novembre 2026. Il flusso DAX IQ,
che è la parte di DECODIUM SDR, non è ancora stato provato su una radio vera.**
Le due cose stanno insieme, e vanno lette insieme.

Il codice di Decodium 4.0 (github.com/iu8lmc/Decodium-4.0-Core-Shannon,
`src/net/flex/` al commit `a28f0551`) è dello stesso autore e sotto la stessa
licenza GPL-3.0. Ogni file portato lo dice nella sua intestazione, con le
modifiche fatte per entrare qui.

## Che cosa viene da Decodium 4.0, e perché conta

Una radio vera ha corretto in tre giorni cose che le fonti pubbliche non
dicevano. Erano sbagliate anche qui:

| | Prima | Adesso |
|---|---|---|
| porta dei pacchetti di trasmissione | 4993 | **4991** — mandati alla 4993 partono senza errori e nessuno li ascolta |
| forma del pacchetto di trasmissione | senza timestamp, classe ricavata dai bit (`0x03E0`) | quella di nDAX: IF Data con flusso, timestamp a conteggio di campioni, classe `0x03E3` |
| campo «canali» nel codice di classe | `11` = IQ | `01` = IQ (complesso), `11` = due canali reali: è la lettura che torna con tutti i codici di FlexLib (`0x02E3`–`0x02E6` il DAX IQ, `0x03E3` l'audio DAX), e con quella di prima **ogni pacchetto DAX IQ con quei codici sarebbe stato scartato come illeggibile** |
| ritmo della trasmissione | un timer del thread dell'interfaccia ogni 5 ms | un thread suo, 128 campioni ogni 5,33 ms, timer di precisione, 30 ms di riserva |
| sorgente di trasmissione | non toccata: la radio trasmetteva il microfono | `transmit set dax=1` al PTT, rimessa com'era alla chiusura |
| un altro programma DAX (SmartSDR DAX) | ignorato | `stream set tx=1` prende la trasmissione e la rende alla chiusura; segnalato una volta |
| slice | nessuna: la trasmissione andava dove la radio era messa | si usa quella attiva o in trasmissione di SmartSDR, `slice tune … autopan=1` |
| SmartSDR aperto accanto | nessuna registrazione e nessuna iscrizione: la radio non raccontava né slice né stato | ci si lega alla sua stazione da client secondario (`client bind`), che non costa un posto MultiFlex, e ci si iscrive a tutto |
| rilevamento | nessuno: un Flex trovato restava «non apribile» | gli annunci su UDP 4992, una radio per riga nell'elenco del backend |
| uscita in trasmissione | `xmit 0` scritto e la connessione chiusa subito | `xmit 0` e i comandi di chiusura **confermati dalla radio** prima di andarsene, anche all'uscita del programma |

Le parti portate:

```
FlexApiClient     il canale dei comandi: stretta di mano, ruolo, ping ogni 5 s,
                  iscrizioni, risposte attese, chiusura dopo le risposte
FlexDiscovery     gli annunci su UDP 4992
FlexVita          VITA-49 letto per lo standard, i pacchetti di trasmissione
FlexVitaStream    la socket dei dati e il thread della trasmissione
FlexNativeSend    l'invio dalla socket nativa e l'attesa di precisione
FlexRadioControls potenza, ATU, profili, antenne, modo, meter di trasmissione
TunerGeniusLink   il Tuner Genius XL della stazione (protocollo suo, TCP 9010)
FlexTrace         il registro del dialogo con la radio
FlexBackend       la slice, la trasmissione DAX, il PTT e le sue guardie
```

## Il collegamento

Ci si presenta come `DecodiumSDR`. Con una stazione GUI già collegata (SmartSDR,
Maestro) ci si lega a lei come client secondario: le slice che si vedono sono
quelle che l'operatore vede, e non si occupa uno dei posti MultiFlex. Se in due
secondi non se ne fa viva nessuna, la radio è libera e si prende il ruolo GUI.

La radio lascia cadere un client che non sente: si manda `ping` ogni cinque
secondi. Se il collegamento cade lo si riprova ogni cinque secondi; il primo
collegamento che non riesce, invece, è un errore — l'indirizzo è sbagliato o la
radio è spenta, e riprovare in silenzio lascerebbe l'operatore ad aspettare.

## La slice

Si usa quella attiva di SmartSDR, o quella che trasmette, o quella scelta nel
pannello. Senza slice per quattro secondi, con una stazione GUI si chiede di
aprirne una in SmartSDR (e si riceve lo stesso dal panadapter che c'è).

### Da soli, senza SmartSDR

Una radio a cui non è collegato nessuno non ha né panadapter né slice: il
ricevitore ce lo si apre. Se gli annunci della radio dicono che non c'è nessuna
stazione GUI ci si registra subito (`client gui`), senza i due secondi di
attesa. Poi, 0,8 s dopo gli abbonamenti (il tempo di sentire un panadapter che
la radio ci avesse tenuto da parte):

1. `display panafall create x=… y=…` — il panadapter, che di norma arriva con
   la sua slice;
2. se la slice non è arrivata, `slice create pan=<pan> freq=<centro> mode=USB`
   (`slice create` senza panadapter e frequenza non basta);
3. se la slice non è quella di trasmissione, `slice set <n> tx=1`;
4. la sequenza del DAX IQ, come sotto.

Slice e panadapter di un'altra stazione (MultiFlex) non si toccano: da soli si
guardano solo quelli con il nostro `client_handle`.

Dopo `client udpport` si bussa alla radio dalla porta dati (un byte alla 4992 e
alla 4993, ogni mezzo secondo finché non arriva un campione, al più dieci
secondi): apre la strada nel firewall di questa macchina, ed è quello che fanno
i client che lavorano da soli sulle FLEX-8000.

Fonti (fatti di protocollo, nessun codice copiato): FlexLib 4.1.5 (`Radio.cs`,
`Panadapter.cs`, `DAXIQStream.cs`, `VitaIFDataPacket.cs`), AetherSDR
(github.com/aethersdr/AetherSDR), wiki `flexradio/smartsdr-api-docs`.

La frequenza di trasmissione è quella della slice: `setTxFrequency` la
sintonizza con `autopan=1`. Senza autopan, alla prima prova (cambio banda da 20
a 80 m) la slice è uscita dal panadapter e la radio ha smesso di dire la
frequenza.

## La ricezione: il DAX IQ — da provare su una radio vera

Lo spettro e la demodulazione sono di DECODIUM SDR, quindi dalla radio si prende
l'IQ del panadapter e non l'audio della slice. La sequenza è scritta nella forma
dei flussi DAX che la FLEX-8600 ha accettato (`stream create type=dax_rx
dax_channel=…`), che è quella di FlexLib dalla versione 3:

```
client udpport <porta>
display pan set <pan> daxiq_channel=<n>
stream create type=dax_iq daxiq_channel=<n>
stream set <flusso> daxiq_rate=<24000|48000|96000|192000>
```

Se la radio rifiuta un passo si prova una volta la forma che DECODIUM SDR usava
prima (`stream create daxiq=<n> ip=… port=…`, `dax iq s <n> pan=… daxiq_rate=…`),
e `flex.status` dice quale delle due è passata. Se dopo tre secondi non arriva
niente, il backend lo dice nominando le due cause: il firewall, o una sequenza
diversa per questo firmware.

Il panadapter è quello della slice. Se è di SmartSDR lo spettro parte dal suo
centro invece di spostarglielo, lo segue quando l'operatore lo muove, e alla
chiusura gli si rimette il canale DAX IQ che aveva. Se è nostro, lo si toglie.

I campioni del DAX IQ sono l'eccezione del protocollo: float32 **little-endian**
in scala ±32768, mentre tutto il resto del VITA-49 della radio è in ordine di
rete. Fino alla 1.2.9 compresa si leggevano big-endian: numeri denormalizzati, cioè uno
spettro piatto e nessun audio senza alcun errore — quello che si è visto alla
prima prova su una FLEX-8400.

La velocità la dice il pacchetto (i bit bassi della classe): se non è quella
chiesta, il DSP passa a quella che arriva.

## La trasmissione

```
stream create type=dax_tx          all'apertura: il flusso, che non cambia niente
slice set <s> tx=1                 al PTT, se la slice in uso non trasmette
transmit set dax=1                 al PTT: l'audio viene da noi, non dal microfono
stream set <flusso> tx=1           al PTT: la trasmissione DAX è nostra
xmit 1 / xmit 0
```

La voce del motore TX (48 kHz) passa da un passa-basso a 24 kHz e parte in
pacchetti da 128 campioni, duplicati sui due canali, al ritmo della radio. Il
livello è regolabile (`Livello DAX`, di partenza metà): a fondo scala l'ALC del
Flex comprime e sporca la trasmissione.

Il PTT ha tre guardie:

- **il rilascio aspetta la coda**: esce al più quello che sta nei 60 ms dopo il
  rilascio, poi `xmit 0`; se la coda non si svuota in un secondo e mezzo, si
  rilascia lo stesso;
- **senza voce dal motore per sei secondi** il PTT si rilascia da sé, e lo dice;
- **il guinzaglio**: dopo due minuti senza che nessuno abbia chiuso, si chiude.

E se la radio torna in ricezione da sé (il suo timeout, o l'operatore in
SmartSDR) il PTT di DECODIUM SDR scende con lei invece di restare «su».

## Il pannello

`FlexDevicePanel` mostra il collegamento, il flusso IQ, e i controlli che
contano per un client che demodula da sé: canale DAX IQ, slice preferita,
antenne, WNB, modo della slice (che decide come va in aria la voce), potenza,
potenza di accordo, livello DAX, profilo TX, compressore e processore, ATU, le
misure mentre si trasmette, e il Tuner Genius XL. Filtri, AGC e riduzioni di
rumore della slice non ci sono: riguardano l'audio della slice, che qui non si
ascolta.

## Rilevamento e indirizzi

Il backend ascolta gli annunci su UDP 4992 per due secondi e mezzo e mette in
elenco ogni radio sentita. Due variabili d'ambiente:

- `DSDR_FLEX_ADDRESS=indirizzo[:porta]` — una radio che gli annunci non
  raggiungono (VPN, rete instradata), o una radio simulata;
- `DSDR_FLEX_NO_DISCOVERY=1` — non ascolta. La conformance suite la usa:
  apre il primo device di ogni backend e ci prova il PTT, e nessuno deve poter
  mandare in aria il Flex di casa lanciando i test.

Per vedere l'applicazione collegarsi senza un Flex c'è la radio finta delle
prove, da lanciare a mano (si costruisce con i test):

```sh
./build/bin/flex_fake_radio --host 127.0.0.2
DSDR_FLEX_ADDRESS=127.0.0.2 ./build/bin/decodium-sdr --backend flex --auto-connect
```

Un indirizzo di loopback diverso da 127.0.0.1 tiene le porte vere lontane da un
SmartSDR o da un'altra radio finta sulla stessa macchina. Manda DAX IQ con tre
portanti e risponde a slice, controlli e trasmissione; non dice niente di come
si comporti una radio vera.

## Diagnosi

Il registro del dialogo con la radio è `decodium-sdr-flex.log` nella cartella
dati dell'utente: ogni comando, ogni riga che torna, ogni decisione presa, con
l'ora al millesimo. A 4 MB tiene l'inizio e continua in
`decodium-sdr-flex-recent.log`. Per la prima prova su una radio vera è la cosa
da riportare.

- `flex.status`: collegamento, slice, passo del DAX IQ, panadapter, pacchetti
  arrivati e persi, flussi, PTT, livello DAX, percorso del registro;
- `flex.send {command}`: una riga a mano sul canale di comando, senza
  ricompilare;
- `flex.controls`, `flex.controls.*`, `flex.tuner`, `flex.tuner.*`: il pannello.

## Che cosa è verificato e che cosa no

Verificato senza radio, contro una radio finta che risponde come la FLEX-8600
(`tst_flex_backend`): legame a SmartSDR, sequenza del DAX IQ e forma
precedente, campioni nel ring, centro del panadapter, trasmissione alla porta
dati al ritmo della radio con il tono che passa, guardie del PTT, chiusura che
rende la radio com'era. I pacchetti, le righe e i codici di classe hanno i loro
test (`tst_flex_protocol`), i controlli e il Tuner Genius XL i loro, portati da
Decodium 4.0 (`tst_flex_controls`, `tst_tunergenius`).

Verificato su una radio vera, in Decodium 4.0: tutto il collegamento e la
gestione, la trasmissione DAX.

**Da provare su una radio vera: il DAX IQ.** È la sola cosa che manca, e nessun
test la sostituisce.

## Dove guardare nel codice

```
src/hal/backends/flex/
    FlexApiClient     FlexDiscovery     FlexTrace         (da Decodium 4.0)
    FlexVita          FlexVitaStream    FlexNativeSend    (da Decodium 4.0, adattati all'IQ)
    FlexRadioControls TunerGeniusLink                     (da Decodium 4.0)
    FlexProtocol      i comandi del DAX IQ e gli identificativi
    FlexClient        la sonda «Interroga» del RadioScout
    FlexBackend       la slice, il DAX IQ, la trasmissione, il PTT
src/app/qml/FlexDevicePanel.qml
tests/hal/tst_flex_protocol.cpp  tst_flex_backend.cpp
tests/hal/tst_flex_controls.cpp  tst_tunergenius.cpp  tunergenius_fake.h
tests/hal/FlexFakeRadio.h  flex_fake_radio.cpp   la radio finta
```
