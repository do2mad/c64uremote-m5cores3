# Änderungen / Changelog

C64uRemote für den **M5Stack CoreS3**. Neueste Version zuerst.

## v1.7.0 – 2026-12-27

### Deutsch

**Neu: Kernal wechseln.** Neue Kachel *KERNAL*: Liste aller
Kernal-ROMs auf dem c64u, Wahl wird im Flash des c64u gespeichert (bleibt nach dem
Ausschalten), danach Neustart. Befehlskarte `CMD:KERNAL=<Datei>`.

**Neu: Konfiguration speichern und laden.** Neue Kachel *CONFIG*:

- Speichert die ganze Einstellung des c64u als `.cfg` im Format des c64u – die
  Datei lässt sich auch im Menü des c64u laden und umbenennen, und umgekehrt.
- Speicherort wird jedes Mal erfragt: *in /Flash/config speichern?* (Vorwahl Ja),
  bei Nein Verzeichnis wählen.
- Name aus Kernal und Datum, z. B. `C64DolphinDos26_261227-1405.cfg`, bei mehr als
  31 Zeichen nur das Datum.
- Laden ist dauerhaft (im Flash des c64u) mit Neustart; vorher auf Wunsch Backup als
  `aktuell_<Datum>.cfg` (Vorwahl Nein).
- Network, Ethernet und WiFi werden nie gespeichert oder geladen.
- Befehlskarte `CMD:CFG=<Datei>`; unter *NFC-Cmd* stehen die Dateien aus
  `/Flash/config` zur Auswahl.
- Benötigt den FTP-Dienst des c64u (*Network Settings > FTP File Service*).

**Neu: Firmware-Update aus dem Internet.** *SETUP → Firmware-Update* sucht auf
1mhz.de nach neuer Firmware und spielt sie auf. Jede Firmware ist signiert
(ECDSA P-256) und wird mit Prüfsumme geprüft; aufgespielt wird nur Firmware für
genau dieses Gerät und diese Sprache. Einmal am Tag sieht der CoreS3 im Hintergrund
selbst nach und meldet eine neue Version (*SETUP → Update-Suche*, ab Werk an);
aufgespielt wird nur nach Bestätigung.

**Startbild:** jetzt 12 Kacheln, sechs pro Reihe (KERNAL und CONFIG nach CPU). Gibt es neue Firmware, wird die Kachel SETUP blau.

**Wichtig:** Die Speicheraufteilung hat sich geändert (zwei Programmplätze). Version
1.7.0 muss deshalb **einmal** per USB/Webflash aufgespielt werden – „nicht löschen“
wählen, dann bleiben die Einstellungen erhalten. Danach gehen Updates über das Menü.

### English

**New: switch the Kernal.** New *KERNAL* tile: list of all Kernal ROMs
on the c64u; the choice is saved to the c64u's flash (stays after power-off),
followed by a restart. Command card `CMD:KERNAL=<file>`.

**New: save and load the configuration.** New *CONFIG* tile:

- Saves the complete c64u configuration as `.cfg` in the c64u's own format – the
  file can also be loaded and renamed in the c64u menu, and vice versa.
- The location is asked every time: *save in /Flash/config?* (default yes), with
  no you choose a directory.
- Name made of Kernal and date, e.g. `C64DolphinDos26_261227-1405.cfg`, the date
  only if longer than 31 characters.
- Loading is permanent (c64u flash) with a restart; optionally a backup as
  `current_<date>.cfg` first (default no).
- Network, Ethernet and WiFi are never saved or loaded.
- Command card `CMD:CFG=<file>`; *NFC-Cmd* offers the files from `/Flash/config`.
- Needs the c64u's FTP service (*Network Settings > FTP File Service*).

**New: firmware update from the internet.** *SETUP → Firmware update* looks for
new firmware on 1mhz.de and installs it. Every firmware is signed (ECDSA P-256) and
checked against its checksum; only firmware for exactly this device and language is
installed. Once a day the CoreS3 looks by itself in the background and reports a new
version (*SETUP → Update check*, on by default); it installs only after you confirm.

