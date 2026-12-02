# DECODIUM SDR 1.2.10 «Jansky»

## Italiano

Dopo Ibuka viene la J. Karl **Jansky**, nel 1932, cercando l'origine di un
fruscio sulle onde corte, scoprì che veniva dal centro della Via Lattea: nacque
la radioastronomia, da un ricevitore che finalmente sentiva qualcosa. Per la
release che fa sentire qualcosa a chi collega un FlexRadio.

### FlexRadio: corretto

- **Spettro vuoto e nessun audio.** I campioni del DAX IQ si leggevano in
  ordine di rete, ma la radio li manda little-endian e in scala ±32768:
  arrivavano come zeri, senza alcun errore. È quello che si è visto alla prima
  prova su una FLEX-8400: radio trovata, niente spettro, niente audio.
- **Senza SmartSDR.** DECODIUM SDR lavora da solo sulla radio: si apre il suo
  panadapter, poi la slice su quel panadapter e con la frequenza. Prima partiva
  un comando che una radio vuota può rifiutare.
- **Più svelto.** Se gli annunci della radio dicono che non c'è nessuna
  stazione collegata non si aspettano più due secondi, e l'attesa prima di
  aprirsi il ricevitore scende da quattro secondi a meno di uno.
- **Campioni che non arrivano.** Dopo aver registrato la porta UDP si bussa
  alla radio dalla porta dati, per aprire il firewall di Windows.
- Da soli non si prendono più slice e panadapter di un'altra stazione
  MultiFlex.

> **Non ancora provato su un FlexRadio vero.** Le correzioni vengono dal
> confronto con FlexLib e con AetherSDR (un client libero che lavora senza
> SmartSDR sulle FLEX-8000) e sono provate contro una radio finta che ora parte
> vuota e manda i campioni nel formato vero. Se qualcosa non va, il file
> `decodium-sdr-flex.log` (su Windows in `%LOCALAPPDATA%\Decodium\DECODIUM SDR\`)
> riporta ogni comando e ogni risposta: mandatecelo. La trasmissione senza
> SmartSDR, la prima volta, solo su carico fittizio e a potenza minima.

### Pacchetti

Windows x64 (installer NSIS o Inno Setup, ZIP portable), macOS (DMG Apple
Silicon e Intel, firmati ad-hoc e non notarizzati: Gatekeeper può chiedere
conferma al primo avvio), Linux (AppImage x86-64 e ARM64).

## English (United Kingdom)

After Ibuka comes J. In 1932 Karl **Jansky**, hunting for the source of a hiss
on short wave, found it came from the centre of the Milky Way: radio astronomy
was born from a receiver that finally heard something. For the release that
lets FlexRadio owners hear something.

### FlexRadio: fixed

- **Empty spectrum and no audio.** DAX IQ samples were read in network order,
  but the radio sends them little-endian and scaled to ±32768: they arrived as
  zeros, with no error anywhere. This is what the first test on a FLEX-8400
  showed: radio found, no spectrum, no audio.
- **Without SmartSDR.** DECODIUM SDR works on the radio by itself: it opens its
  own panadapter, then a slice on that panadapter with a frequency. Previously
  it sent a command an empty radio may refuse.
- **Quicker.** If the radio's announcements say no station is connected there
  is no two-second wait, and the delay before opening the receiver drops from
  four seconds to under one.
- **Samples that never arrive.** After registering the UDP port the client
  knocks on the radio from its data port, to open the Windows firewall.
- When working alone it no longer takes slices and panadapters belonging to
  another MultiFlex station.

> **Not yet tested on a real FlexRadio.** The fixes come from comparing against
> FlexLib and AetherSDR (a free client that works without SmartSDR on the
> FLEX-8000 series) and are tested against a simulated radio that now starts
> empty and sends samples in the real format. If something goes wrong, the file
> `decodium-sdr-flex.log` (on Windows in `%LOCALAPPDATA%\Decodium\DECODIUM SDR\`)
> records every command and reply: please send it. Transmit without SmartSDR,
> the first time, only into a dummy load at minimum power.

### Packages

Windows x64 (NSIS or Inno Setup installer, portable ZIP), macOS (DMG for Apple
Silicon and Intel, signed ad hoc and not notarised: Gatekeeper may ask for
confirmation on first launch), Linux (AppImage for x86-64 and ARM64).
