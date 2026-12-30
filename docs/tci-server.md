# Server TCI

DECODIUM SDR si lascia comandare via **TCI**, il protocollo con cui i programmi
di stazione parlano a ExpertSDR: un logger o un programma dei modi digitali si
collega a un indirizzo WebSocket e da lì legge e cambia frequenza e modo, passa
in trasmissione e riceve l'audio demodulato, senza cavi audio virtuali.

Il server è di DECODIUM SDR, non della radio: funziona con qualunque radio
aperta nel programma — un Colibri, una RTL-SDR, un Hermes, un FlexRadio.

## Collegarsi

| | |
|---|---|
| Indirizzo | `ws://127.0.0.1:50001` (il predefinito di ExpertSDR3) |
| Anche su | `ws://127.0.0.1:40001` (il predefinito di ExpertSDR2) |
| Compatibilità Decodium RX1 | ws://127.0.0.1:50002 (solo loopback, senza override delle porte) |
| Parte | da solo, all'avvio del programma |

In DECODIUM 4: radio **TCI Client RX1**, server `127.0.0.1:50001`, e — se si
vuole l'audio senza cavi — audio via TCI.

Il server ascolta solo su questa macchina. Per aprirlo alla rete locale si
avvia il programma con `DSDR_TCI_HOST=any`: va fatto sapendolo, perché chi si
collega può mettere la radio in trasmissione. `DSDR_TCI_PORT` sceglie le porte
(`50001,40001`), e `DSDR_TCI_PORT=off` lo tiene spento.

## Che cosa c'è

| Comando | |
|---|---|
| `vfo`, `dds`, `if` | frequenza del ricevitore corrente, centro del device, scostamento |
| `modulation` | AM, SAM, DSB, LSB, USB, CW, NFM, DIGL, DIGU, WFM, SPEC (I/Q) |
| `rx_filter_band` | passa-banda del ricevitore |
| `trx` | trasmissione, solo se la radio trasmette; con il terzo parametro `tci` usa il flusso digitale |
| `drive` | potenza, 0–100 |
| `audio_start` / `audio_stop` | l'audio ricevuto: 48 kHz, 1 o 2 canali, `float32`/`int16`/`int24`/`int32`, blocchi da 100 a 2048 campioni |
| `rx_smeter`, `rx_sensors_enable` | livello del segnale |

Quello che cambia nel programma — una manopola girata, un modo cambiato — viene
annunciato a tutti i client collegati entro un decimo di secondo. Chi chiede un
cambio riceve sempre l'eco, anche quando il valore era già quello: un client TCI
che non riceve l'eco non dà errore, resta ad aspettare.

Se il client che ha messo la radio in trasmissione si scollega senza
riportarla in ricezione, lo fa il server.

## Audio in trasmissione

Selezionare RX1, audio via TCI e un modo digitale USB o LSB. Servono una
radio abilitata alla trasmissione e un flusso TX disponibile. ColibriNANO
rimane solo ricevente. Il server rifiuta il percorso audio digitale in CW.

Dopo `audio_start:0;` il client invia `trx:0,true,tci;`. Il server chiede
960 frame ogni 20 ms con TxChrono e riceve TxAudio a 48 kHz mono o stereo
(float32, int16, int24 o int32). I due canali sono mediati. Il segnale passa
direttamente al modulatore o all'uscita audio della radio, con il livello TX
impostato e senza effetti voce. Se mancano campioni, esce silenzio.

Il client rilascia il PTT con `trx:0,false,tci;`. Anche `audio_stop:0;`,
la disconnessione o 750 ms senza blocchi validi interrompono la trasmissione.
Le richieste WebSocket con intestazione Origin sono rifiutate. Tenere il
server in locale, poiché il protocollo non autentica i client.

## Che cosa non c'è ancora

- **Flusso IQ.** `iq_start` riceve `iq_stop`.
- **Split e secondo VFO.** `split_enable` risponde sempre `false`; il VFO B
  riporta la frequenza del VFO A. Nel client lo split va lasciato spento.
- **Secondo ricevitore.** C'è solo il ricetrasmettitore 0 («RX1»).
- Un modo che non abbiamo (FSK, DRM) resta senza risposta.
- `tune`, gli spot, le macro CW e il volume non hanno un corrispettivo e non
  ricevono risposta inventata.

Il livello del segnale è in **dBFS**, non in dBm: senza una calibrazione
dell'ingresso un dBm vero non c'è, e il numero vale come confronto.

## Com'è fatto

```
src/core/TciProtocol.h/.cpp    comandi, modi, intestazione dei blocchi audio
src/core/TciWebSocket.h/.cpp   il capo server di un WebSocket (RFC 6455)
src/core/TciServer.h/.cpp      il server: client, eco, annunci, audio
tests/core/tst_tci_server.cpp  un client WebSocket scritto a mano e una radio di cartone
```

Il WebSocket è scritto sopra `QTcpSocket` invece di aggiungere il modulo Qt
WebSockets: un modulo in più sono cinque pacchetti da rifare. L'audio è lo
stesso mix che va agli altoparlanti, preso nel thread DSP con un ring senza
lock (`AudioMixTap`) e spedito dal thread dell'interfaccia ogni 10 ms.

Si annuncia come `protocol:ExpertSDR3,2.0`. Scritto dai fatti del protocollo
pubblico di Expert Electronics e dal comportamento dei client; nessun codice
altrui copiato.