**Home screen:** now 12 tiles, six per row (KERNAL and CONFIG after CPU). When new firmware is available, the SETUP tile turns blue.

**Important:** the memory layout has changed (two app slots). Version 1.7.0 must
therefore be installed **once** via USB/webflash – choose "do not erase" and your
settings are kept. Later updates go through the menu.

## v1.6.0 – 2026-11-19

### Deutsch

**Neu: c64u per Wake on LAN wecken.** Ab der c64u-Firmware 1.2 lässt sich der
c64u über WLAN aufwecken (im c64u unter *Power Settings* die Einstellung
*Wake on LAN* einschalten). Geweckt wird an die WLAN-MAC-Adresse, nicht an die
IP-Adresse.

- Die MAC holt sich der CoreS3 selbst, sobald er den c64u einmal erreicht hat
  (`/v1/info`, Feld `wifi_mac`), und merkt sie sich dauerhaft.
- Fehlt der c64u ein paar Sekunden, öffnet sich die Rückfrage „c64u wecken?“ mit
  NEIN/JA (auf NEIN oder JA tippen) – einmal pro Ausfall. Nach dem Wecken schaut der CoreS3 in kurzen Abständen nach, bis der c64u da ist.
- Solange der c64u fehlt, öffnet die POWER-Kachel (dann „WECKEN“) dieselbe Rückfrage, statt auszuschalten. Ohne Bestätigung wird nie geweckt.
- Die MAC lässt sich auch in der `wifi.txt` vorgeben (`mac = …`).
- Wecken auch im Direktmodus: Der Weckruf geht dann an das eigene Funknetz des CoreS3.
  Von selbst gefragt wird dort nur, wenn ein Gerät angemeldet ist (der schlafende c64u)
  und trotzdem 15 s lang kein c64u antwortet.
- Die Statusseite zeigt „WoL ok“, sobald eine MAC bekannt ist.
- Die Rückfrage zeigt NEIN rot und JA grün; ein Tipp löst direkt aus, die Zeile
  darunter sagt es.
- POWER weckt auch direkt nach dem Einschalten, solange der c64u noch nicht
  geantwortet hat – und im Direktmodus auch dann, wenn kein c64u angemeldet ist.
- JA, bevor das WLAN steht: Es erscheint „WECKRUF FOLGT, SOBALD WLAN DA“, der
  Weckruf geht dann von selbst hinaus.
- Der Weckruf wird 30 s lang alle 0,7 s wiederholt, bis der c64u antwortet – ein
  schlafender c64u hört nur in Abständen ins WLAN. Einmal JA genügt.
- Ist der c64u nicht erreichbar und Wecken nicht möglich, meldet POWER „c64u
  NICHT ERREICHBAR“, statt nach dem Ausschalten zu fragen.

### English

**New: wake the c64u with Wake on LAN.** From c64u firmware 1.2 on the c64u can
be woken over WiFi (enable *Wake on LAN* under *Power Settings* on the c64u).
The wake-up goes to the WiFi MAC address, not to the IP address.

- The CoreS3 fetches the MAC itself as soon as it has reached the c64u once
  (`/v1/info`, field `wifi_mac`) and keeps it.
- If the c64u is missing for a few seconds, the request "Wake c64u?" opens with
  NO/YES (tap NO or YES) – once per outage. After waking, the CoreS3 looks for the c64u at short intervals until it is there.
- While the c64u is missing, the POWER tile (then "WAKE") opens the same request instead of powering off. Nothing is woken without confirmation.
- The MAC can also be set in `wifi.txt` (`mac = …`).
- Wake-up in direct mode too: the wake-up then goes to the CoreS3's own WiFi.
  The request only opens by itself when a device is logged in (the sleeping c64u)
  and still no c64u answers for 15 s.
- The status page shows "WoL ok" once a MAC is known.
- The request shows NO in red and YES in green; a tap acts at once, as the line
  below says.
- POWER also wakes right after switching on, as long as the c64u has not
  answered yet – and in direct mode also when no c64u is logged in.
- YES before the WiFi is up: "WAKE-UP FOLLOWS WHEN WIFI IS UP" appears, and the
  call goes out by itself.
