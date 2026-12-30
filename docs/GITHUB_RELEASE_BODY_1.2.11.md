# DECODIUM SDR 1.2.11 «Kotelnikov»

## Italiano

Il nuovo server TCI integrato consente a DECODIUM 4 e ai logger di controllare frequenza, modo e filtro e di ricevere audio digitale a 48 kHz. Per le radio che supportano la trasmissione sono disponibili PTT e audio TX via TCI.

1. Chiudi la versione precedente di DECODIUM SDR e avvia la 1.2.11.
2. In DECODIUM 4 seleziona **TCI Client RX1** e inserisci **127.0.0.1:50002** nel campo TCI.
3. Prova il CAT in ricezione. Per usare l’audio digitale scegli TCI come sorgente audio.

Il server parte automaticamente sul PC locale. Sono disponibili anche le porte 50001 e 40001. La porta dello streaming audio TCP è un’impostazione separata. Il flusso IQ e lo split via TCI non sono ancora supportati. Mantieni il server su localhost per evitare il controllo remoto del PTT da parte di altri dispositivi.

## English

The built-in TCI server provides tuning, mode and filter control, 48 kHz receive audio and, on supported radios, PTT and transmit audio. Close the previous version before starting 1.2.11. Select **TCI Client RX1** in DECODIUM 4 and set the TCI endpoint to **127.0.0.1:50002**. Test receive control first.

The server starts automatically on localhost. Ports 50001 and 40001 are also available. TCP audio streaming is separate. TCI IQ streaming and split operation are not supported yet. Keep the server on localhost to prevent remote PTT control by other devices.
