# Xiegu G7250 — a che punto siamo

**Niente di questo backend è stato provato su un G7250 vero.** Il protocollo di
rete non è pubblicato da Xiegu: viene da chi l'ha visto funzionare e da
un'analisi del DLL di Xiegu, fatte da altri. Il CI-V è quello delle Icom, con le
particolarità del G7250 misurate al banco da altri. Le prove girano contro un
G7250 finto che fa quello che quelle fonti descrivono. Chi ha la radio e lo
prova, legga «Prima prova su una radio vera» qui sotto.

```sh
./build/bin/decodium-sdr --backend xiegu
```

Attivo con `-DDSDR_BACKEND_XIEGU=ON` (predefinito). Esiste solo se è costruito
anche `audiorig`, da cui prende il CI-V e l'uscita audio.

## Le due strade

Il G7250 è fatto di due pezzi: il corpo radio, con una porta LAN, e il pannello
di comando, con una USB tipo B. Il backend le usa tutte e due:

```
piano dati RX      LAN del corpo radio  → IQ a 48 kS/s     → ring IQ del seam
piano dati TX      ring TX del seam     → scheda audio USB del pannello
piano di controllo CI-V sulla USB del pannello (CH342, 115200 baud)
```

È lo stesso disegno del Flex: IQ in ricezione, audio in trasmissione, la radio
che modula (`demod = Client`, `modulation = Device`). Il VFO è della radio, come
per RTL-SDR + CAT (`vfoFollowsRadio`): la manopola sposta lo spettro, e lo
spettro si centra sul VFO con un comando di sintonia in rete. Un VFO solo, quindi
un ricevitore solo.

## La rete

Quello che si sa, e da dove viene:

| | | fonte |
|---|---|---|
| trasporto | solo UDP | visto su radio vera |
| porte | la radio ascolta i comandi sulla **50002**, il PC riceve l'IQ sulla **50001** | visto su radio vera |
| indirizzo di fabbrica | **192.168.3.199** | visto su radio vera |
| sintonia | 14 byte, `AA 55 55 AA` · `00 01` · Hz in un intero a 64 bit big-endian; nessuna risposta. 14,074 MHz = `AA 55 55 AA 00 01 00 00 00 00 00 D6 C0 90` | visto su radio vera |
| limiti della sintonia | 100 kHz – 54 MHz | DLL di Xiegu |
| IQ | datagrammi da 768 byte = 192 coppie di interi a 16 bit, I poi Q, circa 250 al secondo: **48 kS/s** | visto su radio vera |
| ordine dei byte | little-endian (con big-endian i valori non hanno senso) | dedotto |
| verso di I e Q | **non confermato** | — |
| PTT, modo, CAT in rete | nessuno: passano dalla USB | visto su radio vera |
| trasmissione in rete | nessuna, col firmware 1.0.1 la rete è solo ricezione | recensioni |