- The wake-up call is repeated every 0.7 s for 30 s until the c64u answers – a
  sleeping c64u only listens to the WiFi at intervals. One YES is enough.
- If the c64u cannot be reached and waking is not possible, POWER reports "c64u
  NOT REACHABLE" instead of asking to power off.

## v1.5.0 – 2026-10-18

### Deutsch

**Neu: mehrere Geräte im Direktmodus an einem Tisch.** Bisher hießen alle
Direktnetze `C64uRemote-Direct` – zwei Fernbedienungen nebeneinander kamen sich
in die Quere.

- Neuer Eintrag im WLAN-Menü: **Direkt-Nr.** Jeder Druck schaltet von *-* (ohne
  Nummer) über `C64uRemote-Direct-1` bis `-9` und zurück. Der neue Name wird kurz
  angezeigt; ein laufendes Direktnetz startet sofort damit neu.
- Jede Nummer nutzt ihren eigenen Funkkanal (1, 6, 11 im Wechsel); ohne Nummer
  bleibt es bei Kanal 6.
- Am c64u den jeweiligen Netznamen eintragen. Eine `direct_ssid` mit Nummer in der `wifi.txt` wirkt genauso.

**Neu: Firmware im Browser installieren.** Für alle, die keine
Programmierumgebung einrichten möchten: Fertige Images lassen sich über
https://1mhz.de/M5-webflash/ in Chrome oder Edge per USB-Kabel auf den CoreS3 spielen (esptool-js).
Die Images enthalten keine Zugangsdaten; WLAN und c64u werden danach wie gewohnt
per Karte, `wifi.txt` oder Setup-Portal eingerichtet.

**Bedienung hakt nicht mehr, wenn der c64u fehlt.** Ist der c64u aus oder
nicht im Netz, stand der CoreS3 bisher alle 15 Sekunden für bis zu fünf Sekunden
still, während er auf eine Antwort wartete – Tasten und Menü reagierten so
lange nicht. Jetzt klopft er erst ohne Warten an (wie der M5Dial seit v1.3.1),
und erst wenn sich der c64u meldet, folgt die eigentliche Abfrage. Der CPU-Takt
wird erst nachgeladen, wenn der c64u erreichbar ist.

### English

**New: several devices in direct mode at one table.** Until now every direct
network was called `C64uRemote-Direct` – two remotes side by side got in each
other's way.

- New entry in the WiFi menu: **Direct no.** Every press steps from *-* (no
  number) through `C64uRemote-Direct-1` to `-9` and back. The new name is shown
  briefly; a running direct network restarts with it right away.
- Each number uses its own radio channel (1, 6, 11 in turn); without a number it
  stays on channel 6.
- Enter the matching network name on the c64u. A numbered `direct_ssid` in `wifi.txt` works the same way.

**New: install the firmware in the browser.** For everyone who does not want to
set up a development environment: ready-made images can be flashed onto the CoreS3
from https://1mhz.de/M5-webflash/ in Chrome or Edge over a USB cable (esptool-js). The images
contain no credentials; WiFi and the c64u are then set up as usual by card,
`wifi.txt` or setup portal.

**Operation no longer stalls when the c64u is missing.** If the c64u was off
or not on the network, the CoreS3 used to freeze for up to five seconds every 15
seconds while waiting for an answer – buttons and menu did not respond. Now it
first knocks without waiting (like the M5Dial since v1.3.1), and only when the
c64u answers does the real query follow. The CPU speed is only fetched once the
c64u is reachable.

## v1.4.0 – 2026-09-27

### Deutsch

**Neu: Direktmodus – ohne Router, z. B. auf Treffen.** Der CoreS3 spannt auf Wunsch
selbst ein WLAN auf, und der c64u meldet sich direkt bei ihm an.

- Neue Einträge im WLAN-Menü: **Direktmodus** (an/aus) und **Direkt-Netz**
  (`192.168.4.x` oder `192.168.2.x`).
- Netz `C64uRemote-Direct`, Passwort `c64ultimate`. Der CoreS3 hat die `.1`, der
  c64u bekommt per DHCP die `.64`. Eine eigene Seite zeigt, was am c64u
  einzutragen ist, und ob er schon verbunden ist.
