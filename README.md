# DECODIUM SDR

**Il client SDR universale dell'ecosistema DECODIUM.**

Un'applicazione nativa cross-platform (Linux x86-64/aarch64, macOS, Windows)
scritta in C++17 e QML puro con Qt 6.8 LTS, capace di pilotare qualsiasi
hardware SDR — da una chiavetta RTL-SDR da 30 € fino al DECODIUM SDR One a
quattro canali coerenti — con un'unica interfaccia e un'unica esperienza.

> Stato: **Fase 1 quasi completa.** Le fondamenta sono chiuse e l'hardware
> reale è supportato per rete via rtl_tcp, SpyServer, IQ raw TCP/UDP e SDR++
> Server, oltre a RTL-SDR nativa e USB via SoapySDR. Vedi [ROADMAP.md](ROADMAP.md).

---

## Cosa c'è già

| Componente | Stato |
|---|---|
| Seam HAL `IRadioBackend` + descrittore di capability | ✅ |
| Backend **demo**: banda sintetica con CW, SSB, AM, digitale, QSB | ✅ |
| Backend **soapy**: RTL-SDR, Airspy, HackRF, LimeSDR, PlutoSDR, USRP… | ✅ |
| Backend **rtlsdr** nativo: discovery USB, sintonia, gain, PPM, bias-tee e direct sampling | ✅ |
| Backend **nettcp**: rtl_tcp, SpyServer, IQ raw TCP/UDP e SDR++ Server | ✅ |
| Backend **colibri**: ColibriNANO USB, 0,1–55 MHz | ✅ [documentato](docs/backends/colibri.md) |
| DSP engine: DDC, decimazione multistadio, filtri complessi, demod, AGC con AGC-T | ✅ |
| **Overload Guard**: riconosce la saturazione dell'ADC e lo dice, invece di lasciarla scambiare per propagazione scarsa | ✅ |
| Fondo di rumore e **S/N reale** per canale | ✅ |
| Passband tuning (IF shift) su ogni canale | ✅ |
| Fino a otto **notch ancorati alla frequenza RF** per canale, col tasto destro sullo spettro | ✅ |
| **APF** e **ascolto binaurale** in CW: campana sulla nota, e due stazioni che si accavallano smettono di stare nello stesso punto | ✅ |
| **SAM** con banda laterale scelta (DSB/LSB/USB) e spia di aggancio del PLL | ✅ |
| **Riduzione di rumore neurale** (RNNoise) su thread dedicato, con costo misurato e spegnimento automatico se non sta al passo | ✅ opzionale, [DSDR-SPEC-003](docs/DSDR-SPEC-003-RX-Excellence.md) §8 |
| **EMNR**: riduzione di rumore spettrale MMSE-STSA con stima del fondo a minima statistica, un solo cursore 0–10 | ✅ +8 dB di SNR misurati in CI |
| Filtri di disturbo: **NB** a banda piena nel motore, **ANF** (un predittore adattivo, due prese), **notch** manuale | ✅ spenti di fabbrica — [DSDR-SPEC-003](docs/DSDR-SPEC-003-RX-Excellence.md) §4–5 |
| Modi RX: USB, LSB, DSB, CW/CW-R, AM/SAM con carrier-AGC, Wide-FM stereo con low-pass, NFM con low-pass, DIGU/DIGL e IQ/RAW monitor | ✅ |
| De-enfasi FM 0/22/50/75 µs, RDS PI/PS/RadioText/PTY/AF automatico, power squelch, CTCSS NFM mute/decode, noise blanker e IF noise reduction | ✅ |
| High-pass audio FIR e tempi AGC regolabili per canale | ✅ |
| Telemetria separata RF/fondo rumore/SNR/audio e log diagnostici verbosi | ✅ |
| API C ABI per moduli IQ esterni, caricabili a runtime | ✅ |
| Spettro e waterfall su GPU (`QQuickRhiItem`, shader `.qsb`) | ✅ |
| Multi-canale RX con flag VFO colorati e channel strip | ✅ |
| Uscita audio a bassa latenza | ✅ |
| Registrazione IQ (WAV float32 + sidecar JSON, RF64 oltre 4 GB) | ✅ |
| **Macchina del tempo**: la banda degli ultimi secondi resta in memoria, si torna indietro e si riascolta senza aver premuto REC | ✅ su ogni backend |
| Registrazione audio stereo del mix (WAV float32 + sidecar JSON) | ✅ |
| Band-stack persistente e memorie di frequenza | ✅ |
| Scanner di banda con soglia S-meter e risultati richiamabili | ✅ |
| Server rigctl/Hamlib locale (`127.0.0.1:4532`) con sintonia, modi, AF e PTT capability-aware | ✅ |
| Server TCI locale (50001, 40001, 50002) per Decodium 4 e logger — [docs/tci-server.md](docs/tci-server.md) | Controllo e audio RX/TX a 48 kHz sulle radio compatibili |
| i18n: pipeline a 14 lingue, italiano e inglese completi | ✅ |
| Pannelli per i controlli specifici di ogni radio | ✅ |
| Pacchetti AppImage, DMG e ZIP portable | ✅ |
| Conformance suite HAL + unit test DSP + integration test headless | ✅ |
| CI su Linux, macOS e Windows con verifica delle regole architetturali | ✅ |