Le fonti sono il progetto MIT
[xiegu-g7250-open-control](https://github.com/nathan86daniels-commits/xiegu-g7250-open-control)
(sezione *Protocol*, con il lavoro di ricostruzione di Steve, KM9G) e il manuale
del G7250 (Rev 1.01), che dice soltanto che la LAN serve a ricevere la banda base
con HDSDR. Da quel progetto si sono presi i fatti del protocollo, non il codice.

Quello che il backend ne fa:

- apre un socket UDP sulla **50001** e da lì manda la sintonia alla 50002 della
  radio. Se la porta è occupata lo dice: di solito è HDSDR con l'ExtIO del G7250;
- prende per IQ solo i datagrammi che vengono dall'indirizzo della radio; gli
  altri li conta e li scarta;
- se l'IQ tace per due secondi rimanda la sintonia: la radio comincia quando la
  riceve, e un datagramma perso o una radio riaccesa non devono lasciare lo
  spettro fermo;
- se dopo tre secondi dall'apertura non è arrivato niente, lo dice, nominando le
  tre cause probabili: indirizzo, firewall (UDP 50001 in ingresso), firmware
  precedente all'1.0.1.

Il socket vive in un thread suo e converte i campioni senza allocare.

## Il CI-V

La porta è quella della USB del pannello: un CH342, che su Windows presenta due
porte COM. A 19200 baud il G7250 non risponde: la velocità è **115200**.

Il G7250 **risponde a qualunque indirizzo CI-V e lo rimanda indietro**. Per il
driver `civ` di `audiorig` questo vuol dire che il G7250 risponderebbe al primo
indirizzo provato (0x94) e si presenterebbe come IC-7300. Per questo, trovato un
indirizzo, il driver chiede `1D 19`: le Xiegu rispondono con il numero del
modello (`72 50` il G7250, `62 00` l'X6200), una Icom rifiuta con `FA`. Lo stesso
riconoscimento vale quindi anche per il G7250 usato da radio tradizionale nel
backend `audiorig`. Gli indirizzi di fabbrica delle altre Xiegu (0x70, 0x88,
0xA4) sono fra quelli provati.

Le particolarità vengono dalla verifica al banco di un G7250 vero fatta per
[rigplane-core](https://github.com/rigplane/rigplane-core/pull/4544) (MIT):
frequenza, modo, larghezza del filtro e S-meter rispondono; RIT/XIT, lo scope e
l'accordatore in CI-V no. Il backend usa solo lettura e scrittura di frequenza e
modo, la lettura dell'S-meter, e il PTT `1C 00`, che quella verifica **non** ha
provato.

## La trasmissione

Il motore TX scrive audio a 48 kHz nel ring dell'uscita verso la scheda audio
USB del pannello (si presenta come «USB Audio Device»; se non la trova la si
sceglie dal pannello). Il PTT va in CI-V.

**Sulla radio il DIG-ON deve essere acceso**: è lui che fa prendere alla radio
l'audio dalla USB invece che dal microfono. Il manuale non dice di un comando
CI-V che lo accenda, e il backend non ci prova.

Le guardie sono quelle del Flex, perché la radio non è provata:

- il PTT si rilascia se per **6 s** non arriva voce da trasmettere;
- e comunque dopo **2 minuti**;
- se la radio dice di essere tornata in ricezione (dopo un secondo e mezzo di
  grazia, in cui il suo parere può essere vecchio), il PTT scende anche qui;
- se il CI-V si perde il PTT scende, la ricezione dalla rete continua e un nuovo
  PTT si rifiuta;
- alla chiusura il PTT spento parte prima di tutto, e si aspetta che sia partito.

## Dichiarare la radio

Un G7250 in rete non si annuncia, e l'unico modo di sentirlo sarebbe mandargli
una sintonia — cioè spostare una radio che qualcuno sta usando. Quindi si
dichiara:

- dall'elenco dei device: porta CI-V e velocità (115200), poi «METTI IL G7250
  NELL'ELENCO». L'indirizzo di rete è quello del pannello Xiegu (di fabbrica
  192.168.3.199);
- oppure con `DSDR_XIEGU_ADDRESS=<ip>` (e `DSDR_XIEGU_CAT=<porta>` per il CI-V):
  il G7250 compare nell'elenco da sé. Senza CI-V si riceve dalla rete ma non si
  trasmette, e il centro lo decide il client.

| Variabile | |
|---|---|
| `DSDR_XIEGU_ADDRESS` | indirizzo del corpo radio (vince sulle impostazioni) |
| `DSDR_XIEGU_CAT` | porta CI-V, con `DSDR_XIEGU_ADDRESS` |
| `DSDR_XIEGU_SWAP_IQ` | `1` per scambiare I e Q |

## Il pannello

«XIEGU G7250»: se l'IQ arriva, l'indirizzo di rete (si cambia e si applica a
caldo), lo scambio di I e Q, lo stato del CI-V e del PTT, l'uscita audio verso
la radio, e il promemoria del DIG-ON.

## Prima prova su una radio vera

In ricezione, senza antenna di trasmissione collegata:

1. firmware almeno 1.0.1 (è quello che ha aggiunto la rete);
2. corpo radio in rete, indirizzo letto dal suo menu NETWORK; firewall aperto
   per UDP 50001 in ingresso; HDSDR chiuso;
3. lo spettro deve mostrare i segnali che mostra la radio. **Una portante sopra
   la frequenza deve stare a destra**: se sta a sinistra, «SCAMBIA I/Q», e
   scrivetelo, perché è la cosa che le fonti non dicono;
4. girare la manopola: lo spettro deve seguire. Se la sintonia in rete sposta
   anche il VFO della radio o no, è la seconda cosa da annotare.

In trasmissione, solo dopo, su carico fittizio e a potenza minima: DIG-ON,
PTT dal programma, verificare che la radio vada in trasmissione e torni in
ricezione al rilascio, al silenzio e alla chiusura del programma.

## La radio finta

```sh
./build/bin/xiegu_fake_radio --host 127.0.0.4
DSDR_XIEGU_ADDRESS=127.0.0.4 ./build/bin/decodium-sdr --backend xiegu --auto-connect
```

Ascolta la sintonia sulla 50002 e manda a chi gliel'ha chiesta IQ a 48 kS/s:
rumore e tre portanti a +3, −8 e +15,5 kHz dal centro. È la stessa delle prove
(`tests/hal/XieguFakeRadio.h`), che aggiungono un CI-V finto al posto della
seriale: `tst_xiegu`.