- Meldet sich zuerst ein anderes Gerät an, sucht der CoreS3 unter den angemeldeten
  Geräten weiter, bis der c64u antwortet.
- Ein zweiter Fernbediener kann sich als normaler Client ins Direktnetz
  einbuchen und spricht den c64u dann automatisch unter der `.64` an; seine
  Heimadresse bleibt erhalten.
- Wer ein gespeichertes Netz wählt oder eine WLAN-Karte auflegt, beendet den
  Direktmodus.
- Befehlskarten `CMD:DIRECT=192.168.4`, `CMD:DIRECT=192.168.2` und
  `CMD:DIRECT=OFF`, anzulegen unter *NFC-Cmd*.
- Die `wifi.txt` kennt dafür die Zeilen `direct`, `direct_ssid`, `direct_pass`
  und `direct_net`; *Auf SD sichern* schreibt sie mit heraus.

**Neu: CoreS3 per Karte ausschalten.** Eine Befehlskarte `CMD:M5OFF` schaltet den
CoreS3 selbst aus (am Akku ganz, an USB in den Tiefschlaf) – dieselbe Karte wie beim
M5Dial. Anzulegen unter *NFC-Cmd*. In den ersten acht Sekunden nach dem Start
wird sie ignoriert.

**Verbindung zum c64u zuverlässiger.**

- Anfragen an den c64u (Abfragen, Befehle, Uploads) laufen über einen eigenen,
  schlanken HTTP-Weg: Verbindungsaufbau ohne blockierendes Warten, die Antwort
  wird vollständig gelesen; bis zu drei Verbindungsversuche mit je 1,5 s.
- Netzname und Signalstärke werden höchstens einmal pro Sekunde beim
  WLAN-Treiber abgefragt statt tausendfach.
- Das Funkfeld des NFC-Lesers ist nur noch für die kurze Kartenprobe und
  während der Kartenbearbeitung an. Beim M5Dial hatte das dauerhaft
  eingeschaltete Feld den WLAN-Empfang gestört; hier spart es vor allem Strom.

**Versionsanzeige.** Die Statusseite zeigt jetzt die Firmware-Version im Titel
(`STATUS v1.4.0`), das Startprotokoll auf der seriellen Schnittstelle ebenfalls.

Die Nummer springt von 1.2.1 direkt auf 1.4.0: 1.3.x gab es nur für den M5Dial,
ab jetzt tragen wieder alle vier Geräte denselben Stand.

### English

**New: direct mode – no router, e.g. at meetings.** On request the CoreS3 opens a
WiFi network of its own and the c64u connects to it directly.

- New entries in the WiFi menu: **Direct mode** (on/off) and **Direct net**
  (`192.168.4.x` or `192.168.2.x`).
- Network `C64uRemote-Direct`, password `c64ultimate`. The CoreS3 has `.1`, the
  c64u gets `.64` via DHCP. A page of its own shows what to enter on the c64u
  and whether it is connected yet.
- If another device joins first, the CoreS3 keeps looking among the connected
  devices until the c64u answers.
- A second remote can join the direct network as a normal client and then
  addresses the c64u at `.64` automatically; its home address is kept.
- Choosing a stored network or presenting a WiFi card ends direct mode.
- Command cards `CMD:DIRECT=192.168.4`, `CMD:DIRECT=192.168.2` and
  `CMD:DIRECT=OFF`, created under *NFC-Cmd*.
- `wifi.txt` has the lines `direct`, `direct_ssid`, `direct_pass` and
  `direct_net` for this; *Save to SD* writes them out as well.

**New: switch the CoreS3 off by card.** A command card `CMD:M5OFF` switches the
CoreS3 itself off (completely on battery, deep sleep on USB) – the same card as on
the M5Dial. Created under *NFC-Cmd*. It is ignored during the first eight
seconds after start.

**Connection to the c64u more reliable.**

- Requests to the c64u (queries, commands, uploads) go through an own, lean
  HTTP path: connecting without blocking waits, the reply is read completely;
  up to three connection attempts of 1.5 s each.