I backend ancora da scrivere (HPSDR, DLINK, FlexRadio, TCI, KiwiSDR) arrivano
nelle fasi successive: il seam è già lì ad aspettarli, e la conformance suite
li validerà senza che sia necessario scrivere un test in più.

### Usare hardware vero

**RTL-SDR collegata via USB** — il percorso nativo non richiede SoapyRTLSDR
durante l'esecuzione:

```sh
./build/bin/decodium-sdr --backend rtlsdr --auto-connect
```

Il percorso Soapy resta disponibile per RTL-SDR e per gli altri device:

```sh
./build/bin/decodium-sdr --backend soapy
```

I pacchetti ufficiali includono i moduli Soapy per **RTL-SDR** e **HackRF**
insieme alle loro dipendenze runtime. L'applicazione cerca prima i moduli
inclusi nel pacchetto, quindi chi scarica DMG, AppImage o ZIP non deve
installare Homebrew, MSYS2 o i pacchetti di sviluppo per usare uno di questi
ricevitori. Gli altri hardware Soapy restano utilizzabili da una build che
include il rispettivo modulo del produttore.

**Su un'altra macchina**, via rtl_tcp:

```sh
rtl_tcp -a 0.0.0.0 -p 1234          # dove c'è la chiavetta
./build/bin/decodium-sdr --backend nettcp
```

L'indirizzo si aggiunge dalla finestra «Sorgente» oppure con
`DSDR_NETTCP_HOSTS=192.168.1.20:1234`.

Sono disponibili anche sorgenti IQ dichiarate e SDR++ Server:

```sh
DSDR_NETTCP_HOSTS='tcp://192.168.1.20:7356?rate=2048000&format=int16' \
  ./build/bin/decodium-sdr --backend nettcp

DSDR_NETTCP_HOSTS='sdrpp://192.168.1.20:5259?format=int16' \
  ./build/bin/decodium-sdr --backend nettcp
```

Il pannello **Audio di rete** manda il mix RX come PCM16 little-endian a
48 kHz via UDP o come server TCP: è direttamente leggibile dal Network Sink
di SDR++. I dettagli del filo sono in [docs/backends/nettcp.md](docs/backends/nettcp.md).

## Compilare

