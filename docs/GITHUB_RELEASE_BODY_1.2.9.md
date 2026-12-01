# DECODIUM SDR 1.2.9 «Ibuka»

## Italiano

Dopo Hertz viene la I. Masaru **Ibuka**, cofondatore di Sony, nel 1955 portò sul
mercato la TR-55, la prima radio a transistor giapponese: la radio che sta in
una mano. Questa è la release che aggiunge una radio compatta da 100 W, lo
Xiegu G7250.

### Xiegu G7250 (backend `xiegu`)

- **Spettro dalla rete**: l'IQ a 48 kS/s arriva dalla porta LAN del corpo radio
  (UDP 50001, sintonia sulla 50002; indirizzo di fabbrica 192.168.3.199).
- **Controllo in CI-V** dalla USB del pannello, a 115200 baud: frequenza, modo
  e PTT. Il VFO è della radio: girando la manopola lo spettro la segue.
- **Trasmissione**: l'audio va alla scheda audio USB del pannello e la radio
  modula. Sulla radio il **DIG-ON deve essere acceso**, altrimenti trasmette
  dal microfono.
- **PTT con le guardie**: si rilascia dopo 6 s senza voce e comunque dopo 2
  minuti; scende se la radio torna in ricezione o se il CI-V si perde.
- **Pannello «XIEGU G7250»**: indirizzo di rete, scambio di I e Q, uscita audio.
- **Riconoscimento in CI-V**: G7250 e X6200 si presentano col loro nome anche
  nel backend per radio tradizionali (`audiorig`); prima un G7250 si sarebbe
  presentato come IC-7300.

> **Non provato su un G7250 vero.** Xiegu non ha pubblicato il protocollo di
> rete: i fatti vengono da chi l'ha ricostruito (xiegu-g7250-open-control), il
> CI-V da una verifica al banco di altri (rigplane-core). Qui le prove girano
> contro una radio finta. Il verso di I e Q non è confermato: se lo spettro
> esce specchiato c'è «SCAMBIA I/Q». Chi ha un G7250 cominci dalla sola
> ricezione e ci dica com'è andata: la lista di cosa provare è in
> `docs/backends/xiegu.md`. La trasmissione, la prima volta, solo su carico
> fittizio e a potenza minima.

### Pacchetti

Windows x64 (installer NSIS o Inno Setup, ZIP portable), macOS (DMG Apple
Silicon e Intel, firmati ad-hoc e non notarizzati: Gatekeeper può chiedere
conferma al primo avvio), Linux (AppImage x86-64 e ARM64).

## English (United Kingdom)

After Hertz comes I. Masaru **Ibuka**, co-founder of Sony, brought the TR-55 to
market in 1955, Japan's first transistor radio: the radio that fits in a hand.
This release adds a compact 100 W radio, the Xiegu G7250.

### Xiegu G7250 (`xiegu` backend)

- **Spectrum over the network**: 48 kS/s IQ comes from the LAN port of the
  radio body (UDP 50001, tuning on 50002; factory address 192.168.3.199).
- **CI-V control** over the head unit's USB at 115200 baud: frequency, mode and
  PTT. The VFO belongs to the radio: turn the dial and the spectrum follows.
- **Transmit**: audio goes to the head unit's USB sound card and the radio
  modulates. **DIG-ON must be enabled** on the radio, otherwise it transmits
  from the microphone.
- **Guarded PTT**: released after 6 s without voice and in any case after 2
  minutes; it drops if the radio returns to receive or if CI-V is lost.
- **«XIEGU G7250» panel**: network address, I/Q swap, audio output.
- **CI-V identification**: the G7250 and X6200 show up under their own names in
  the traditional-radio backend (`audiorig`) too; previously a G7250 would have
  appeared as an IC-7300.

> **Not tested on a real G7250.** Xiegu has not published the network
> protocol: the facts come from those who reconstructed it
> (xiegu-g7250-open-control), the CI-V details from someone else's bench check
> (rigplane-core). Here the tests run against a simulated radio. The I/Q
> orientation is unconfirmed: if the spectrum is mirrored, use «SCAMBIA I/Q».
> If you own a G7250, start with receive only and tell us how it went: the
> checklist is in `docs/backends/xiegu.md`. Transmit, the first time, only into
> a dummy load at minimum power.

### Packages

Windows x64 (NSIS or Inno Setup installer, portable ZIP), macOS (DMG for Apple
Silicon and Intel, signed ad hoc and not notarised: Gatekeeper may ask for
confirmation on first launch), Linux (AppImage for x86-64 and ARM64).