- Network name and signal strength are queried from the WiFi driver at most
  once per second instead of thousands of times.
- The NFC reader's RF field is now only on for the short card probe and while
  a card is being processed. On the M5Dial the permanently switched-on field
  disturbed WiFi reception; here it mainly saves power.

**Version display.** The status page now shows the firmware version in its title
(`STATUS v1.4.0`), and so does the boot log on the serial port.

The number jumps from 1.2.1 straight to 1.4.0: 1.3.x only existed for the M5Dial;
from now on all four devices carry the same version again.

## v1.2.1 – 2026-09-04

### Deutsch

**Stabilere Verbindung zum c64u.** Der HTTP-Server der Ultimate-Firmware weist
gelegentlich eine Verbindung ab („connection refused"), auch wenn Netz und
Adresse in Ordnung sind. Das führte bisher sofort zu *FAILED* und zu *Not
reached* in der Statuszeile.

- Ein abgewiesener Aufruf wird nach kurzer Pause **einmal automatisch
  wiederholt**. Nur bei Transportfehlern – dann ist beim c64u nichts
  angekommen, ein Befehl kann sich also nicht doppeln.
- Der zyklische Verbindungstest kostet nur noch **eine statt zwei Anfragen**,
  wenn kein Passwort hinterlegt ist. Die zweite war byte-gleich mit der ersten.
- Beim **Wiederverbinden** wird zuerst wieder das Netz versucht, mit dem es
  zuletzt geklappt hat. Sind zwei Netze gespeichert und nur eines ist
  erreichbar, wurde vorher nach jedem Aussetzer jedes zweite Mal zehn Sekunden
  am toten Netz gewartet.
- Ein Tastendruck wird **sofort** mit einem kurzen Ton bestätigt; die
  Rückmeldung über Erfolg oder Fehler kommt danach. Vorher piepte das Gerät
  erst nach dem Netzwerkaufruf – bei zähem Netz wirkte es dadurch, als sei die
  Taste nicht angekommen.

### English

**More robust connection to the c64u.** The HTTP server of the Ultimate firmware
occasionally refuses a connection ("connection refused") even though network and
address are fine. Until now that immediately produced *FAILED* and *Not reached*
in the status line.

- A refused call is **retried once automatically** after a short pause. Only on
  transport errors - nothing reached the c64u then, so a command cannot be
  doubled.
- The periodic connection test now costs **one request instead of two** when no
  password is stored. The second one was byte-identical to the first.
- When **reconnecting**, the network that last worked is tried first. With two
  networks stored of which only one is reachable, every other reconnect used to
  waste ten seconds on the dead one.
- A key press is acknowledged **immediately** with a short tone; the result,
  success or failure, follows afterwards. Previously the device only beeped
  after the network call - on a sluggish network that made it look as if the
  press had been lost.

## v1.2.0 – 2026-09-04

### Deutsch

**Neu: Akkuanzeige.** Der Ladestand ist jetzt auf einen Blick zu sehen, ohne
dass die volle Statusleiste enger wird.

- Der **Strich unter der Statusleiste** ist zugleich der Füllstandsbalken: der
  gefüllte Teil ist etwas dicker und farbig, der Rest bleibt die gedämpfte Linie.
- Rechts außen wechseln sich **`RFID`/`SD` und ein Akkusymbol mit der
  Prozentzahl** alle 15 Sekunden ab.
- Hängt das Gerät am Strom, steht ein **Ladeblitz** vor dem Symbol.
- Farben: ab 50 % grün, ab 20 % gelb, ab 10 % rot, darunter rot und blinkend.
  Am Ladekabel ist alles türkis und blinkt nie.
- Auf der **Status-Seite** steht der Ladestand zusätzlich als Text.

Der Ladestand wird höchstens alle fünf Sekunden vom Lade-IC gelesen; auf die
Bildwiederholrate wirkt sich die Anzeige nicht aus.

Firmware für M5Dial und M5StickC Plus2 ist seit v1.1.0 unverändert – die haben
keinen passenden Akku beziehungsweise keine Statusleiste.

### English

**New: battery indicator.** The charge level is now visible at a glance without
crowding the already full status bar.

- The **line below the status bar** doubles as the level gauge: the filled part
  is slightly thicker and coloured, the rest stays the dimmed line.
- At the right-hand end **`RFID`/`SD` and a battery symbol with the percentage**
  take turns every 15 seconds.
- While the device is on external power a **charge bolt** sits in front of the
  symbol.
- Colours: green from 50 %, yellow from 20 %, red from 10 %, below that red and
  blinking. On the charger everything is turquoise and never blinks.
- The **status page** shows the level as text as well.

The level is read from the charge controller at most every five seconds; the
indicator has no effect on the frame rate.

The firmware for the M5Dial and the M5StickC Plus2 is unchanged since v1.1.0 –
those have no suitable battery, respectively no status bar.

## v1.1.0 – 2026-09-03

### Deutsch

**Neu: Joystickports am C64 tauschen.** Manche Spiele wollen den Joystick in
Port 1, andere in Port 2 – jetzt lässt sich das umschalten, ohne das Kabel
umzustecken.

- Neue Kachel **JOY** auf dem Hauptbildschirm, direkt hinter *CPU*. Die untere Kachelreihe ist damit genauso voll wie die obere. Jedes Auslösen schaltet zwischen *Normal* und *Swapped* um.
- Neue Einstellung **Joystick** (hinter *Disk Drive*): zeigt den aktuellen Stand und
  schaltet durch **alle** Werte, die der c64u meldet – je nach Firmware auch
  *WASD Port 1* und *WASD Port 2*.
- Neue Befehlskarten: `CMD:JOY` schaltet um, `CMD:JOY=NORMAL`, `=SWAPPED`,
  `=WASD1`, `=WASD2` setzen fest. Beim Anlegen einer Karte stehen die
  Joystick-Werte zwischen den festen Befehlen und den CPU-Stufen; das Kürzel
  rechts (*JOY* / *CPU*) trennt die beiden Blöcke.
- Handbücher und README auf den neuen Stand gebracht.

**Hintergrund:** Die ReST-API der Ultimate-Firmware hat dafür keinen eigenen
`machine:`-Befehl. Die Belegung ist ein Konfigurationseintrag – im Test
*Joystick Swapper* in der Kategorie *U64 Specific Settings*. Gesetzt wird sie
über `PUT /v1/configs/<Kategorie>/<Eintrag>?value=…`, genau wie die CPU-Stufe.
Kategorie und Eintragsname sucht die Firmware zur Laufzeit (Schlüsselwort
„Joystick"), damit eine Umbenennung in einer künftigen Ultimate-Version nichts
kaputt macht.

### English

**New: swap the joystick ports on the C64.** Some games want the joystick in
port 1, others in port 2 – this can now be toggled without moving the cable.

- New **JOY** tile on the home screen, right after *CPU*. The lower tile row is now as full as the upper one. Every trigger toggles between *Normal* and *Swapped*.
- New setting **Joystick** (after *Disk Drive*): shows the current state and steps
  through **every** value the c64u reports – depending on the firmware also
  *WASD Port 1* and *WASD Port 2*.
- New command cards: `CMD:JOY` toggles, `CMD:JOY=NORMAL`, `=SWAPPED`, `=WASD1`,
  `=WASD2` set a fixed value. When writing a card the joystick values sit
  between the fixed commands and the CPU steps; the tag on the right
  (*JOY* / *CPU*) tells the two blocks apart.
- Manuals and README brought up to date.

**Background:** the ReST API of the Ultimate firmware has no dedicated
`machine:` command for this. The mapping is a configuration item – in testing
*Joystick Swapper* in the category *U64 Specific Settings*. It is set through
`PUT /v1/configs/<category>/<item>?value=…`, exactly like the CPU speed. The
firmware looks the category and item name up at runtime (keyword "Joystick") so
that a renaming in a future Ultimate version does not break anything.

## v1.0.0 – 2026-08-24

Erste Veröffentlichung als eigenes Repository: Firmware in deutscher und
englischer Fassung, Handbücher als PDF, MIT-Lizenz.

First release as its own repository: firmware in a German and an English
edition, manuals as PDF, MIT licence.