Servono Qt ≥ 6.8 (Core, Gui, Qml, Quick, QuickControls2, Multimedia,
ShaderTools, Test, QuickTest), CMake ≥ 3.24, Ninja, un compilatore C++17 e
FFTW3 in singola precisione.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure
```

Su macOS, per compilare il backend nativo e i percorsi Soapy RTL-SDR/HackRF
durante lo sviluppo, servono i rispettivi moduli e runtime USB:

```sh
brew install qt@6 fftw ninja librtlsdr soapysdr soapyrtlsdr hackrf soapyhackrf
```

Su MSYS2 (Windows):

```sh
pacman -S mingw-w64-x86_64-{qt6,cmake,ninja,gcc,fftw}
```

### Opzioni di build

Ogni backend si accende e si spegne a build-time (RNF-06):

```sh
cmake -S . -B build -DDSDR_BACKEND_SOAPY=ON -DDSDR_GPU_SPECTRUM=ON
```

| Opzione | Default | Effetto |
|---|---|---|
| `DSDR_BACKEND_DEMO` | ON | Backend sintetico; necessario per i test |
| `DSDR_BACKEND_SOAPY`, `DSDR_BACKEND_NETTCP` | ON | Hardware locale e di rete |
| `DSDR_BACKEND_RTLSDR` | ON su macOS | Backend nativo `librtlsdr` |
| `DSDR_BACKEND_HPSDR` … `DSDR_BACKEND_HAMLIB` | OFF | Backend delle fasi successive |
| `DSDR_BUNDLE_SOAPY` | ON su macOS, OFF altrove | Include moduli Soapy e dipendenze in un pacchetto; le release lo accendono su tutte le piattaforme |
| `DSDR_SOAPY_BUNDLE_MODULES` | `librtlsdrSupport` | Elenco CMake (`;`) dei moduli da includere, senza estensione |
| `DSDR_SOAPY_MODULE_PATHS` | vuoto | Directory aggiuntive in cui cercare moduli Soapy da includere |
| `DSDR_GPU_SPECTRUM` | ON | Spettro su GPU; OFF compila il path CPU |
| `DSDR_BUILD_TESTS` | ON | Suite di test |
| `DSDR_WARNINGS_AS_ERRORS` | OFF | `-Werror` |

## Eseguire

```sh
./build/bin/decodium-sdr                    # scelta interattiva della sorgente
./build/bin/decodium-sdr --auto-connect     # va in onda sul primo device trovato
./build/bin/decodium-sdr --backend demo     # forza un backend
```

Opzioni diagnostiche: `--no-panadapter` stacca il rendering GPU dalla sorgente,
utile per separare i costi fra DSP e scene graph.
Per seguire tutto il percorso RTL-SDR → DSP → audio usare `--verbose`:

```sh
./build/bin/decodium-sdr --backend rtlsdr --auto-connect --verbose
```

Il log mostra discovery, profilo RTL-SDR nativo, frequenza e rate, modalità/filtro/AGC,
decimazione, campioni IQ→audio, RF/fondo rumore/SNR/audio, RDS, scanner, rigctl
e stato dell'uscita audio.

Un modulo IQ esterno può ricevere il baseband filtrato di ogni canale tramite
l'ABI documentata in [IqModuleApi.h](src/core/IqModuleApi.h):

```sh
./build/bin/decodium-sdr --backend soapy --auto-connect \
  --iq-module /percorso/al/modulo.dylib
```

Il parametro `--iq-module` può essere ripetuto. Senza parametro, l'app cerca
anche in `Contents/PlugIns/DecodiumSdr` del bundle macOS e in
`QStandardPaths::AppLocalDataLocation/modules`. Il callback del modulo gira
nel thread DSP e deve restare non bloccante.

### Comandi rapidi nell'interfaccia

- **Clic sullo spettro** — sposta il canale selezionato su quella frequenza
- **Doppio clic** — crea un nuovo canale lì
- **Rotellina** — sintonia fine (100 Hz; `Shift` 10 Hz, `Ctrl` 1 kHz)
- **Trascinamento del flag VFO** — sintonia continua
- **Tasto destro sul flag** — chiude il canale

## Architettura in due righe

Sopra la HAL nessuno sa che radio ci sia sotto. La UI si genera dal descrittore
di capability, non da condizionali sul modello. I campioni non attraversano mai
i signal Qt: viaggiano su ring buffer lock-free, e i signal ne annunciano solo
la disponibilità.

Documenti: [architettura](docs/architecture.md) ·
[threading del DSP](docs/dsp-threading.md) ·
[confronto con SDR++](docs/SDRPP_GAP_ANALYSIS.md) ·
[principi non negoziabili](CONSTITUTION.md)

## Licenza

GPL-3.0-or-later. Vedi [LICENSE](LICENSE) e
[THIRD_PARTY_LICENSES](THIRD_PARTY_LICENSES).

## Ringraziamenti

L'architettura è **clean-room**: ispirata alle buone pratiche osservate nel
panorama open source, ma con ogni riga di codice originale.

- **AetherSDR** — l'idea del seam di backend e del workflow assistito da AI
- **piHPSDR / linHPSDR** — comprensione del protocollo OpenHPSDR
- **WDSP** (Warren Pratt) — riferimento *teorico* per l'AGC; nessun codice riusato
- **Lyons**, *Understanding Digital Signal Processing* — base del progetto dei filtri

FlexRadio, SunSDR/ExpertSDR, KiwiSDR, Airspy e gli altri marchi citati
appartengono ai rispettivi titolari e sono nominati solo a fini di
interoperabilità. Questo progetto non è affiliato con nessuno di essi.

## Autori

Martino (IU8LMC) e Salvatore Raccampo (9H1SR).
