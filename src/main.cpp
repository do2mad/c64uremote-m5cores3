// ============================================================================
//  C64uRemote  -  M5Stack CoreS3 / CoreS3 SE / CoreS3 Lite
//                 + Unit RFID2 (WS1850S) an Port A
// ----------------------------------------------------------------------------
//  Fernbedienung fuer den Commodore 64 Ultimate (c64u) / Ultimate64 Elite-II
//  ueber die ReST-API der Ultimate-Firmware (ab 3.11).
//
//  Basiert auf der Originalidee von Karl Prosser (@klumsy)
//      https://github.com/ReadyOS-C64/C64uRemote
//  sowie auf den Versionen fuer M5StickC Plus2, M5Dial und M5Stack Core von
//      Martin Oswald (@mad) - https://1MHz.de
//
//  Lizenz: MIT - siehe LICENSE im Projektstamm.
//    Copyright (c) 2026 Karl Prosser  (Originalprojekt C64uRemote,
//                                      https://github.com/ReadyOS-C64/C64uRemote)
//    Copyright (c) 2026 Martin Oswald (Portierung und Erweiterungen)
//
//  Diese Fassung bringt den vollen Funktionsumfang der Core-Version auf den
//  CoreS3 und stellt die Bedienung auf den kapazitiven Touchscreen um:
//
//    * Dashboard fuer 320x240: alle Kommandos direkt auf dem Hauptbildschirm
//    * REINE TOUCH-BEDIENUNG. Der CoreS3 hat keine Tasten A/B/C mehr, nur
//      POWER und RESET an der Seite. Kacheln und Listenzeilen werden direkt
//      angetippt, Listen folgen beim Wischen dem Finger, und rechts neben
//      langen Listen liegt eine ziehbare Scrollleiste. Die frei belegbaren
//      Tastenkuerzel der Core-Fassung sind ersatzlos entfallen - alle
//      Kommandos sind ohnehin Kacheln.
//    * Unit RFID2 (WS1850S, I2C 0x28) an Port A (G2 = SDA, G1 = SCL) -
//      optional
//        - Pfad einer Programmdatei auf eine NFC-Karte SCHREIBEN
//        - Pfad von der NFC-Karte LESEN, Datei von der microSD des CoreS3
//          holen und per ReST-API an den c64u senden + starten
//    * SD-Browser (Datei auch ohne Karte direkt starten)
//    * Streaming-Upload: auch grosse .d64 gehen in 1-kB-Bloecken durch
//    * WLAN-Einrichtung am Geraet (Setup > WLAN): bis zu vier Netze im NVS,
//      Netzsuche, Setup-Portal per eigenem Accesspoint, /wifi.txt auf der
//      SD-Karte laden und sichern, Zugangsdaten auf NFC-Karten. build_env.h
//      liefert nur noch die Startwerte beim allerersten Start.
//
//  Speicherhinweis: anders als der Core Basic hat der CoreS3 8 MB PSRAM.
//  Es wird deshalb ein Vollbild-Sprite (320x240x16 bit = 150 kB) im PSRAM
//  angelegt und in einem Rutsch ins Display geschoben - das ergibt
//  flimmerfreie Vollbilder und weiche Effekte. Klappt die Zuteilung nicht,
//  faellt der Code automatisch auf direktes Zeichnen zurueck.
// ============================================================================

#include <M5Unified.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_netif_sta_list.h>
#include <HTTPClient.h>
#include <lwip/sockets.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <MFRC522_I2C.h>
#include <esp_ota_ops.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <mbedtls/pk.h>
#include <mbedtls/md.h>
#include <mbedtls/base64.h>
#include <Adafruit_NeoPixel.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <strings.h>

#if __has_include("build_env.h")
#include "build_env.h"
#else
#define C64U_WIFI_SSID ""
#define C64U_WIFI_PASSWORD ""
#define C64U_TARGET_HOST "192.168.0.64"
#define C64U_TARGET_PASSWORD ""
#endif

#include "1MHz_logo_rgb565.h"

namespace {

// ---------------------------------------------------------------------------
// Firmware-Stand. Bei jeder neuen Version mitpflegen - steht auf der
// Statusseite und im Startprotokoll und gehoert zum Eintrag im CHANGELOG.
// ---------------------------------------------------------------------------
constexpr const char* kFwVersion = "1.7.0";
constexpr const char* kFwDate    = "2026-12-27";

// ---------------------------------------------------------------------------
// Zeiten und Grenzwerte
// ---------------------------------------------------------------------------
constexpr uint32_t kModalMs            = 1500;
constexpr uint32_t kApiRetryDelayMs   = 250;   // Pause vor dem zweiten Versuch
constexpr uint32_t kHttpTimeoutMs      = 3000;
// Frist fuer den Verbindungsaufbau zum c64u, je Versuch. Kommt keine
// Verbindung zustande, folgen bis zu zwei weitere Versuche (kApiConnectAttempts).
constexpr uint32_t kHttpConnectTimeoutMs = 1500;
// Im Direktnetz ist der c64u eine Funkstrecke entfernt - da genuegt 1 s.
constexpr uint32_t kHttpConnectDirectMs  = 1000;
// So oft wird ein fehlgeschlagener Verbindungsaufbau versucht (insgesamt).
constexpr uint8_t  kApiConnectAttempts   = 3;
constexpr uint32_t kWiFiRetryMs        = 10000;
constexpr uint32_t kConnectionProbeMs  = 15000;
// So lange wartet das Geraet nach einer aufgelegten WLAN-Karte auf die
// Verbindung, bevor es "Netz nicht da" meldet. Danach laeuft der Versuch
// ueber serviceWiFi ganz normal weiter.
constexpr uint32_t kWifiCardConnectMs  = 8000;
constexpr uint32_t kFrameMs            = 33;     // ~30 fps
constexpr uint32_t kStatusRefreshMs    = 1000;

// ---- Akkuanzeige --------------------------------------------------------
// Der Strich unter der Statusleiste ist zugleich der Fuellstandsbalken:
// der gefuellte Teil ist zwei Pixel hoch und farbig, der Rest bleibt die
// gedaempfte Linie. Am Ladekabel ist er tuerkis und blinkt nie.
constexpr uint32_t kBattPollMs         = 5000;   // so oft wird der Stand gelesen
constexpr uint32_t kBattBlinkMs        = 500;    // Halbperiode des Blinkens
constexpr int      kBattGreen          = 50;     // ab hier gruen
constexpr int      kBattYellow         = 20;     // ab hier gelb
constexpr uint32_t kBarSwapMs          = 15000;  // Wechsel RFID/SD <-> Akku
constexpr int      kBattBlinkAt        = 10;     // darunter rot und blinkend
constexpr uint8_t  kPowerOffConfirmDefDs = 7;   // 0,7 s (Zehntelsekunden)
constexpr uint32_t kRfidPollMs         = 250;

// ---------------------------------------------------------------------------
// Touch
//
// Der CoreS3 hat keine Tasten A/B/C mehr. Getippt wird direkt auf Kacheln,
// Listenzeilen und die Leiste am unteren Rand; lange Listen werden mit dem
// Finger geschoben oder ueber die Scrollleiste rechts gezogen.
// ---------------------------------------------------------------------------
// Weiter als so viele Pixel darf der Finger zwischen Auflegen und Abheben
// nicht wandern, damit es noch als Tipper zaehlt.
constexpr int      kTapSlopPx          = 10;
// Als Schieben gilt eine Bewegung, sobald die Liste tatsaechlich um mindestens
// eine Zeile gewandert ist - gerundet also ab einer halben Zeilenhoehe. Eine
// eigene Pixelschwelle gibt es bewusst nicht: sie wuerde nur eine Totzone
// erzeugen, in der weder geschoben noch getippt wird.
// Ein Tipper, der laenger dauert, zaehlt als langes Tippen (z. B. Ordner
// verlassen im SD-Browser).
constexpr uint32_t kLongTapMs          = 600;
// So lange bleibt eine automatisch geoeffnete Leseseite stehen, bevor sie
// zum Hauptbildschirm zurueckfaellt.
constexpr uint32_t kAutoRfidHoldMs     = 20000;
constexpr size_t   kMaxCpuChoices      = 16;
constexpr size_t   kMaxKernalChoices   = 24;
constexpr size_t   kMaxJoyChoices      = 6;
constexpr size_t   kMaxDirEntries      = 160;
constexpr size_t   kUploadChunk        = 1024;   // Bytes pro TCP-Write
constexpr uint32_t kUploadSendMs      = 10000;  // Sendefrist ab letztem Fortschritt
constexpr uint32_t kUploadReplyMs     = 15000;  // Frist fuer die Antwort nach dem Upload

// Mount-Modus fuer hochgeladene Disk-Images. "readwrite" ist die in der
// API-Doku dokumentierte Kombination fuer Uploads.
// Alternativen laut API: "unlinked" (beschreibbar, aber nichts wird
// zurueckgeschrieben) und "readonly" (schreibgeschuetzt).
constexpr const char* kMountMode = "readwrite";

// ---------------------------------------------------------------------------
// WLAN-Einrichtung
//
// Die Zugangsdaten stehen im NVS und lassen sich zur Laufzeit aendern -
// build_env.h liefert nur noch die Startwerte beim allerersten Start.
// Drei Wege fuehren zu neuen Zugangsdaten:
//   1. NFC-Karte mit einem NDEF-Text-Record
//   2. Datei /wifi.txt auf der SD-Karte
//   3. Setup-Portal: der CoreS3 macht einen eigenen Accesspoint auf
// Umgekehrt schreibt "Auf SD sichern" die gespeicherten Netze wieder als
// /wifi.txt heraus - so wandern sie ohne Tipperei auf das naechste Geraet.
// ---------------------------------------------------------------------------
constexpr size_t   kWifiProfileMax  = 4;        // gespeicherte Netze
constexpr size_t   kWifiScanMax     = 16;       // angezeigte Scan-Treffer
constexpr uint32_t kPortalIdleMs    = 300000;   // Portal nach 5 min beenden
constexpr uint32_t kPortalCloseMs   = 2500;     // Nachlauf nach dem Speichern

// Der Accesspoint des Setup-Portals. WPA2 verlangt mindestens acht Zeichen;
// das Passwort steht waehrend des Betriebs gross auf dem Display.
constexpr const char* kPortalSsid    = "C64uRemote-Setup";
constexpr const char* kPortalPass    = "c64ultimate";
constexpr uint8_t     kPortalDnsPort = 53;

// Konfigurationsdatei auf der SD-Karte
constexpr const char* kWifiFileSd    = "/wifi.txt";

// ---------------------------------------------------------------------------
// Direktmodus
//
// Fuer Treffen ohne Router: der CoreS3 spannt selbst ein WLAN auf, und der
// c64u meldet sich dort an. Der c64u kann sich nur ein Netz merken - dort wird
// also einmal SSID und Passwort des Direktnetzes eingetragen.
//
//   CoreS3  <netz>.1    Accesspoint, verteilt die Adressen per DHCP
//   c64u    <netz>.64   erste Adresse, die der DHCP-Server vergibt
//
// Meldet sich zuerst ein anderes Geraet an (z.B. ein Handy), bekommt es die
// .64 und der c64u die naechste. Dann probiert der Statustest der Reihe nach
// alle angemeldeten Geraete durch, bis sich der c64u meldet.
//
// Ein zweites Geraet (M5Dial, M5Core ...) kann sich ganz normal als WLAN-Client
// im Direktnetz anmelden. Erkennt es die SSID des Direktnetzes, spricht es den
// c64u ebenfalls unter <netz>.64 an - die Heimadresse bleibt dabei erhalten.
// ---------------------------------------------------------------------------
constexpr const char* kDirectSsidDef    = "C64uRemote-Direct";
constexpr const char* kDirectPassDef    = "c64ultimate";
constexpr const char* kDirectNetDef     = "192.168.4";
constexpr const char* kDirectNetAlt     = "192.168.2";   // zweite Wahl im Menue
constexpr uint8_t     kDirectApHost     = 1;
constexpr uint8_t     kDirectC64Host    = 64;
constexpr uint8_t     kDirectChannel    = 6;
constexpr uint8_t     kDirectMaxClients = 8;
constexpr size_t      kDirectCandMax    = 11;    // .64 + bis zu zehn Geraete
constexpr const char* kWifiFileSdBak = "/wifi.bak";

// ---------------------------------------------------------------------------
// Hardware des CoreS3
//
// Port A (Grove, rot) ist der externe I2C-Bus und traegt das Unit RFID2.
// Achtung: die Belegung ist gegenueber dem Core Basic vertauscht -
// beim CoreS3 liegt SDA auf G2 und SCL auf G1.
//
// Die microSD haengt am selben SPI-Bus wie das Display (MOSI G37, SCK G36,
// MISO G35); nur die Chipselect-Leitung ist eigen (G4). SPI.begin() wird
// deshalb ausdruecklich mit diesen Pins aufgerufen, sonst landet der Bus auf
// der Vorgabebelegung des ESP32-S3 und die Karte wird nicht gefunden.
// ---------------------------------------------------------------------------
constexpr int     kI2cSdaPin   = 2;      // Port A, gelbe Ader
constexpr int     kI2cSclPin   = 1;      // Port A, weisse Ader
constexpr uint8_t kRfidAddr    = 0x28;
constexpr int     kSdSckPin    = 36;
constexpr int     kSdMisoPin   = 35;
constexpr int     kSdMosiPin   = 37;
constexpr int     kSdCsPin     = 4;

// ---------------------------------------------------------------------------
// Statuslampe an Port B
//
// Drei SK6812 (WS2812-kompatibel) in Reihe an der gelben Ader von Port B -
// die uebliche M5Stack Unit RGB.
// Das ist eine reine Ausgangsleitung - ob wirklich eine LED dranhaengt, laesst
// sich NICHT feststellen. Steckt nichts, gehen die Daten ins Leere; das ist
// folgenlos. Wer den Pin fuer etwas anderes braucht, schaltet die Lampe im
// Setup unter "Status-LED" ab.
// ---------------------------------------------------------------------------
constexpr int      kLedPin     = 9;        // Port B, gelbe Ader
constexpr uint16_t kLedCount   = 3;
// Abstand zweier Aktualisierungen. 20 ms reichen fuer ruhiges Pulsieren und
// halten die Buslast klein - drei LEDs sind in unter 100 us hinausgeschoben.
constexpr uint32_t kLedFrameMs = 20;
// Nachleuchten eines Ereignisblitzes (Karte gelesen, Fehler)
constexpr uint32_t kLedFlashMs = 600;

// ---------------------------------------------------------------------------
// Displaygeometrie (320 x 240, Rotation 1)
// ---------------------------------------------------------------------------
// Alle Masse sind auf den Finger ausgelegt, nicht auf Tasten: groessere
// Kacheln, hoehere Listenzeilen und eine deutlich hoehere Fussleiste, weil
// deren Felder (Zurueck, Blaettern) selbst Trefferflaechen sind.
constexpr int kScrW      = 320;
constexpr int kScrH      = 240;
constexpr int kBarH      = 20;                  // Statusleiste
constexpr int kLogoY     = kBarH;               // Logo-/Effektbereich
constexpr int kLogoH     = 108;
constexpr int kTileY0    = 132;
constexpr int kTileY1    = 168;
constexpr int kTileH     = 33;
constexpr int kTileW     = 48;
constexpr int kTileGap   = 4;
constexpr int kHintY     = 204;                 // Fussleiste 36 px hoch

// Ableitung fuer die hoehenrichtige Logo-Skalierung
constexpr int kLogoDrawW = (kLogoH * kLogoSrcW) / kLogoSrcH;
constexpr int kLogoOffX  = (kScrW - kLogoDrawW) / 2;

// ---------------------------------------------------------------------------
// Kommando-Kacheln auf dem Hauptbildschirm
// ---------------------------------------------------------------------------
enum TileId : uint8_t {
  kTileReset = 0,
  kTileReboot,
  kTileUltiMenu,
  kTilePowerOff,
  kTileCpu,
  kTileKernal,
  kTileConfig,
  kTileJoySwap,
  kTileRfidRun,
  kTileSdBrowse,
  kTileStatus,
  kTileSetup,
  kTileCount
};

constexpr const char* kTileLabels[kTileCount] = {
    "RESET", "REBOOT", "MENU", "POWER", "CPU", "KERNAL",
    "CONFIG", "JOY", "RFID", "SD", "STATUS", "SETUP",
};

// Die Reihenfolge der Einstellungen steckt an mehreren Stellen (Text, Wert,
// Aktion). Damit beim Einfuegen nichts verrutscht, gibt es dafuer Namen.
enum SettingsId : uint8_t {
  kSetNfcWrite = 0,
  kSetNfcInfo,
  kSetNfcDump,
  kSetNfcRestore,
  kSetNfcRandom,       // Zufallskarte fuer ein Verzeichnis
  kSetNfcCmd,          // letzte NFC-Aktion; danach kommen Schalter
  kSetCardConfirm,     // Abfragezeit der PowerOff-Befehlskarte (NFC-Cmd)
  kSetWifi,            // Aktion, wird in activateSetting() vorab behandelt
  kSetFwUpdate,        // Firmware-Update aus dem Internet, vorab behandelt
  kSetAutoUpdate,      // taeglich im Hintergrund nach neuer Firmware sehen
  kSetAutoNfc,
  kSetPowerOffTime,
  kSetAnimations,
  kSetEffect,
  kSetFxDetail,
  kSetAnimSpeed,
  kSetEffectTime,
  kSetStaticTime,
  kSetBrightness,
  kSetLed,
  kSetLedBright,
  kSetDiskAction,
  kSetDiskDrive,
  kSetJoystick,        // Portbelegung im c64u (Config "Joystick Swapper")
  kSetBeep,
  kSetFactoryReset,
  kSetItemCount
};

// Bis hier (einschliesslich) sind es Aktionen, keine Schalter.
constexpr uint8_t kSetLastAction = kSetNfcCmd;

// NFC-Write steht bewusst an erster Stelle: nach "Setup" ist der Eintrag
// damit schon oben in der Liste und mit einem einzigen Tipper erreichbar.
constexpr const char* kSettingsItems[] = {
    "NFC-Write",
    "NFC-Info",
    "NFC-Dump",
    "NFC-Restore",
    "NFC-Zufall",
    "NFC-Cmd",
    "NFC-Cmd PowOff",
    "WLAN",
    "Firmware-Update",
    "Update-Suche",
    "Auto-NFC",
    "PowerOff Zeit",
    "Animations",
    "Effect",
    "FX Detail",
    "Anim Speed",
    "Effect Time",
    "Static Time",
    "Brightness",
    "Status-LED",
    "LED Bright",
    "Disk Action",
    "Disk Drive",
    "Joystick",
    "Beep",
    "Factory Reset",
};
constexpr size_t kSettingsCount = sizeof(kSettingsItems) / sizeof(kSettingsItems[0]);
String otaSettingValue();
// Hinweis "neue Firmware", bis die Update-Seite einmal offen war.
bool   gOtaNotice = false;
String gOtaNoticeVersion;
static_assert(kSettingsCount == static_cast<size_t>(kSetItemCount),
              "kSettingsItems und SettingsId sind aus dem Tritt geraten");

// Untermenue der WLAN-Einrichtung
enum WifiMenuId : uint8_t {
  kWifiDirect = 0,     // Direktmodus an/aus (eigener Accesspoint)
  kWifiDirectNet,      // Adressbereich des Direktnetzes
  kWifiDirectNum,      // Nummer des Direktnetzes (mehrere Geraete an einem Tisch)
  kWifiScanNow,
  kWifiFromSd,
  kWifiPortal,
  kWifiConnectSaved,
  kWifiToCard,
  kWifiToSd,
  kWifiDeleteOne,
  kWifiDeleteAll,
  kWifiMenuCount
};

constexpr const char* kWifiMenuItems[kWifiMenuCount] = {
    "Direktmodus",
    "Direkt-Netz",
    "Direkt-Nr.",
    "Netz suchen",
    "Von SD laden",
    "Setup-Portal",
    "Gespeichert",
    "Auf NFC-Karte",
    "Auf SD sichern",
    "Netz loeschen",
    "Alle loeschen",
};

enum class ScreenMode : uint8_t {
  Home,
  CpuMenu,
  Status,
  Settings,
  SdBrowser,     // Datei auswaehlen (starten oder auf Karte schreiben)
  CmdPick,       // Befehl auswaehlen, der auf eine Karte geschrieben wird
  RfidRun,       // Karte auflegen -> Pfad lesen -> starten
  RfidWrite,     // Karte auflegen -> Pfad schreiben
  RfidInfo,      // Karte auflegen -> alle Infos anzeigen
  RfidDump,      // Karte auflegen -> Inhalt auf die SD sichern
  RfidRestore,   // Karte auflegen -> Dump von der SD zurueckschreiben
  WifiMenu,      // Untermenue der WLAN-Einrichtung
  WifiScan,      // Liste der gefundenen Netze
  WifiCard,      // Karte auflegen -> WLAN-Passwort lesen
  WifiPortal,    // Setup-Accesspoint laeuft
  WifiSaved,     // gespeicherte Netze: verbinden oder loeschen
  WifiDirect,    // Direktmodus: Zugangsdaten fuer den c64u anzeigen
  KernalMenu,
  ConfigMenu,
  CfgAsk,
  CfgBrowse,
  FwUpdate,
  Busy,          // Upload laeuft, eigener Fortschrittsbildschirm
};

enum class HomeMode : uint8_t { Static, Water, RotoZoom, SineWave, Ripple, Raster };
enum class DisplayEffectMode : uint8_t { Auto, Static, Water, RotoZoom, SineWave, Ripple, Raster };
enum class AnimationSpeedMode : uint8_t { Slow, Normal, Fast };
enum class EffectDurationMode : uint8_t { Short, Normal, Long };
enum class StaticDurationMode : uint8_t { Short, Normal, Long };
enum class FxDetailMode : uint8_t { Half, Full };
enum class DiskActionMode : uint8_t { Mount, MountReset, MountRun };
enum class UploadDriveMode : uint8_t { AutoBus8, DriveA, DriveB };
// Hintergrundabfrage des RFID2 auf dem Hauptbildschirm
enum class AutoNfcMode : uint8_t { Off, Slow, Normal, Fast };

// Befehle, die statt eines Dateipfads auf einer NFC-Karte stehen koennen.
// Auf der Karte steht dann z. B. "CMD:RESET" oder "CMD:CPU=10".
enum class CardCmd : uint8_t {
  None,
  Reset,
  Reboot,
  UltiMenu,
  PowerOff,        // Argument = Bestaetigungszeit in Sekunden, 0 = sofort
  DeviceOff,       // den CoreS3 selbst ausschalten ("CMD:M5OFF")
  CpuSpeed,        // Argument = gewuenschter Wert, z. B. "10"
  JoySwap,         // Argument = Zielwert; ohne Argument wird umgeschaltet
  Kernal,          // Argument = ROM-Datei auf dem c64u, z. B. "JiffyDOS_C64.bin"
  Config,          // Argument = .cfg-Datei auf dem c64u (ohne Pfad: /Flash/config/)
  Direct,          // Argument = Netz (z. B. "192.168.4") oder OFF; ohne = umschalten
};

struct CardCommand {
  CardCmd cmd    = CardCmd::None;
  String  arg;                 // PowerOff: Sekunden, CpuSpeed: MHz, JoySwap: Ziel
  bool    hasArg = false;
};

// ---------------------------------------------------------------------------
// Datenstrukturen
// ---------------------------------------------------------------------------
struct ApiResponse {
  bool   transportOk = false;
  bool   jsonOk      = false;
  bool   apiOk       = false;
  int    httpCode    = -1;
  String body;
  String errors;
};

struct ConnectionState {
  bool   wifiConnected   = false;
  bool   targetReachable = false;
  bool   authOk          = false;
  String detail          = "Not tested";
};

struct SettingsState {
  bool               animationsEnabled = true;
  DisplayEffectMode  effectMode        = DisplayEffectMode::Auto;
  FxDetailMode       fxDetail          = FxDetailMode::Half;
  AnimationSpeedMode animationSpeed    = AnimationSpeedMode::Normal;
  EffectDurationMode effectDuration    = EffectDurationMode::Normal;
  StaticDurationMode staticDuration    = StaticDurationMode::Normal;
  uint8_t            brightness        = 160;
  DiskActionMode     diskAction        = DiskActionMode::MountRun;
  UploadDriveMode    uploadDrive       = UploadDriveMode::AutoBus8;
  bool               beepEnabled       = true;
  bool               autoUpdate        = true;
  AutoNfcMode        autoNfc           = AutoNfcMode::Normal;
  uint8_t            powerOffConfirmDs = kPowerOffConfirmDefDs;  // Zeitfenster Abfrage
  // Wie lange nach einem PowerOff-Kartenbefehl auf die Bestaetigung
  // gewartet wird (Sekunden). Die Karte muss so lange wieder aufgelegt
  // oder der Bildschirm angetippt werden.
  uint8_t            cardConfirmS      = 8;
  // Statuslampe an Port B (drei SK6812). Steckt nichts, bleibt das Ansteuern
  // folgenlos - wer den Pin anders braucht, schaltet sie hier ab.
  bool               ledEnabled        = true;
  uint8_t            ledBrightness     = 60;   // 0..255, gedaempft reicht voellig
};

struct HomeDemoState {
  HomeMode mode            = HomeMode::Static;
  uint8_t  nextEffectIndex = 0;
  uint32_t startedAtMs     = 0;
  bool     dirty           = true;
};

struct DirEntryInfo {
  String name;
  bool   isDir = false;
};

// Ein gespeichertes WLAN. Das Passwort bleibt im NVS und verlaesst das
// Geraet nur ueber das Setup-Portal (dort maskiert).
struct WifiProfile {
  String ssid;
  String pass;
};

// Ein Treffer aus dem Netzsuchlauf
struct WifiScanEntry {
  String  ssid;
  int32_t rssi = 0;
  bool    open = false;
};

struct AppState {
  ScreenMode screen        = ScreenMode::Home;
  ScreenMode returnScreen  = ScreenMode::Home;   // wohin nach Busy/RFID
  int        tileIndex     = 0;
  int        cpuIndex      = 0;
  int        settingsIndex = 0;

  // ---- c64u ----
  String cpuCategory;
  String cpuItem;
  String currentCpuValue = "Unknown";
  bool   cpuPathKnown    = false;
  String cpuWireOptions[kMaxCpuChoices];
  String cpuDisplayOptions[kMaxCpuChoices];
  size_t cpuChoiceCount = 0;
  String kernalOptions[kMaxKernalChoices];
  size_t kernalChoiceCount = 0;
  String currentKernal;
  int    kernalIndex = 0;
  uint32_t lastInteractionMs = 0;

  String joyCategory;
  String joyItem;
  String joyValue;
  bool   joyPathKnown   = false;
  String joyOptions[kMaxJoyChoices];
  size_t joyChoiceCount = 0;

  bool            configReady = false;
  ConnectionState connection  = {};
  SettingsState   settings    = {};
  HomeDemoState   home        = {};

  // ---- WLAN-Einrichtung ----
  int      wifiMenuIndex   = 0;
  int      wifiScanIndex   = 0;
  int      wifiSavedIndex  = 0;
  size_t   wifiScanCount   = 0;
  bool     wifiSavedDelete = false;   // Liste im Loeschmodus
  bool     wifiSavedToCard = false;   // Liste schreibt das Netz auf eine Karte
  String   wifiPendingSsid;           // gewaehltes Netz, wartet auf Passwort
  String   wifiHint = "Karte auflegen...";
  bool     portalActive    = false;
  uint32_t portalTouchedMs = 0;       // letzter Zugriff (Leerlauf-Abschaltung)
  uint32_t portalCloseAtMs = 0;       // 0 = kein Abschaltwunsch

  // ---- Overlay ----
  String   modalText;
  uint16_t modalColor   = TFT_WHITE;
  uint32_t modalUntilMs = 0;
  bool     modalVisibleLast = false;

  // ---- Timing ----
  uint32_t lastWiFiAttemptMs     = 0;
  uint32_t lastConnectionProbeMs = 0;
  uint32_t lastStatusDrawMs      = 0;
  int      batteryLevel          = -1;     // 0-100, negativ = kein Akku
  bool     batteryCharging       = false;
  int      vbusMilliVolt         = -1;     // -1 = Geraet meldet es nicht
  bool     batteryPolled         = false;
  uint32_t lastBatteryPollMs     = 0;
  uint32_t lastRfidPollMs        = 0;

  bool     pendingPowerOff   = false;      // Kachel: zweites B bestaetigt
  uint32_t pendingPowerOffAtMs = 0;

  // ---- Redraw-Flags ----
  bool barDirty    = true;
  bool screenDirty = true;

  // ---- SD ----
  bool         sdReady = false;
  String       sdPath  = "/";
  DirEntryInfo sdEntries[kMaxDirEntries];
  size_t       sdCount = 0;
  int          sdIndex = 0;
  uint8_t      sdPickMode = 0;          // 0 starten, 1 auf Karte schreiben, 2 Dump zurueckspielen

  // ---- RFID ----
  bool   rfidReady   = false;
  String pendingPath;                   // Pfad, der auf die Karte soll
  String pendingCardText;               // fertiger Kartentext (Befehlskarten)
  int    cmdIndex = 0;                  // Auswahl im Befehlsmenue

  // Offene Rueckfrage eines PowerOff-Kartenbefehls
  bool     cardPowerOffPending = false;
  String   cardPowerOffUid;
  uint32_t cardPowerOffUntilMs = 0;
  String pendingDump;                   // Dump-Datei, die zurueckgeschrieben wird
  String lastCardPath;                  // zuletzt von Karte gelesener Pfad
  String rfidHint = "Karte auflegen...";
  // true, wenn die Leseseite von der Hintergrundabfrage geoeffnet wurde.
  // Sie faellt dann nach kAutoRfidHoldMs von selbst zum Hauptbildschirm zurueck.
  bool     autoRfidActive  = false;
  // Bildschirm, von dem aus die Hintergrundabfrage die Leseseite geoeffnet
  // hat. Dorthin geht es danach zurueck - wer im SD-Browser blaettert, will
  // nicht auf dem Hauptbildschirm landen.
  ScreenMode autoRfidFrom = ScreenMode::Home;
  // Zustand des SD-Browsers beim Verlassen. Eine Verzeichnis- oder
  // Zufallskarte laesst resolveRandomFile() ein anderes Verzeichnis einlesen
  // und baut dabei app.sdPath/sdEntries um - ohne diese Sicherung kaeme der
  // Benutzer in einem fremden Verzeichnis heraus.
  String     autoRfidSdPath;
  int        autoRfidSdIndex   = 0;
  int        autoRfidListStart = 0;
  uint32_t autoRfidUntilMs = 0;

  static constexpr size_t kMaxInfoLines = 16;
  String infoLines[kMaxInfoLines];     // Seite 1: Zusammenfassung
  size_t infoCount = 0;
  String infoLines2[kMaxInfoLines];    // Seite 2: Rohdaten und Technik
  size_t infoCount2 = 0;
  uint8_t infoPage = 0;
  String infoUid;                      // UID der bereits eingelesenen Karte

  // ---- Upload ----
  String   busyTitle;
  String   busyDetail;
  size_t   busySent  = 0;
  size_t   busyTotal = 0;

  // ---- Statuslampe ----
  uint32_t ledNextMs    = 0;      // naechste Aktualisierung
  uint32_t ledFlashMs   = 0;      // Ereignisblitz laeuft bis hierhin
  uint32_t ledFlashRgb  = 0;      // Farbe des Blitzes
  uint32_t ledLastRgb[3] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};  // zuletzt gesetzt
  uint8_t  ledLastBright = 0xFF;
} app;

Preferences  prefs;
MFRC522_I2C  rfid(kRfidAddr, -1);
MFRC522_I2C::MIFARE_Key rfidKey;

// Statuslampe an Port B. NEO_GRB ist die Reihenfolge der SK6812 in der
// M5Stack Unit RGB; WS2812 verhalten sich identisch.
Adafruit_NeoPixel gLed(kLedCount, kLedPin, NEO_GRB + NEO_KHZ800);

// Offscreen-Puffer im PSRAM. Klappt das Anlegen nicht, wird direkt ins
// Display gezeichnet - dann zeigt gDraw auf M5.Display und pushFrame() ist
// ein Leerlauf.
M5Canvas         canvas(&M5.Display);
lgfx::LovyanGFX* gDraw      = nullptr;
bool             gUseCanvas = false;

uint16_t rowBuf[kScrW] = {};
int16_t  logoXMap[kScrW] = {};
int16_t  logoYMap[kLogoH] = {};

// ---------------------------------------------------------------------------
// Kleine Helfer
// ---------------------------------------------------------------------------
String trimCopy(const String& value) { String r = value; r.trim(); return r; }
String configString(const char* v)   { return trimCopy(v == nullptr ? "" : v); }

// ---------------------------------------------------------------------------
// Netzkonfiguration zur Laufzeit
//
// Frueher kamen SSID, Passwort und Zieladresse fest aus build_env.h. Jetzt
// stehen sie im NVS und build_env.h liefert nur noch die Startwerte, solange
// nichts gespeichert ist. Damit muss fuer ein neues WLAN nichts mehr neu
// uebersetzt werden.
// ---------------------------------------------------------------------------
WifiProfile gWifiProfiles[kWifiProfileMax];
size_t      gWifiCount = 0;
size_t      gWifiTry   = 0;      // Profil fuer den naechsten Verbindungsversuch
String      gTargetHost;
// Wake on LAN: WLAN-MAC des c64u ("AA:BB:CC:DD:EE:FF", leer = unbekannt).
// Wird beim Verbinden aus /v1/info gelernt oder kommt aus der wifi.txt.
String      gC64Mac;
bool        gWolMissing      = false;   // c64u zuletzt nicht erreicht
uint32_t    gWolMissingSince = 0;       // seit wann er fehlt
bool        gWolOffered      = false;   // Rueckfrage fuer diesen Ausfall schon gezeigt
bool        gWolAskOpen      = false;   // Rueckfrage "c64u wecken?" steht
bool        gWolAskYes       = true;    // Auswahl in der Rueckfrage
bool        gWolAskArmed     = false;   // Taste nach dem Oeffnen gedrueckt
uint32_t    gWolAskOpenedMs  = 0;
uint32_t    gWolAskUntilMs   = 0;       // schliesst sich von selbst
uint32_t    gWolWakeAtMs     = 0;       // Zeitpunkt des letzten Weckrufs
uint8_t     gWolRecheckIdx   = 0;
String normalizeMac(const String& text);
String      gTargetPass;

WifiScanEntry gWifiScan[kWifiScanMax];

// Werte aus build_env.h (nur Startwerte)
const String& buildWifiSsid()  { static const String v = configString(C64U_WIFI_SSID); return v; }
const String& buildWifiPass()  { static const String v = configString(C64U_WIFI_PASSWORD); return v; }
const String& buildHost()      { static const String v = configString(C64U_TARGET_HOST); return v; }
const String& buildHostPass()  { static const String v = configString(C64U_TARGET_PASSWORD); return v; }

// Direktmodus (siehe kDirectSsidDef). Gespeichert im selben NVS-Namensraum
// wie die WLAN-Profile.
bool   gDirectMode = false;
String gDirectSsid = kDirectSsidDef;
String gDirectPass = kDirectPassDef;
String gDirectNet  = kDirectNetDef;      // die ersten drei Stellen, z.B. "192.168.4"
String gDirectHost;                      // gerade angesprochene Adresse im Direktnetz
bool   gDirectApUp = false;              // Accesspoint des Direktmodus laeuft

String directIp(uint8_t host) { return gDirectNet + "." + String(static_cast<unsigned>(host)); }

// Drei Zahlen 0..255, durch Punkte getrennt - mehr wird nicht geprueft.
bool directNetValid(const String& net) {
  int parts = 0;
  int value = -1;
  for (size_t i = 0; i <= net.length(); ++i) {
    const char c = (i < net.length()) ? net[i] : '.';
    if (c == '.') {
      if (value < 0 || value > 255) return false;
      ++parts;
      value = -1;
    } else if (c >= '0' && c <= '9') {
      value = (value < 0 ? 0 : value * 10) + (c - '0');
      if (value > 255) return false;
    } else {
      return false;
    }
  }
  return parts == 3;
}

// Netzname und Signalstaerke der WLAN-Verbindung, hoechstens einmal pro
// Sekunde beim Treiber abgefragt. WiFi.SSID() und WiFi.RSSI() fragen bei
// JEDEM Aufruf den WLAN-Treiber (esp_wifi_sta_get_ap_info). targetHost()
// braucht den Netznamen und wird staendig aufgerufen - das waren tausende
// Treiberanfragen pro Sekunde, die den Funk unnoetig belastet haben.
constexpr uint32_t kStaInfoMs = 1000;
String   gStaSsidCache;
int32_t  gStaRssiCache = 0;
uint32_t gStaInfoMs    = 0;
bool     gStaInfoValid = false;

void refreshStaInfo() {
  const uint32_t now = millis();
  if (gStaInfoValid && now - gStaInfoMs < kStaInfoMs) return;
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    gStaSsidCache = String(reinterpret_cast<const char*>(ap.ssid));
    gStaRssiCache = ap.rssi;
  } else {
    gStaSsidCache = "";
    gStaRssiCache = 0;
  }
  gStaInfoMs    = now;
  gStaInfoValid = true;
}

const String& staSsid() {
  static const String kNone;
  if (WiFi.status() != WL_CONNECTED) { gStaInfoValid = false; return kNone; }
  refreshStaInfo();
  return gStaSsidCache;
}

int32_t staRssi() {
  if (WiFi.status() != WL_CONNECTED) { gStaInfoValid = false; return 0; }
  refreshStaInfo();
  return gStaRssiCache;
}

// Als normaler WLAN-Client im Direktnetz eines anderen Geraets angemeldet?
bool onDirectNetAsClient() {
  return !gDirectMode && !gDirectSsid.isEmpty() &&
         WiFi.status() == WL_CONNECTED && staSsid() == gDirectSsid;
}

// Netz nutzbar: im Direktmodus der eigene Accesspoint, sonst die Verbindung
// zum gespeicherten WLAN.
bool netReady() { return gDirectMode ? gDirectApUp : (WiFi.status() == WL_CONNECTED); }

const String& targetHost() {
  if (gDirectMode || onDirectNetAsClient()) return gDirectHost;
  return gTargetHost;
}
const String& targetPassword() { return gTargetPass; }

bool hasWiFiConfig()   { return gWifiCount > 0; }
bool hasTargetConfig() { return gDirectMode || !gTargetHost.isEmpty(); }
bool configReady()     { return (gDirectMode || hasWiFiConfig()) && hasTargetConfig(); }

uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

uint16_t blend565(uint16_t from, uint16_t to, float t) {
  t = std::max(0.0f, std::min(1.0f, t));
  const uint8_t fr = ((from >> 11) & 0x1Fu) << 3;
  const uint8_t fg = ((from >> 5) & 0x3Fu) << 2;
  const uint8_t fb = (from & 0x1Fu) << 3;
  const uint8_t tr = ((to >> 11) & 0x1Fu) << 3;
  const uint8_t tg = ((to >> 5) & 0x3Fu) << 2;
  const uint8_t tb = (to & 0x1Fu) << 3;
  return rgb565(static_cast<uint8_t>(fr + (tr - fr) * t),
                static_cast<uint8_t>(fg + (tg - fg) * t),
                static_cast<uint8_t>(fb + (tb - fb) * t));
}

// Farbpalette
const uint16_t kColBg      = rgb565(8, 14, 30);
const uint16_t kColPanel   = rgb565(16, 25, 42);
const uint16_t kColPanelHi = rgb565(48, 94, 164);
const uint16_t kColLine    = rgb565(66, 96, 132);
const uint16_t kColLineHi  = rgb565(184, 228, 255);
const uint16_t kColText    = rgb565(212, 226, 248);
const uint16_t kColLabel   = rgb565(156, 190, 228);
const uint16_t kColOk      = rgb565(110, 230, 170);
const uint16_t kColWarn    = rgb565(255, 190, 84);
const uint16_t kColErr     = rgb565(255, 120, 96);
const uint16_t kColInfo    = rgb565(120, 220, 255);

void beep(uint16_t freq = 2000, uint32_t ms = 40) {
  if (!app.settings.beepEnabled) return;
  M5.Speaker.tone(freq, ms);
}

void setModal(const String& text, uint16_t color, uint32_t now, uint32_t durationMs = kModalMs) {
  app.modalText    = text;
  app.modalColor   = color;
  app.modalUntilMs = now + durationMs;
  app.home.dirty   = true;
  app.screenDirty  = true;
}

bool modalVisible(uint32_t now) {
  return gWolAskOpen || (!app.modalText.isEmpty() && now <= app.modalUntilMs);
}

// Vorwaertsdeklarationen
void drawBusyScreen();
void pushFrame();
void openSdBrowser(uint8_t forCard, uint32_t now);
void drawTiles();
void setScreen(ScreenMode next, uint32_t now);
void refreshCpuValue();
void beginWiFi(uint32_t now);
ApiResponse sendApiRequest(const char* method, const String& path, bool authenticated);

// ---------------------------------------------------------------------------
// Labels fuer die Einstellungen
// ---------------------------------------------------------------------------
const char* effectLabel(DisplayEffectMode m) {
  switch (m) {
    case DisplayEffectMode::Auto:     return "Auto";
    case DisplayEffectMode::Static:   return "Static";
    case DisplayEffectMode::Water:    return "Water";
    case DisplayEffectMode::RotoZoom: return "RotoZoom";
    case DisplayEffectMode::SineWave: return "SineWave";
    case DisplayEffectMode::Ripple:   return "Ripple";
    case DisplayEffectMode::Raster:   return "Raster";
  }
  return "Auto";
}
const char* fxDetailLabel(FxDetailMode m) { return m == FxDetailMode::Full ? "Full" : "Half"; }
const char* animationSpeedLabel(AnimationSpeedMode m) {
  switch (m) {
    case AnimationSpeedMode::Slow:   return "Slow";
    case AnimationSpeedMode::Fast:   return "Fast";
    case AnimationSpeedMode::Normal: return "Normal";
  }
  return "Normal";
}
const char* effectDurationLabel(EffectDurationMode m) {
  switch (m) {
    case EffectDurationMode::Short: return "Short";
    case EffectDurationMode::Long:  return "Long";
    case EffectDurationMode::Normal:return "Normal";
  }
  return "Normal";
}
const char* staticDurationLabel(StaticDurationMode m) {
  switch (m) {
    case StaticDurationMode::Short: return "Short";
    case StaticDurationMode::Long:  return "Long";
    case StaticDurationMode::Normal:return "Normal";
  }
  return "Normal";
}
const char* diskActionLabel(DiskActionMode m) {
  switch (m) {
    case DiskActionMode::Mount:      return "Mount";
    case DiskActionMode::MountReset: return "Mnt+Reset";
    case DiskActionMode::MountRun:   return "Mnt+Run";
  }
  return "Mnt+Run";
}
// Waehlbare Zeitfenster in Zehntelsekunden: 0,5 bis 3,0 s
constexpr uint8_t kTimeSteps[] = {5, 7, 10, 15, 20, 25, 30};
constexpr size_t  kTimeStepCount = sizeof(kTimeSteps) / sizeof(kTimeSteps[0]);

uint8_t nextTimeStep(uint8_t current) {
  for (size_t i = 0; i < kTimeStepCount; ++i) {
    if (current < kTimeSteps[i]) return kTimeSteps[i];
    if (current == kTimeSteps[i]) return kTimeSteps[(i + 1) % kTimeStepCount];
  }
  return kTimeSteps[0];
}

String timeStepLabel(uint8_t ds) {
  return String(ds / 10) + "." + String(ds % 10) + "s";
}

// Bestaetigungsfenster fuer PowerOff-Kartenbefehle. Deutlich groesser als die
// Abfrage am Bildschirm, weil die Karte erst weggenommen und wieder aufgelegt
// wird.
constexpr uint8_t kCardConfirmSteps[] = {3, 5, 8, 15};
constexpr size_t  kCardConfirmCount = sizeof(kCardConfirmSteps) / sizeof(kCardConfirmSteps[0]);

uint8_t nextCardConfirm(uint8_t current) {
  for (size_t i = 0; i < kCardConfirmCount; ++i) {
    if (current < kCardConfirmSteps[i]) return kCardConfirmSteps[i];
    if (current == kCardConfirmSteps[i]) return kCardConfirmSteps[(i + 1) % kCardConfirmCount];
  }
  return kCardConfirmSteps[0];
}
String cardConfirmLabel(uint8_t s) { return String(s) + "s"; }

uint32_t powerOffConfirmMs() { return app.settings.powerOffConfirmDs * 100u; }
const char* autoNfcLabel(AutoNfcMode m) {
  switch (m) {
    case AutoNfcMode::Off:  return "Off";
    case AutoNfcMode::Slow: return "1.5s";
    case AutoNfcMode::Fast: return "0.3s";
    default:                return "0.7s";
  }
}
// Abstand zwischen zwei Hintergrundabfragen des Lesers
uint32_t autoNfcIntervalMs(AutoNfcMode m) {
  switch (m) {
    case AutoNfcMode::Off:  return 0;
    case AutoNfcMode::Slow: return 1500;
    case AutoNfcMode::Fast: return 300;
    default:                return 700;
  }
}

const char* uploadDriveLabel(UploadDriveMode m) {
  switch (m) {
    case UploadDriveMode::DriveA: return "A fest";
    case UploadDriveMode::DriveB: return "B fest";
    default:                      return "Auto (8)";
  }
}

float animationSpeedFactor(AnimationSpeedMode m) {
  switch (m) {
    case AnimationSpeedMode::Slow: return 0.65f;
    case AnimationSpeedMode::Fast: return 1.45f;
    default: return 1.0f;
  }
}
float effectDurationFactor(EffectDurationMode m) {
  switch (m) {
    case EffectDurationMode::Short: return 0.60f;
    case EffectDurationMode::Long:  return 1.60f;
    default: return 1.0f;
  }
}
float staticDurationFactor(StaticDurationMode m) {
  switch (m) {
    case StaticDurationMode::Short: return 0.60f;
    case StaticDurationMode::Long:  return 3.20f;
    default: return 1.0f;
  }
}

// Die Lampe blendet schon bei kleinen Werten kraeftig, deshalb feinere
// Abstufung im unteren Bereich als beim Display.
uint8_t nextLedBrightness(uint8_t current) {
  static const uint8_t levels[] = {10, 20, 40, 60, 90, 130, 180, 255};
  const size_t count = sizeof(levels) / sizeof(levels[0]);
  for (size_t i = 0; i < count; ++i) {
    if (current < levels[i]) return levels[i];
    if (current == levels[i]) return levels[(i + 1) % count];
  }
  return levels[0];
}

uint8_t nextBrightnessValue(uint8_t current) {
  static const uint8_t levels[] = {32, 64, 96, 128, 160, 192, 224, 255};
  const size_t count = sizeof(levels) / sizeof(levels[0]);
  for (size_t i = 0; i < count; ++i) {
    if (current < levels[i]) return levels[i];
    if (current == levels[i]) return levels[(i + 1) % count];
  }
  return levels[0];
}

void applyBrightness() { M5.Display.setBrightness(app.settings.brightness); }

// ---------------------------------------------------------------------------
// Einstellungen laden / speichern (NVS)
// ---------------------------------------------------------------------------
void loadDefaultSettings() { app.settings = SettingsState(); }

void saveSettings() {
  prefs.begin("c64uremote", false);
  prefs.putBool ("anim_on",  app.settings.animationsEnabled);
  prefs.putUChar("fx_mode",  static_cast<uint8_t>(app.settings.effectMode));
  prefs.putUChar("fx_det",   static_cast<uint8_t>(app.settings.fxDetail));
  prefs.putUChar("anim_spd", static_cast<uint8_t>(app.settings.animationSpeed));
  prefs.putUChar("fx_time",  static_cast<uint8_t>(app.settings.effectDuration));
  prefs.putUChar("st_time",  static_cast<uint8_t>(app.settings.staticDuration));
  prefs.putUChar("bright",   app.settings.brightness);
  prefs.putUChar("disk_act", static_cast<uint8_t>(app.settings.diskAction));
  prefs.putUChar("updrive",  static_cast<uint8_t>(app.settings.uploadDrive));
  prefs.putBool ("beep",     app.settings.beepEnabled);
  prefs.putBool ("ota_auto", app.settings.autoUpdate);
  prefs.putUChar("auto_nfc", static_cast<uint8_t>(app.settings.autoNfc));
  prefs.putUChar("po_time",  app.settings.powerOffConfirmDs);
  prefs.putUChar("card_cnf", app.settings.cardConfirmS);
  prefs.putBool ("led_on",   app.settings.ledEnabled);
  prefs.putUChar("led_br",   app.settings.ledBrightness);
  prefs.end();
}

void loadSettings() {
  loadDefaultSettings();
  prefs.begin("c64uremote", true);
  app.settings.animationsEnabled = prefs.getBool("anim_on", app.settings.animationsEnabled);
  const uint8_t fxMode   = prefs.getUChar("fx_mode",  static_cast<uint8_t>(app.settings.effectMode));
  const uint8_t fxDet    = prefs.getUChar("fx_det",   static_cast<uint8_t>(app.settings.fxDetail));
  const uint8_t animSpd  = prefs.getUChar("anim_spd", static_cast<uint8_t>(app.settings.animationSpeed));
  const uint8_t fxTime   = prefs.getUChar("fx_time",  static_cast<uint8_t>(app.settings.effectDuration));
  const uint8_t stTime   = prefs.getUChar("st_time",  static_cast<uint8_t>(app.settings.staticDuration));
  const uint8_t bright   = prefs.getUChar("bright",   app.settings.brightness);
  const uint8_t diskAct  = prefs.getUChar("disk_act", static_cast<uint8_t>(app.settings.diskAction));
  const uint8_t upDrive  = prefs.getUChar("updrive",  static_cast<uint8_t>(app.settings.uploadDrive));
  app.settings.beepEnabled = prefs.getBool("beep", app.settings.beepEnabled);
  app.settings.autoUpdate  = prefs.getBool("ota_auto", app.settings.autoUpdate);
  const uint8_t autoNfc    = prefs.getUChar("auto_nfc", static_cast<uint8_t>(app.settings.autoNfc));
  app.settings.powerOffConfirmDs = prefs.getUChar("po_time", app.settings.powerOffConfirmDs);
  app.settings.cardConfirmS      = prefs.getUChar("card_cnf", app.settings.cardConfirmS);
  app.settings.ledEnabled        = prefs.getBool ("led_on", app.settings.ledEnabled);
  const uint8_t ledBr            = prefs.getUChar("led_br", app.settings.ledBrightness);
  prefs.end();

  if (fxMode  <= static_cast<uint8_t>(DisplayEffectMode::Raster))   app.settings.effectMode     = static_cast<DisplayEffectMode>(fxMode);
  if (fxDet   <= static_cast<uint8_t>(FxDetailMode::Full))          app.settings.fxDetail       = static_cast<FxDetailMode>(fxDet);
  if (animSpd <= static_cast<uint8_t>(AnimationSpeedMode::Fast))    app.settings.animationSpeed = static_cast<AnimationSpeedMode>(animSpd);
  if (fxTime  <= static_cast<uint8_t>(EffectDurationMode::Long))    app.settings.effectDuration = static_cast<EffectDurationMode>(fxTime);
  if (stTime  <= static_cast<uint8_t>(StaticDurationMode::Long))    app.settings.staticDuration = static_cast<StaticDurationMode>(stTime);
  if (diskAct <= static_cast<uint8_t>(DiskActionMode::MountRun))    app.settings.diskAction     = static_cast<DiskActionMode>(diskAct);
  if (upDrive <= static_cast<uint8_t>(UploadDriveMode::DriveB))     app.settings.uploadDrive    = static_cast<UploadDriveMode>(upDrive);
  if (autoNfc <= static_cast<uint8_t>(AutoNfcMode::Fast))           app.settings.autoNfc        = static_cast<AutoNfcMode>(autoNfc);
  app.settings.brightness    = std::max<uint8_t>(32, bright);
  app.settings.ledBrightness = std::max<uint8_t>(10, ledBr);

  // Zeitfenster auf den waehlbaren Bereich begrenzen (0,5 bis 3,0 s)
  auto clampTime = [](uint8_t v, uint8_t fallback) -> uint8_t {
    return (v >= kTimeSteps[0] && v <= kTimeSteps[kTimeStepCount - 1]) ? v : fallback;
  };
  app.settings.powerOffConfirmDs = clampTime(app.settings.powerOffConfirmDs, kPowerOffConfirmDefDs);
  if (app.settings.cardConfirmS < kCardConfirmSteps[0] ||
      app.settings.cardConfirmS > kCardConfirmSteps[kCardConfirmCount - 1]) {
    app.settings.cardConfirmS = 8;
  }
}

// ---------------------------------------------------------------------------
// Logo-Sampling direkt aus dem Flash (kein RAM-Cache!)
// ---------------------------------------------------------------------------
void buildLogoMaps() {
  for (int x = 0; x < kScrW; ++x) {
    const int rel = x - kLogoOffX;
    if (rel < 0 || rel >= kLogoDrawW) {
      logoXMap[x] = -1;                       // ausserhalb -> Hintergrund
    } else {
      logoXMap[x] = static_cast<int16_t>(std::min(kLogoSrcW - 1, (rel * kLogoSrcW) / kLogoDrawW));
    }
  }
  for (int y = 0; y < kLogoH; ++y) {
    logoYMap[y] = static_cast<int16_t>(std::min(kLogoSrcH - 1, (y * kLogoSrcH) / kLogoH));
  }
}

// Hintergrund links und rechts vom hoehenrichtig skalierten Logo.
// Das Logo selbst hat einen schwarzen Grund, deshalb hier ebenfalls schwarz.
constexpr uint16_t kLogoBg = TFT_BLACK;

// x/y sind Koordinaten INNERHALB des Logobereichs (0..319 / 0..kLogoH-1)
inline uint16_t logoPixel(int x, int y) {
  if (x < 0) x = 0;
  if (x >= kScrW) x = kScrW - 1;
  if (y < 0) y = 0;
  if (y >= kLogoH) y = kLogoH - 1;
  const int sx = logoXMap[x];
  if (sx < 0) return kLogoBg;
  return pgm_read_word(&commodore_logo_rgb565[logoYMap[y] * kLogoSrcW + sx]);
}

inline int wrapCoord(int value, int limit) {
  if (limit <= 0) return 0;
  value %= limit;
  if (value < 0) value += limit;
  return value;
}

// Schiebt eine fertige Bildzeile ins Display. Bei "Half"-Detail werden die
// berechneten Pixel horizontal verdoppelt und die Zeile zweimal ausgegeben.
inline void pushLogoRow(int y, int step) {
  if (step > 1) {
    for (int x = 0; x < kScrW; x += step) {
      const uint16_t c = rowBuf[x];
      for (int k = 1; k < step && x + k < kScrW; ++k) rowBuf[x + k] = c;
    }
  }
  for (int k = 0; k < step && y + k < kLogoH; ++k) {
    gDraw->pushImage(0, kLogoY + y + k, kScrW, 1, rowBuf);
  }
}

int fxStep() { return app.settings.fxDetail == FxDetailMode::Full ? 1 : 2; }

void drawStaticLogo() {
  gDraw->startWrite();
  for (int y = 0; y < kLogoH; ++y) {
    for (int x = 0; x < kScrW; ++x) rowBuf[x] = logoPixel(x, y);
    gDraw->pushImage(0, kLogoY + y, kScrW, 1, rowBuf);
  }
  gDraw->endWrite();
}

// Wasser- / Sinus-Verzerrung (zeilenweise Verschiebung)
void drawDistortedRows(uint32_t tickMs, bool waterMode) {
  const float t    = static_cast<float>(tickMs) * 0.001f;
  const int   step = fxStep();
  const float cx   = kScrW * 0.5f;

  gDraw->startWrite();
  for (int y = 0; y < kLogoH; y += step) {
    const float baseWave   = sinf(y * 0.10f + t * (waterMode ? 8.2f : 3.2f));
    const float secondWave = sinf(y * 0.035f - t * (waterMode ? 4.9f : 2.1f));
    const float xOffset    = waterMode ? (baseWave * 13.0f + secondWave * 7.0f)
                                       : (baseWave * 9.0f + secondWave * 11.0f);
    const float yOffset    = waterMode ? (secondWave * 3.5f) : (baseWave * 3.5f);
    const float shimmer    = waterMode ? std::max(0.0f, sinf(y * 0.07f + t * 10.8f)) : 0.0f;
    const int   srcY       = static_cast<int>(y + yOffset);

    for (int x = 0; x < kScrW; x += step) {
      const int sx = static_cast<int>(cx + (static_cast<float>(x) - cx) + xOffset);
      uint16_t color = logoPixel(sx, srcY);
      if (waterMode) {
        color = blend565(color, rgb565(180, 240, 255), shimmer * 0.28f);
      } else {
        color = blend565(color, rgb565(82, 180, 255), 0.08f);
      }
      rowBuf[x] = color;
    }
    pushLogoRow(y, step);
  }
  gDraw->endWrite();
}

void drawRotoZoom(uint32_t tickMs) {
  const float t     = static_cast<float>(tickMs) * 0.001f;
  const int   step  = fxStep();
  const float srcCx = kScrW * 0.5f;
  const float srcCy = kLogoH * 0.5f;
  const float angle = t * 1.8f;
  const float zoom  = 1.33f + 0.65f * sinf(t * 1.25f);
  const float cs    = cosf(angle) / zoom;
  const float sn    = sinf(angle) / zoom;

  gDraw->startWrite();
  for (int y = 0; y < kLogoH; y += step) {
    const float py = static_cast<float>(y) - srcCy;
    for (int x = 0; x < kScrW; x += step) {
      const float px = static_cast<float>(x) - srcCx;
      const int sx = wrapCoord(static_cast<int>(srcCx + px * cs - py * sn), kScrW);
      const int sy = wrapCoord(static_cast<int>(srcCy + px * sn + py * cs), kLogoH);
      rowBuf[x] = logoPixel(sx, sy);
    }
    pushLogoRow(y, step);
  }
  gDraw->endWrite();
}

void drawRipple(uint32_t tickMs) {
  const float t    = static_cast<float>(tickMs) * 0.001f;
  const int   step = fxStep();
  const float cx   = kScrW * 0.5f;
  const float cy   = kLogoH * 0.5f;
  const float lightX = -0.58f;
  const float lightY = -0.42f;
  const float maxRadius = sqrtf(static_cast<float>(kScrW * kScrW + kLogoH * kLogoH)) * 0.5f;
  const float travel = t * 118.0f;
  const float span   = maxRadius * 2.0f;
  const float waveFreq = 0.17f;
  const float timeFreq = 15.8f;
  const float displacementScale = 26.0f;
  const float sourceX[3] = {cx, cx - 54.0f, cx + 46.0f};
  const float sourceY[3] = {cy, cy + 30.0f, cy - 26.0f};
  const float sourceWeight[3] = {1.0f, 0.46f, 0.38f};

  gDraw->startWrite();
  for (int y = 0; y < kLogoH; y += step) {
    const float fy = static_cast<float>(y);
    for (int x = 0; x < kScrW; x += step) {
      const float fx = static_cast<float>(x);
      float gradX = 0.0f, gradY = 0.0f, waveMix = 0.0f;

      for (int i = 0; i < 3; ++i) {
        const float dx = fx - sourceX[i];
        const float dy = fy - sourceY[i];
        const float radius = sqrtf(dx * dx + dy * dy) + 0.0001f;

        float reflected = fmodf(radius + travel * (0.94f + 0.08f * i), span);
        float bounceDir = 1.0f;
        if (reflected > maxRadius) {
          reflected = span - reflected;
          bounceDir = -1.0f;
        }
        const float normR   = std::min(reflected / maxRadius, 1.0f);
        const float damping = 1.0f - normR * 0.55f;
        const float wave    = reflected * waveFreq - t * (timeFreq + i * 0.8f);
        const float slope   = cosf(wave) * waveFreq * damping * bounceDir * sourceWeight[i];

        gradX   += slope * (dx / radius);
        gradY   += slope * (dy / radius);
        waveMix += sinf(wave) * damping * sourceWeight[i];
      }

      const int sx = static_cast<int>(fx - gradX * displacementScale);
      const int sy = static_cast<int>(fy - gradY * displacementScale);
      uint16_t color = logoPixel(sx, sy);

      const float shade     = std::max(0.0f, (-gradX * lightX - gradY * lightY) * 0.85f);
      const float highlight = std::min(0.48f, shade * 0.52f);
      const float shadow    = std::min(0.26f, std::max(0.0f, (gradX * lightX + gradY * lightY) * 0.36f));

      color = blend565(color, rgb565(215, 244, 255), highlight);
      color = blend565(color, rgb565(18, 44, 76), shadow);
      color = blend565(color, rgb565(120, 196, 255), std::min(0.24f, fabsf(waveMix) * 0.10f));
      rowBuf[x] = color;
    }
    pushLogoRow(y, step);
  }
  gDraw->endWrite();
}

// Rasterbalken rund um einen Kasten mit dem Logo
void drawRasterBars(uint32_t tickMs) {
  const float t = static_cast<float>(tickMs) * 0.0014f;
  const uint16_t palette[] = {rgb565(255, 92, 164), rgb565(255, 190, 94),
                              rgb565(132, 255, 184), rgb565(96, 196, 255)};

  const int innerX = 46;
  const int innerY = 16;
  const int innerW = kScrW - 2 * innerX;
  const int innerH = kLogoH - 2 * innerY;

  gDraw->startWrite();
  for (int y = 0; y < kLogoH; ++y) {
    const int band = static_cast<int>(fmodf(y + t * 140.0f, 56.0f) / 14.0f) & 3;
    const uint16_t color = palette[band];

    for (int x = 0; x < kScrW; ++x) rowBuf[x] = color;

    if (y >= innerY && y < innerY + innerH) {
      const int srcY = ((y - innerY) * kLogoH) / innerH;
      for (int x = 0; x < innerW; ++x) {
        const int srcX = kLogoOffX + (x * kLogoDrawW) / innerW;
        rowBuf[innerX + x] = logoPixel(srcX, srcY);
      }
      const bool edge = (y == innerY) || (y == innerY + innerH - 1);
      if (edge) {
        for (int x = 0; x < innerW; ++x) rowBuf[innerX + x] = rgb565(132, 170, 255);
      } else {
        rowBuf[innerX] = rgb565(132, 170, 255);
        rowBuf[innerX + innerW - 1] = rgb565(132, 170, 255);
      }
    }
    gDraw->pushImage(0, kLogoY + y, kScrW, 1, rowBuf);
  }
  gDraw->endWrite();
}

// ---------------------------------------------------------------------------
// Effekt-Ablaufsteuerung
// ---------------------------------------------------------------------------
HomeMode homeModeFromEffect(DisplayEffectMode m) {
  switch (m) {
    case DisplayEffectMode::Water:    return HomeMode::Water;
    case DisplayEffectMode::RotoZoom: return HomeMode::RotoZoom;
    case DisplayEffectMode::SineWave: return HomeMode::SineWave;
    case DisplayEffectMode::Ripple:   return HomeMode::Ripple;
    case DisplayEffectMode::Raster:   return HomeMode::Raster;
    default:                          return HomeMode::Static;
  }
}

HomeMode cycleEffectByIndex(uint8_t index) {
  switch (index % 5u) {
    case 0: return HomeMode::Water;
    case 1: return HomeMode::RotoZoom;
    case 2: return HomeMode::SineWave;
    case 3: return HomeMode::Ripple;
    default:return HomeMode::Raster;
  }
}

HomeMode selectedCycleEffect() {
  if (app.settings.effectMode == DisplayEffectMode::Auto) {
    return cycleEffectByIndex(app.home.nextEffectIndex);
  }
  return homeModeFromEffect(app.settings.effectMode);
}

HomeMode currentHomeMode() {
  if (!app.settings.animationsEnabled) return HomeMode::Static;
  if (app.settings.effectMode == DisplayEffectMode::Static) return HomeMode::Static;
  return app.home.mode;
}

uint32_t homeModeDuration(HomeMode mode) {
  uint32_t baseMs;
  switch (mode) {
    case HomeMode::Static:
      return static_cast<uint32_t>(1200.0f * staticDurationFactor(app.settings.staticDuration));
    case HomeMode::RotoZoom:
    case HomeMode::Ripple:
      baseMs = 7000;
      break;
    default:
      baseMs = 5000;
      break;
  }
  return static_cast<uint32_t>(baseMs * effectDurationFactor(app.settings.effectDuration));
}

void enterHomeMode(HomeMode mode, uint32_t now) {
  app.home.mode        = mode;
  app.home.startedAtMs = now;
  app.home.dirty       = true;
}

void resetHomeAnimation(uint32_t now) {
  app.home.nextEffectIndex = 0;
  enterHomeMode(HomeMode::Static, now);
}

void updateHomeDemo(uint32_t now) {
  if (!app.settings.animationsEnabled || app.settings.effectMode == DisplayEffectMode::Static) {
    if (app.home.mode != HomeMode::Static || app.home.startedAtMs == 0) enterHomeMode(HomeMode::Static, now);
    return;
  }
  if (app.home.startedAtMs == 0) { enterHomeMode(HomeMode::Static, now); return; }

  if (now - app.home.startedAtMs < homeModeDuration(app.home.mode)) return;

  if (app.home.mode == HomeMode::Static) {
    enterHomeMode(selectedCycleEffect(), now);
  } else {
    if (app.settings.effectMode == DisplayEffectMode::Auto) {
      app.home.nextEffectIndex = static_cast<uint8_t>((app.home.nextEffectIndex + 1) % 5u);
    }
    enterHomeMode(HomeMode::Static, now);
  }
}

void drawHomeVisual(uint32_t now) {
  const HomeMode mode = currentHomeMode();
  const uint32_t phase = now - app.home.startedAtMs;
  const uint32_t tick  = static_cast<uint32_t>(static_cast<float>(phase) *
                                              animationSpeedFactor(app.settings.animationSpeed));
  switch (mode) {
    case HomeMode::Static:   drawStaticLogo();               break;
    case HomeMode::Water:    drawDistortedRows(tick, true);  break;
    case HomeMode::SineWave: drawDistortedRows(tick, false); break;
    case HomeMode::RotoZoom: drawRotoZoom(tick);             break;
    case HomeMode::Ripple:   drawRipple(tick);               break;
    case HomeMode::Raster:   drawRasterBars(tick);           break;
  }
}

// ===========================================================================
//  ReST-API des c64u
// ===========================================================================
String urlEncode(const String& value) {
  static const char* hex = "0123456789ABCDEF";
  String encoded;
  encoded.reserve(value.length() * 3);
  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t c = static_cast<uint8_t>(value[i]);
    const bool safe = std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~';
    if (safe) {
      encoded += static_cast<char>(c);
    } else {
      encoded += '%';
      encoded += hex[(c >> 4) & 0x0F];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

String extractErrors(DynamicJsonDocument& doc) {
  if (!doc.containsKey("errors")) return "";
  String text;
  JsonArray errors = doc["errors"].as<JsonArray>();
  for (JsonVariant value : errors) {
    if (!text.isEmpty()) text += ", ";
    text += value.as<const char*>();
  }
  return text;
}

String jsonValueToString(JsonVariantConst value) {
  if (value.is<const char*>()) return String(value.as<const char*>());
  if (value.is<String>())      return value.as<String>();
  if (value.is<long>())        return String(value.as<long>());
  if (value.is<int>())         return String(value.as<int>());
  if (value.is<bool>())        return value.as<bool>() ? "Yes" : "No";
  String text;
  serializeJson(value, text);
  return text;
}

String extractDigits(const String& value) {
  String digits;
  for (size_t i = 0; i < value.length(); ++i) {
    if (std::isdigit(static_cast<unsigned char>(value[i]))) digits += value[i];
  }
  return digits;
}

// ---------------------------------------------------------------------------
// Eigener, schlanker HTTP-Weg zum c64u
// ---------------------------------------------------------------------------
// HTTPClient bzw. WiFiClient warten beim Verbindungsaufbau und beim Lesen
// blockierend. Am Heimnetz kam damit ein Grossteil der Abfragen nie an
// ("connection refused" bzw. "read Timeout"), obwohl der c64u jedem Rechner
// sofort antwortet - der Vortest dagegen, der die Verbindung ohne Warten
// immer wieder nachschaut, bekam JEDES Mal in rund 50 ms seine Antwort.
// Deshalb laufen alle Abfragen jetzt auf diese Art: Verbindung aufbauen und
// Antwort lesen, ohne im Netzwerkstapel zu warten, und die Verbindung erst
// schliessen, wenn der c64u sie selbst beendet hat.
constexpr size_t kRawMaxBody = 16384;

// Baut die Verbindung auf. 0 = steht, sonst HTTPC_ERROR_CONNECTION_REFUSED.
void rfidFieldOff();

int rawOpen(uint32_t connectMs, int* fdOut) {
  rfidFieldOff();   // WLAN braucht die Antenne (siehe rfidHoldCard)
  IPAddress ip;
  if (!ip.fromString(targetHost()) && !WiFi.hostByName(targetHost().c_str(), ip)) {
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return HTTPC_ERROR_CONNECTION_REFUSED;
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons(80);
  addr.sin_addr.s_addr = static_cast<uint32_t>(ip);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 &&
      errno != EINPROGRESS) {
    ::close(fd);
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  const uint32_t startMs = millis();
  for (;;) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    struct timeval noWait = {0, 0};
    const int ready = ::select(fd + 1, nullptr, &writable, nullptr, &noWait);
    if (ready > 0) {
      int       sockErr = -1;
      socklen_t len     = sizeof(sockErr);
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &len);
      if (sockErr != 0) { ::close(fd); return HTTPC_ERROR_CONNECTION_REFUSED; }
      break;
    }
    if (ready < 0 || millis() - startMs >= connectMs) {
      ::close(fd);
      return HTTPC_ERROR_CONNECTION_REFUSED;
    }
    delay(2);
  }
  *fdOut = fd;
  return 0;
}

// Schickt alles ab. timeoutMs gilt ab dem letzten Fortschritt.
bool rawSendAll(int fd, const uint8_t* data, size_t len, uint32_t timeoutMs) {
  size_t   done   = 0;
  uint32_t lastMs = millis();
  while (done < len) {
    const int n = ::send(fd, data + done, len - done, MSG_DONTWAIT);
    if (n > 0) {
      done  += static_cast<size_t>(n);
      lastMs = millis();
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && millis() - lastMs < timeoutMs) {
      delay(2);
      continue;
    }
    return false;
  }
  return true;
}

// Liest die Antwort, bis der c64u die Verbindung schliesst (bzw. kurz nach
// dem letzten angekuendigten Byte). Liefert den HTTP-Status oder einen
// HTTPC_ERROR_...; body erhaelt den Rumpf (hoechstens maxBody Bytes).
int rawReadResponse(int fd, uint32_t timeoutMs, String* body, size_t maxBody) {
  String   raw;
  char     buf[512];
  uint32_t lastMs        = millis();
  int      headerEnd     = -1;
  long     contentLength = -1;
  bool     complete      = false;
  bool     closed        = false;
  raw.reserve(512);
  for (;;) {
    const int n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n > 0) {
      if (raw.length() < maxBody + 1024) raw.concat(buf, static_cast<unsigned>(n));
      lastMs = millis();
      if (headerEnd < 0) {
        headerEnd = raw.indexOf("\r\n\r\n");
        if (headerEnd >= 0) {
          String head = raw.substring(0, headerEnd);
          head.toLowerCase();
          const int at = head.indexOf("content-length:");
          if (at >= 0) contentLength = head.substring(at + 15).toInt();
        }
      }
      if (headerEnd >= 0 && contentLength >= 0 &&
          static_cast<long>(raw.length()) >= headerEnd + 4 + contentLength) {
        complete = true;
      }
      continue;
    }
    if (n == 0) { closed = true; break; }   // c64u hat geschlossen / c64u closed
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const uint32_t limit = complete ? 200 : timeoutMs;
      if (millis() - lastMs >= limit) break;
      delay(2);
      continue;
    }
    closed = true;   // Fehler, meist Reset / error, usually a reset
    break;
  }
  if (raw.isEmpty()) return closed ? HTTPC_ERROR_CONNECTION_LOST : HTTPC_ERROR_READ_TIMEOUT;
  if (headerEnd < 0) return HTTPC_ERROR_NO_HTTP_SERVER;
  if (!raw.startsWith("HTTP/")) return HTTPC_ERROR_NO_HTTP_SERVER;
  const int space = raw.indexOf(' ');
  const int code  = space > 0 ? raw.substring(space + 1, space + 4).toInt() : 0;
  if (code <= 0) return HTTPC_ERROR_NO_HTTP_SERVER;

  if (body != nullptr) {
    String head = raw.substring(0, headerEnd);
    head.toLowerCase();
    String payload = raw.substring(headerEnd + 4);
    if (head.indexOf("transfer-encoding: chunked") >= 0) {
      String plain;
      int    pos = 0;
      for (;;) {
        const int eol = payload.indexOf("\r\n", pos);
        if (eol < 0) break;
        const long size = strtol(payload.substring(pos, eol).c_str(), nullptr, 16);
        if (size <= 0) break;
        plain += payload.substring(eol + 2, eol + 2 + size);
        pos = eol + 2 + size + 2;
      }
      payload = plain;
    }
    if (payload.length() > maxBody) payload.remove(maxBody);
    *body = payload;
  }
  return code;
}

// Eine komplette Anfrage: verbinden, senden, Antwort lesen, schliessen.
int rawHttpRequest(const char* method, const String& path, bool authenticated, String* body,
                   size_t maxBody, const String* payload = nullptr) {
  int fd = -1;
  const int opened = rawOpen(gDirectMode ? kHttpConnectDirectMs : kHttpConnectTimeoutMs, &fd);
  if (opened != 0) return opened;

  String req;
  req.reserve(160);
  req += method;
  req += " " + path + " HTTP/1.1\r\nHost: " + targetHost() + "\r\n";
  if (authenticated && !targetPassword().isEmpty()) req += "X-Password: " + targetPassword() + "\r\n";
  if (payload) {
    req += "Content-Type: application/json\r\nContent-Length: " + String(payload->length()) + "\r\n";
  } else if (strcmp(method, "GET") != 0) {
    req += "Content-Length: 0\r\n";
  }
  req += "Connection: close\r\n\r\n";
  if (!rawSendAll(fd, reinterpret_cast<const uint8_t*>(req.c_str()), req.length(), kHttpTimeoutMs)) {
    ::close(fd);
    return HTTPC_ERROR_SEND_HEADER_FAILED;
  }
  if (payload && !rawSendAll(fd, reinterpret_cast<const uint8_t*>(payload->c_str()), payload->length(),
                             kHttpTimeoutMs)) {
    ::close(fd);
    return HTTPC_ERROR_SEND_PAYLOAD_FAILED;
  }
  const int code = rawReadResponse(fd, kHttpTimeoutMs, body, maxBody);
  ::close(fd);
  return code;
}

ApiResponse sendApiRequestOnce(const char* method, const String& path, bool authenticated) {
  ApiResponse result;
  if (!hasTargetConfig()) { result.errors = "Target host missing"; return result; }
  if (strcmp(method, "GET") != 0 && strcmp(method, "PUT") != 0) {
    result.errors = "Unsupported method";
    return result;
  }

  String body;
  result.httpCode    = rawHttpRequest(method, path, authenticated, &body, kRawMaxBody);
  result.transportOk = result.httpCode > 0;
  if (result.transportOk) {
    result.body = body;
    DynamicJsonDocument doc(4096);
    if (deserializeJson(doc, result.body) == DeserializationError::Ok) {
      result.jsonOk = true;
      result.errors = extractErrors(doc);
      result.apiOk  = result.httpCode >= 200 && result.httpCode < 300 && result.errors.isEmpty();
    } else {
      result.apiOk = result.httpCode >= 200 && result.httpCode < 300;
    }
  } else {
    result.errors = HTTPClient::errorToString(result.httpCode);
  }
  return result;
}

// Kam keine Verbindung zustande, hat der c64u nichts erhalten - ein neuer
// Versuch ist gefahrlos, auch fuer einen PUT. Andere Fehler (z. B. keine
// Antwort mehr) werden nicht wiederholt, weil der Befehl dann womoeglich schon
// ausgefuehrt wurde.
ApiResponse sendApiRequest(const char* method, const String& path, bool authenticated) {
  ApiResponse result = sendApiRequestOnce(method, path, authenticated);
  for (uint8_t attempt = 1; attempt < kApiConnectAttempts && hasTargetConfig() &&
                            result.httpCode == HTTPC_ERROR_CONNECTION_REFUSED;
       ++attempt) {
    delay(kApiRetryDelayMs);
    result = sendApiRequestOnce(method, path, authenticated);
  }
  return result;
}

// ---------------------------------------------------------------------------
// CPU-Speed: Pfad in der Konfiguration suchen und Auswahl einlesen
// ---------------------------------------------------------------------------
String cpuLabelFromValue(const String& rawValue) {
  const String trimmed = trimCopy(rawValue);
  const String digits  = extractDigits(trimmed);
  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    if (trimCopy(app.cpuWireOptions[i]) == trimmed ||
        extractDigits(app.cpuWireOptions[i]) == digits ||
        trimCopy(app.cpuDisplayOptions[i]).equalsIgnoreCase(trimmed)) {
      return app.cpuDisplayOptions[i];
    }
  }
  if (!digits.isEmpty()) return digits + " MHz";
  return trimmed.isEmpty() ? "Unknown" : trimmed;
}

int cpuIndexFromValue(const String& rawValue) {
  const String trimmed = trimCopy(rawValue);
  const String digits  = extractDigits(trimmed);
  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    if (trimCopy(app.cpuWireOptions[i]) == trimmed ||
        extractDigits(app.cpuWireOptions[i]) == digits ||
        trimCopy(app.cpuDisplayOptions[i]).equalsIgnoreCase(trimmed)) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

void setFallbackCpuChoices() {
  static const char* fallback[] = {" 1", " 2", " 3", " 4", " 6", " 8", "10", "12",
                                   "14", "16", "20", "24", "32", "40", "48", "64"};
  app.cpuChoiceCount = std::min(kMaxCpuChoices, sizeof(fallback) / sizeof(fallback[0]));
  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    app.cpuWireOptions[i]    = fallback[i];
    app.cpuDisplayOptions[i] = trimCopy(fallback[i]) + " MHz";
  }
}

bool inspectCpuCategory(const String& category, String* itemOut, String* valueOut) {
  const ApiResponse response = sendApiRequest("GET", "/v1/configs/" + urlEncode(category), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant categoryObject = doc[category];
  if (categoryObject.isNull()) {
    for (JsonPair kv : doc.as<JsonObject>()) {
      if (String(kv.key().c_str()) != "errors" && kv.value().is<JsonObject>()) {
        categoryObject = kv.value();
        break;
      }
    }
  }
  if (categoryObject.isNull() || !categoryObject.is<JsonObject>()) return false;

  for (JsonPair kv : categoryObject.as<JsonObject>()) {
    const String key = kv.key().c_str();
    if (key.indexOf("CPU") >= 0 && key.indexOf("Speed") >= 0) {
      *itemOut  = key;
      *valueOut = jsonValueToString(kv.value());
      return true;
    }
  }
  return false;
}

bool refreshCpuChoices() {
  if (app.cpuCategory.isEmpty() || app.cpuItem.isEmpty()) { setFallbackCpuChoices(); return false; }

  const ApiResponse response = sendApiRequest(
      "GET", "/v1/configs/" + urlEncode(app.cpuCategory) + "/" + urlEncode(app.cpuItem), true);
  if (!response.apiOk) { setFallbackCpuChoices(); return false; }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) { setFallbackCpuChoices(); return false; }

  JsonVariant itemObject = doc[app.cpuCategory][app.cpuItem];
  if (itemObject.isNull()) { setFallbackCpuChoices(); return false; }

  app.cpuChoiceCount = 0;
  JsonArray values = itemObject["values"].as<JsonArray>();
  for (JsonVariant value : values) {
    if (app.cpuChoiceCount >= kMaxCpuChoices) break;
    const String wire   = jsonValueToString(value);
    const String digits = extractDigits(wire);
    app.cpuWireOptions[app.cpuChoiceCount]    = wire;
    app.cpuDisplayOptions[app.cpuChoiceCount] = digits.isEmpty() ? trimCopy(wire) : digits + " MHz";
    app.cpuChoiceCount += 1;
  }
  if (app.cpuChoiceCount == 0) { setFallbackCpuChoices(); return false; }

  app.currentCpuValue = cpuLabelFromValue(jsonValueToString(itemObject["current"]));
  return true;
}

bool resolveCpuPath(String* detailOut = nullptr) {
  if (app.cpuPathKnown) {
    if (app.cpuChoiceCount == 0) refreshCpuChoices();
    return true;
  }

  String item, value;
  if (inspectCpuCategory("U64 Specific Settings", &item, &value)) {
    app.cpuCategory     = "U64 Specific Settings";
    app.cpuItem         = item;
    app.currentCpuValue = cpuLabelFromValue(value);
    app.cpuPathKnown    = true;
    refreshCpuChoices();
    return true;
  }

  const ApiResponse listResponse = sendApiRequest("GET", "/v1/configs", true);
  if (!listResponse.apiOk) {
    if (detailOut) *detailOut = listResponse.errors.isEmpty() ? "Config list failed" : listResponse.errors;
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, listResponse.body) != DeserializationError::Ok) {
    if (detailOut) *detailOut = "Config list parse failed";
    return false;
  }

  JsonArray categories = doc["categories"].as<JsonArray>();
  for (JsonVariant valueVariant : categories) {
    const String category = valueVariant.as<const char*>();
    if (inspectCpuCategory(category, &item, &value)) {
      app.cpuCategory     = category;
      app.cpuItem         = item;
      app.currentCpuValue = cpuLabelFromValue(value);
      app.cpuPathKnown    = true;
      refreshCpuChoices();
      return true;
    }
  }
  if (detailOut) *detailOut = "CPU speed item not found";
  return false;
}

void refreshCpuValue() {
  String detail;
  if (!resolveCpuPath(&detail)) { app.currentCpuValue = detail; return; }
  refreshCpuChoices();
  app.barDirty = true;
}

// ---------------------------------------------------------------------------
// WLAN und Verbindungsstatus
// ---------------------------------------------------------------------------
// Verbindet mit dem naechsten gespeicherten Netz. Sind mehrere Profile
// hinterlegt, wandert der Versuch bei jedem Aufruf eins weiter - so werden
// nacheinander alle bekannten Netze durchprobiert.
void startDirectAp(uint32_t now);

void beginWiFi(uint32_t now) {
  if (gDirectMode) { startDirectAp(now); return; }
  if (!hasWiFiConfig()) return;
  if (gWifiTry >= gWifiCount) gWifiTry = 0;

  const WifiProfile& profile = gWifiProfiles[gWifiTry];

  // Waehrend das Setup-Portal laeuft, bleibt der Accesspoint bestehen.
  if (!app.portalActive) WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);
  WiFi.begin(profile.ssid.c_str(), profile.pass.c_str());
  app.lastWiFiAttemptMs = now;

  if (gWifiCount > 1) gWifiTry = (gWifiTry + 1) % gWifiCount;
}

int wifiProfileIndex(const String& ssid);

// Merkt sich, mit welchem Netz die Verbindung zustande kam. Nach einem
// Aussetzer wird dann zuerst wieder dieses versucht statt blind das naechste.
// Sind zwei Netze gespeichert und nur eines ist erreichbar, kostet das sonst
// jedes zweite Mal einen kompletten Wiederholungstakt.
bool gWifiNoted = false;

// ---------------------------------------------------------------------------
// Direktmodus: eigener Accesspoint
// ---------------------------------------------------------------------------
// Wie beim Setup-Portal ohne Station-Teil: eine aktive STA wuerde im
// Hintergrund nach dem Heimnetz suchen, dabei den Kanal wechseln und den c64u
// immer wieder aus dem Netz werfen.
// Nummer des Direktnetzes. Mehrere Geraete im Direktmodus an einem Tisch
// brauchen verschiedene Netznamen, sonst bucht sich ein c64u womoeglich beim
// falschen ein: "C64uRemote-Direct-1" bis "-9". Ohne Nummer bleibt der alte
// Name. Die Nummer steckt nur im Netznamen (gDirectSsid), ein ueber
// /wifi.txt frei gesetzter Name gilt als "frei" (-1).
int directNumFromSsid(const String& ssid) {
  if (ssid == kDirectSsidDef) return 0;
  const String prefix = String(kDirectSsidDef) + "-";
  if (ssid.length() == prefix.length() + 1 && ssid.startsWith(prefix)) {
    const char c = ssid[ssid.length() - 1];
    if (c >= '1' && c <= '9') return c - '0';
  }
  return -1;
}

// Funkkanal: ohne Nummer wie bisher 6, mit Nummer reihum 1, 6, 11 - die drei
// Kanaele im 2,4-GHz-Band, die sich nicht ueberlappen.
uint8_t directChannel() {
  const int num = directNumFromSsid(gDirectSsid);
  if (num <= 0) return kDirectChannel;
  static const uint8_t kChannels[3] = {1, 6, 11};
  return kChannels[(num - 1) % 3];
}

void startDirectAp(uint32_t now) {
  app.lastWiFiAttemptMs = now;
  if (app.portalActive) return;          // Portal hat Vorrang, danach geht es hier weiter

  IPAddress apIp;
  IPAddress leaseStart;
  if (!directNetValid(gDirectNet)) gDirectNet = kDirectNetDef;
  apIp.fromString(directIp(kDirectApHost));
  leaseStart.fromString(directIp(kDirectC64Host));

  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  delay(60);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  // Erst den AP starten, dann die Adressen setzen. Andersherum bleibt je nach
  // Core-Version die Vorgabe 192.168.4.1 stehen - beim Setup-Portal faellt das
  // nicht auf, weil es genau diese Adresse benutzt.
  gDirectApUp = WiFi.softAP(gDirectSsid.c_str(), gDirectPass.c_str(), directChannel(),
                            0 /*sichtbar*/, kDirectMaxClients);
  delay(100);
  // Der DHCP-Server vergibt ab <netz>.64 - wer zuerst kommt, bekommt die .64.
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  delay(60);

  gDirectHost = directIp(kDirectC64Host);
  Serial.printf("Direktmodus %s: SSID %s, IP %s, c64u %s\n",
                gDirectApUp ? "aktiv" : "FEHLER", gDirectSsid.c_str(),
                WiFi.softAPIP().toString().c_str(), gDirectHost.c_str());
}

void stopDirectAp() {
  if (!gDirectApUp) return;
  WiFi.softAPdisconnect(true);
  gDirectApUp = false;
}

// Adressen aller Geraete, die gerade am Accesspoint angemeldet sind.
size_t directStationIps(uint32_t* out, size_t maxCount) {
  wifi_sta_list_t      wifiList;
  esp_netif_sta_list_t ipList;
  memset(&wifiList, 0, sizeof(wifiList));
  memset(&ipList, 0, sizeof(ipList));
  if (esp_wifi_ap_get_sta_list(&wifiList) != ESP_OK) return 0;
  if (esp_netif_get_sta_list(&wifiList, &ipList) != ESP_OK) return 0;
  size_t count = 0;
  for (int i = 0; i < ipList.num && count < maxCount; ++i) {
    if (ipList.sta[i].ip.addr != 0) out[count++] = ipList.sta[i].ip.addr;
  }
  return count;
}

// Der c64u antwortet nicht unter der gerade versuchten Adresse: die naechste
// in Frage kommende nehmen. Reihenfolge: erst <netz>.64, dann alle
// angemeldeten Geraete. Nach der letzten geht es wieder vorne los.
//
// Hat der c64u unter der aktuellen Adresse schon einmal geantwortet, wird erst
// beim zweiten Fehlschlag in Folge gewechselt - er weist gelegentlich von sich
// aus ab (siehe sendApiRequest), das soll nicht gleich zum Adresswechsel fuehren.
String  gDirectConfirmed;
uint8_t gDirectMisses = 0;

void directConfirmHost() {
  gDirectConfirmed = gDirectHost;
  gDirectMisses    = 0;
}

void directNextCandidate() {
  if (!gDirectMode) return;
  if (gDirectHost == gDirectConfirmed && ++gDirectMisses < 2) return;
  gDirectMisses = 0;

  String   cand[kDirectCandMax];
  size_t   count = 0;
  cand[count++] = directIp(kDirectC64Host);

  uint32_t ips[kDirectCandMax - 1];
  const size_t found = directStationIps(ips, kDirectCandMax - 1);
  for (size_t i = 0; i < found && count < kDirectCandMax; ++i) {
    const String ip = IPAddress(ips[i]).toString();
    if (ip != cand[0]) cand[count++] = ip;
  }

  size_t current = 0;
  for (size_t i = 0; i < count; ++i) {
    if (cand[i] == gDirectHost) { current = i; break; }
  }
  gDirectHost = cand[(current + 1) % count];
}

// Wie staSsid(): die Zahl der Stationen hoechstens alle 500 ms beim Treiber
// erfragen - serviceWiFi() braucht sie in jedem Schleifendurchlauf.
size_t directStationCount() {
  static size_t   cached = 0;
  static uint32_t atMs   = 0;
  static bool     valid  = false;
  if (!gDirectApUp) { valid = false; return 0; }
  const uint32_t now = millis();
  if (!valid || now - atMs >= 500) {
    cached = WiFi.softAPgetStationNum();
    atMs   = now;
    valid  = true;
  }
  return cached;
}

// Nach dem Anmelden eines Geraets braucht der c64u ein paar Sekunden fuer
// DHCP und seinen HTTP-Server - der erste Test kommt dann oft zu frueh. Statt
// erst nach kConnectionProbeMs noch einmal zu fragen, wird einige Male kurz
// hintereinander nachgesehen, auf jeder Seite, bis er antwortet.
constexpr uint32_t kDirectRecheckMs    = 3000;
constexpr uint8_t  kDirectRecheckCount = 6;
uint8_t  gDirectRechecks  = 0;
uint32_t gDirectRecheckAt = 0;

void directScheduleRechecks(uint32_t now) {
  gDirectRechecks  = kDirectRecheckCount;
  gDirectRecheckAt = now + kDirectRecheckMs;
}

bool directRecheckDue(uint32_t now) {
  if (!gDirectMode || app.connection.authOk) { gDirectRechecks = 0; return false; }
  if (gDirectRechecks == 0 || static_cast<int32_t>(now - gDirectRecheckAt) < 0) return false;
  --gDirectRechecks;
  gDirectRecheckAt = now + kDirectRecheckMs;
  return true;
}

// Hat sich das letzte Geraet abgemeldet, den DHCP-Server neu starten. Er
// vergibt Adressen ueber einen Zeiger, der nur vorwaerts laeuft: Gibt der c64u
// beim Abmelden seine Adresse frei oder fragt beim Wiederkommen nach der alten,
// verliert der Server den Eintrag und nimmt die naechste (.65, .66 ...). Ein
// Neustart leert die Tabelle und stellt den Zeiger wieder auf <netz>.64.
// Nur ohne angemeldete Geraete - sonst koennte eine Adresse doppelt vergeben
// werden, weil der Server die bestehenden Zuteilungen vergisst.
void directRestartDhcp() {
  IPAddress apIp;
  IPAddress leaseStart;
  apIp.fromString(directIp(kDirectApHost));
  leaseStart.fromString(directIp(kDirectC64Host));
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  gDirectHost = directIp(kDirectC64Host);
  Serial.println("Direktmodus: alle Geraete abgemeldet, DHCP beginnt wieder bei .64");
}

void serviceWiFi(uint32_t now) {
  if (app.portalActive) return;          // Portal hat Vorrang
  if (gDirectMode) {
    // Ist der Accesspoint weg (Start fehlgeschlagen oder von aussen beendet),
    // im normalen Wiederholungstakt neu starten.
    if ((!gDirectApUp || WiFi.getMode() != WIFI_AP) &&
        (app.lastWiFiAttemptMs == 0 || now - app.lastWiFiAttemptMs >= kWiFiRetryMs)) {
      startDirectAp(now);
    }
    // Letztes Geraet weg: DHCP zuruecksetzen, damit der c64u wieder die .64 bekommt.
    static size_t lastStations = 0;
    const size_t stations = directStationCount();
    if (gDirectApUp && lastStations > 0 && stations == 0) directRestartDhcp();
    lastStations = stations;
    return;
  }
  if (!hasWiFiConfig()) return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!gWifiNoted) {
      const int index = wifiProfileIndex(staSsid());
      if (index >= 0) gWifiTry = static_cast<size_t>(index);
      gWifiNoted = true;
    }
    return;
  }
  gWifiNoted = false;
  if (app.lastWiFiAttemptMs == 0 || now - app.lastWiFiAttemptMs >= kWiFiRetryMs) beginWiFi(now);
}

// ---------------------------------------------------------------------------
// Nicht blockierender Vortest (wie beim M5Dial)
//
// Ist der c64u aus oder nicht im Netz, wartet jeder HTTP-Aufruf bis zum Ablauf
// der Verbindungsfrist (bis zu drei Versuche) - so lange steht die Schleife,
// und Tasten und Bild reagieren nicht. Solange der c64u als nicht erreichbar
// gilt, klopft der regelmaessige Statustest deshalb zuerst mit einem nicht
// blockierenden TCP-Aufbau an Port 80 an. Die Schleife laeuft dabei weiter;
// erst wenn sich der c64u meldet, folgt die eigentliche HTTP-Abfrage.
// ---------------------------------------------------------------------------
enum class ProbeState { Pending, Answered, Silent, NotPossible };

int      gProbeFd      = -1;
uint32_t gProbeStartMs = 0;
bool     gProbeSent    = false;
uint32_t gProbeSentMs  = 0;
constexpr uint32_t kProbeConnectMs = 4500;
constexpr uint32_t kProbeReplyMs   = 3000;

void probeAbort() {
  if (gProbeFd >= 0) {
    ::close(gProbeFd);
    gProbeFd = -1;
  }
  gProbeSent = false;
}

ProbeState probeStart(uint32_t now) {
  probeAbort();
  rfidFieldOff();
  // Nur mit einer reinen IP-Adresse - ein Hostname braeuchte eine blockierende
  // Namensaufloesung, dann wie bisher direkt per HTTP fragen.
  IPAddress ip;
  if (!ip.fromString(targetHost())) return ProbeState::NotPossible;

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return ProbeState::NotPossible;
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons(80);
  addr.sin_addr.s_addr = static_cast<uint32_t>(ip);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 &&
      errno != EINPROGRESS) {
    ::close(fd);
    return ProbeState::Silent;
  }
  gProbeFd      = fd;
  gProbeStartMs = now;
  return ProbeState::Pending;
}

// Schaut ohne zu warten nach, wie weit der Vortest ist. Er schickt eine
// vollstaendige Anfrage und liest die Antwort bis zum Ende: Der HTTP-Server
// im c64u bedient nur eine Verbindung zur Zeit, eine halb offene Verbindung
// soll ihn nicht aufhalten.
ProbeState probePoll(uint32_t now) {
  if (gProbeFd < 0) return ProbeState::Silent;

  if (!gProbeSent) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(gProbeFd, &writable);
    struct timeval noWait = {0, 0};
    const int ready = ::select(gProbeFd + 1, nullptr, &writable, nullptr, &noWait);
    if (ready == 0) {
      if (now - gProbeStartMs < kProbeConnectMs) return ProbeState::Pending;
      probeAbort();
      return ProbeState::Silent;
    }
    int       sockErr = -1;
    socklen_t len     = sizeof(sockErr);
    if (ready > 0) ::getsockopt(gProbeFd, SOL_SOCKET, SO_ERROR, &sockErr, &len);
    if (sockErr != 0) {
      probeAbort();
      // ECONNREFUSED: der c64u ist da und hat nur gerade abgewiesen.
      return sockErr == ECONNREFUSED ? ProbeState::Answered : ProbeState::Silent;
    }
    String req = "GET /v1/version HTTP/1.1\r\nHost: " + targetHost() + "\r\n";
    if (!targetPassword().isEmpty()) req += "X-Password: " + targetPassword() + "\r\n";
    req += "Connection: close\r\n\r\n";
    ::send(gProbeFd, req.c_str(), req.length(), 0);
    gProbeSent   = true;
    gProbeSentMs = now;
    return ProbeState::Pending;
  }

  char buf[128];
  for (;;) {
    const int n = ::recv(gProbeFd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n > 0) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        now - gProbeSentMs < kProbeReplyMs) {
      return ProbeState::Pending;
    }
    break;   // 0 = c64u hat geschlossen, sonst Fehler oder Frist abgelaufen
  }
  probeAbort();
  // Die Verbindung stand - der c64u ist da. Den Rest klaert der normale Weg.
  return ProbeState::Answered;
}

// ===========================================================================
//  Wake on LAN
// ===========================================================================
// Ab c64u-Firmware 1.2 laesst sich der c64u ueber WLAN wecken (Einstellung
// "Wake on LAN" in der Gruppe Power Settings). Geweckt wird per Magic Packet
// an die WLAN-MAC - nicht an die IP-Adresse. Die MAC meldet der c64u unter
// /v1/info als "wifi_mac"; sie wird beim Verbinden gelernt und gespeichert.
// Fehlt der c64u eine Weile, oeffnet sich auf dem Hauptbildschirm die
// Rueckfrage "c64u wecken?" mit NEIN/JA (auf die Schaltflaeche tippen) - einmal
// pro Ausfall. Die POWER-Kachel heisst dann WECKEN und oeffnet dieselbe
// Rueckfrage. Im Direktmodus geht der Weckruf an das eigene Funknetz; gefragt
// wird dort nur, wenn ein Geraet angemeldet ist (der schlafende c64u).
const uint16_t kWolColOk   = kColOk;
const uint16_t kWolColWarn = kColWarn;
const uint16_t kWolColErr  = kColErr;
constexpr uint32_t kWolAskDelayMs  = 5000;    // so lange muss der c64u fehlen
constexpr uint32_t kWolAskDirectMs = 15000;   // Direktmodus: Zeit nach der Anmeldung
constexpr uint32_t kWolAskMs       = 20000;   // Rueckfrage schliesst sich (= NEIN)
// Nach dem Weckruf so oft nachsehen, ob der c64u da ist (ms nach dem Senden)
constexpr uint32_t kWolRecheckMs[] = {4000, 8000, 13000, 20000, 30000, 45000};
constexpr uint8_t  kWolRecheckCount = sizeof(kWolRecheckMs) / sizeof(kWolRecheckMs[0]);
// Der Weckruf wird 30 s lang alle 0,7 s wiederholt (ms nach dem ersten
// Senden). Ein schlafender c64u hoert nur in Abstaenden ins WLAN; ein
// einzelnes Paketbuendel geht dann leicht verloren. Sobald er antwortet,
// hoert das Wiederholen auf.
constexpr uint32_t kWolRepeatEveryMs = 700;
constexpr uint32_t kWolRepeatForMs   = 30000;
uint32_t gWolLastRepeatMs = 0;
// JA bestaetigt, aber das WLAN steht noch nicht (z. B. direkt nach dem
// Einschalten): Der Weckruf geht raus, sobald die Verbindung da ist.
bool     gWolWakePending   = false;
uint32_t gWolPendingSince  = 0;
constexpr uint32_t kWolPendingMaxMs = 60000;   // danach aufgeben

int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Liest 12 Hex-Ziffern, Trenner (: - . Leerzeichen) sind egal.
bool parseMac(const String& text, uint8_t out[6]) {
  int digits = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (c == ':' || c == '-' || c == '.' || c == ' ') continue;
    const int v = hexNibble(c);
    if (v < 0 || digits >= 12) return false;
    if (digits % 2 == 0) out[digits / 2] = static_cast<uint8_t>(v << 4);
    else                 out[digits / 2] |= static_cast<uint8_t>(v);
    ++digits;
  }
  if (digits != 12) return false;
  bool allZero = true, allFf = true;
  for (int i = 0; i < 6; ++i) { allZero &= (out[i] == 0); allFf &= (out[i] == 0xFF); }
  return !allZero && !allFf;
}

String normalizeMac(const String& text) {
  uint8_t mac[6];
  if (!parseMac(text, mac)) return String();
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

// Neu zeichnen, wenn sich die Rueckfrage aendert bzw. der c64u kommt oder geht.
void wolAskRedraw()      { app.home.dirty = true; }
void wolMissingChanged() { app.screenDirty = true; }

bool wolAvailable() {
  return netReady() && configReady() && !gC64Mac.isEmpty();
}

// Rueckfrage und WECKEN gibt es schon, bevor das WLAN steht - gesendet wird
// dann, sobald es da ist (gWolWakePending).
bool wolCanAsk() { return configReady() && !gC64Mac.isEmpty(); }

// Solange der c64u fehlt oder (noch) nicht erreichbar ist - auch direkt nach
// dem Einschalten -, weckt Power statt auszuschalten.
bool wolTileWakes() { return wolCanAsk() && (gWolMissing || !app.connection.targetReachable); }

// Die Rueckfrage erscheint nur auf dem Hauptbildschirm.
bool wolAskScreen() {
  return app.screen == ScreenMode::Home;
}

// Im Direktmodus erst fragen, wenn ein Geraet am eigenen Accesspoint
// angemeldet ist und trotzdem eine Weile kein c64u antwortet - ein frisch
// startender c64u braucht erst DHCP und seinen HTTP-Server.
bool wolDirectReady(uint32_t now) {
  static uint32_t stationSince = 0;
  if (!gDirectMode) { stationSince = 0; return true; }
  if (directStationCount() == 0) { stationSince = 0; return false; }
  if (stationSince == 0) stationSince = now | 1u;
  return now - stationSince >= kWolAskDirectMs;
}

// Magic Packet: 6x FF, dann 16x die MAC. Geht als Broadcast ins eigene Netz
// (Port 9 und 7), dreimal - UDP kommt nicht immer an. Im Direktmodus ist das
// eigene Netz das Funknetz des CoreS3.
bool wolSendMagic(uint8_t rounds = 3) {
  uint8_t mac[6];
  if (!parseMac(gC64Mac, mac)) return false;
  uint8_t packet[102];
  memset(packet, 0xFF, 6);
  for (int i = 0; i < 16; ++i) memcpy(packet + 6 + i * 6, mac, 6);

  const IPAddress bcast = gDirectMode ? WiFi.softAPBroadcastIP() : WiFi.broadcastIP();
  const IPAddress targets[2] = {bcast, IPAddress(255, 255, 255, 255)};
  const uint16_t  ports[2]   = {9, 7};
  WiFiUDP udp;
  bool sent = false;
  for (uint8_t round = 0; round < rounds; ++round) {
    for (const IPAddress& ip : targets) {
      for (const uint16_t port : ports) {
        if (!udp.beginPacket(ip, port)) continue;
        udp.write(packet, sizeof(packet));
        if (udp.endPacket()) sent = true;
      }
    }
    if (round + 1 < rounds) delay(20);
  }
  udp.stop();
  return sent;
}

void wolWake(uint32_t now) {
  gWolOffered = true;
  if (!netReady()) {
    gWolWakePending  = true;
    gWolPendingSince = now;
    beep(1500, 40);
    setModal("WECKRUF FOLGT, SOBALD WLAN DA", kWolColWarn, now, 3000);
    return;
  }
  if (!wolSendMagic()) {
    setModal("WECKEN FEHLGESCHLAGEN", kWolColErr, now, 2000);
    return;
  }
  beep(2200, 60);
  setModal("WECKRUF GESENDET", kWolColOk, now, 2500);
  gWolWakeAtMs   = now;
  gWolLastRepeatMs = now;
  gWolRecheckIdx = 0;
}

// Rueckfrage "c64u wecken?" oeffnen. Vorauswahl JA, Druecken bestaetigt.
void wolAskOpenNow(uint32_t now) {
  gWolOffered     = true;          // pro Ausfall nur einmal von selbst
  gWolAskOpen     = true;
  gWolAskYes      = true;
  gWolAskArmed    = false;         // erst ein neuer Tastendruck zaehlt
  gWolAskOpenedMs = now;
  gWolAskUntilMs  = now + kWolAskMs;
  app.modalText   = "";
  wolAskRedraw();
  beep(1200, 60);
}

void wolAskAnswer(uint32_t now, bool yes) {
  gWolAskOpen = false;
  wolAskRedraw();
  if (yes) wolWake(now);
  else     beep(1500, 20);
}

// Auswahl in der Rueckfrage aendern (JA = true).
void wolAskSelect(bool yes, uint32_t now) {
  gWolAskUntilMs = now + kWolAskMs;
  if (gWolAskYes == yes) return;
  gWolAskYes = yes;
  beep(1700, 12);
  wolAskRedraw();
}

// Wird bei jedem fehlgeschlagenen Verbindungsversuch aufgerufen.
void wolOnTargetMissing(uint32_t now) {
  if (gWolMissing) return;
  gWolMissing      = true;
  gWolMissingSince = now;
  wolMissingChanged();
}

// Holt die WLAN-MAC aus /v1/info (ab c64u-Firmware 1.2) und speichert sie.
void wolLearnMac() {
  const ApiResponse info = sendApiRequest("GET", "/v1/info", true);
  if (!info.jsonOk) return;
  DynamicJsonDocument doc(1024);
  if (deserializeJson(doc, info.body) != DeserializationError::Ok) return;
  const String mac = normalizeMac(String(doc["wifi_mac"] | ""));
  if (mac.isEmpty() || mac == gC64Mac) return;
  gC64Mac = mac;
  prefs.begin("c64unet", false);
  prefs.putString("cmac", gC64Mac);
  prefs.end();
}

// Laeuft in jedem loop()-Durchlauf.
void wolService(uint32_t now) {
  // Steht die Verbindung neu, die MAC des c64u abholen.
  static bool wasOk = false;
  const bool ok = app.connection.wifiConnected && app.connection.authOk;
  if (ok && !wasOk) wolLearnMac();
  wasOk = ok;

  const bool directReady = wolDirectReady(now);
  if (app.connection.targetReachable) {
    if (gWolMissing) { gWolMissing = false; wolMissingChanged(); }
    gWolOffered  = false;     // beim naechsten Ausfall wieder fragen
    gWolWakeAtMs = 0;
    gWolWakePending = false;
    if (gWolAskOpen) { gWolAskOpen = false; wolAskRedraw(); }     // er ist von selbst gekommen
  }

  // Vorgemerkten Weckruf senden, sobald das WLAN steht.
  if (gWolWakePending) {
    if (netReady()) {
      gWolWakePending = false;
      wolWake(now);
    } else if (now - gWolPendingSince >= kWolPendingMaxMs) {
      gWolWakePending = false;
    }
  }

  if (gWolAskOpen) {
    if (!wolCanAsk() || !wolAskScreen() ||
        static_cast<int32_t>(now - gWolAskUntilMs) >= 0) {
      gWolAskOpen = false;
      wolAskRedraw();
    }
  } else if (gWolMissing && !gWolOffered && gWolWakeAtMs == 0 && directReady &&
             wolAvailable() && wolAskScreen() && !modalVisible(now) &&
             now - gWolMissingSince >= kWolAskDelayMs) {
    wolAskOpenNow(now);
  }

  // Weckruf wiederholen, bis der c64u antwortet (siehe kWolRepeatEveryMs).
  if (gWolWakeAtMs != 0 && !app.connection.targetReachable &&
      now - gWolWakeAtMs < kWolRepeatForMs && now - gWolLastRepeatMs >= kWolRepeatEveryMs) {
    gWolLastRepeatMs = now;
    wolSendMagic(1);
  }

  // Nach dem Weckruf in kurzen Abstaenden anklopfen statt alle 15 s.
  if (gWolWakeAtMs != 0) {
    if (gWolRecheckIdx >= kWolRecheckCount) {
      gWolWakeAtMs = 0;
    } else if (now - gWolWakeAtMs >= kWolRecheckMs[gWolRecheckIdx]) {
      ++gWolRecheckIdx;
      if (gProbeFd < 0) app.lastConnectionProbeMs = 0;
    }
  }
}

void markTargetMissing() {
  app.connection.targetReachable = false;
  app.connection.authOk          = false;
  app.connection.detail          = "Target unreachable";
  directNextCandidate();
  wolOnTargetMissing(millis());
}

// Entscheidet, ob die (blockierende) HTTP-Statusabfrage jetzt laufen soll.
// Gilt der c64u als nicht erreichbar, wird erst nicht blockierend angeklopft.
bool probeDue(uint32_t now) {
  if (gProbeFd >= 0) {
    const ProbeState state = probePoll(now);
    if (state == ProbeState::Pending) return false;
    if (state == ProbeState::Silent) { markTargetMissing(); return false; }
    return true;
  }
  if (app.lastConnectionProbeMs != 0 && now - app.lastConnectionProbeMs < kConnectionProbeMs) {
    return false;
  }
  if (app.connection.targetReachable) return true;
  app.lastConnectionProbeMs = now;
  const ProbeState state = probeStart(now);
  if (state == ProbeState::NotPossible) return true;
  if (state == ProbeState::Silent) markTargetMissing();
  return false;
}

void refreshConnectionStatus(uint32_t now, bool force = false) {
  const bool wasOk   = app.connection.wifiConnected && app.connection.authOk;
  const bool wasWifi = app.connection.wifiConnected;
  app.connection.wifiConnected = netReady();

  // Direktmodus: meldet sich ein neues Geraet am Accesspoint an, ist das
  // meist der c64u - dann sofort nachsehen, wieder beginnend bei <netz>.64.
  static size_t lastStations = 0;
  const size_t stations = directStationCount();
  if (gDirectMode && stations != lastStations) {
    app.barDirty    = true;
    app.screenDirty = true;
    if (stations > lastStations && !app.connection.authOk) {
      gDirectHost = directIp(kDirectC64Host);
      force       = true;
      directScheduleRechecks(now);
    }
  }
  lastStations = stations;
  // Nachpruefung nach dem Anmelden (siehe directRecheckDue)
  if (directRecheckDue(now)) force = true;

  if (gDirectMode && app.connection.wifiConnected && stations == 0) {
    // Niemand angemeldet - dann braucht es auch keinen Versuch.
    gDirectHost                    = directIp(kDirectC64Host);
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "Direkt: c64u nicht angemeldet";
    // Ist der c64u ausgeschaltet, meldet er sich ab - er fehlt dann, und
    // POWER weckt statt auszuschalten.
    wolOnTargetMissing(now);
  } else if (!configReady()) {
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = hasWiFiConfig() ? "c64u-Adresse fehlt"
                                                     : "Setup > WLAN einrichten";
  } else if (!app.connection.wifiConnected) {
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "WiFi disconnected";
  } else if (force || probeDue(now)) {
    probeAbort();
    app.lastConnectionProbeMs = now;

    const ApiResponse reach = sendApiRequest("GET", "/v1/version", false);
    app.connection.targetReachable = reach.transportOk;
    // Ein c64u antwortet auf /v1/version mit JSON - oder, wenn er ein Passwort
    // verlangt und keins mitkam, mit 401/403.
    const bool looksLikeC64u = reach.jsonOk || reach.httpCode == 401 || reach.httpCode == 403;
    if (gDirectMode && looksLikeC64u) directConfirmHost();
    if (!reach.transportOk) {
      app.connection.authOk = false;
      app.connection.detail = reach.errors.isEmpty() ? "Target unreachable" : reach.errors;
      wolOnTargetMissing(now);
      directNextCandidate();                 // im Direktmodus naechste Adresse probieren
    } else if (gDirectMode && !looksLikeC64u) {
      // Im Direktnetz hat zwar jemand geantwortet, aber kein c64u - weitersuchen.
      app.connection.targetReachable = false;
      app.connection.authOk          = false;
      app.connection.detail          = "Direkt: kein c64u unter " + gDirectHost;
      directNextCandidate();
    } else if (targetPassword().isEmpty()) {
      // Ohne hinterlegtes Passwort waere die zweite Anfrage byte-gleich mit
      // der ersten - der Header X-Password wird ja nur gesetzt, wenn eines da
      // ist. Jede gesparte Anfrage macht auf dem c64u Platz fuer ein zweites
      // Geraet im Netz.
      app.connection.authOk = reach.apiOk;
      app.connection.detail = reach.apiOk ? "Reachable + auth ok"
                                          : (reach.errors.isEmpty() ? "Auth failed" : reach.errors);
    } else {
      const ApiResponse auth = sendApiRequest("GET", "/v1/version", true);
      app.connection.authOk = auth.apiOk;
      app.connection.detail = auth.apiOk ? "Reachable + auth ok"
                                         : (auth.errors.isEmpty() ? "Auth failed" : auth.errors);
    }
  }

  // Der Core zeichnet Listenseiten nur bei screenDirty neu. Kommt die
  // Verbindung im Hintergrund zustande, muessen WLAN-Menue, Netzliste,
  // Settings und Statusseite ihren Zustand aber sofort zeigen.
  const bool isOk = app.connection.wifiConnected && app.connection.authOk;
  if (isOk != wasOk || app.connection.wifiConnected != wasWifi) {
    app.barDirty    = true;
    app.screenDirty = true;
  }
}

// ===========================================================================
//  Statuslampe (SK6812 an Port B)
//
//  Die Lampe zeigt in einer Farbe dasselbe wie der Punkt links in der
//  Statusleiste, dazu ein paar Bewegungen, die man auch aus dem Augenwinkel
//  erkennt:
//
//    rot            kein WLAN
//    blau           WLAN da, c64u antwortet nicht
//    gelb           c64u erreichbar, Passwort stimmt nicht
//    gruen          alles verbunden
//    magenta lauf   Setup-Portal laeuft
//    cyan balken    Datei wird in den c64u geladen; die drei LEDs sind ein
//                   Fortschrittsbalken, der laufende Abschnitt pulsiert
//    kurzer Blitz   NFC-Karte gelesen (gruen) bzw. Fehler (rot)
//
//  Steckt keine LED an Port B, laufen die Daten ins Leere - das stoert nicht.
//  Erkennen laesst sich das nicht, deshalb der Schalter "Status-LED" im Setup.
// ===========================================================================
uint32_t ledRgb(uint8_t r, uint8_t g, uint8_t b) {
  return (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | b;
}

// Farbe abdunkeln. `scale` ist 0..255 und wirkt auf alle drei Kanaele.
uint32_t ledScale(uint32_t rgb, uint8_t scale) {
  const uint16_t r = ((rgb >> 16) & 0xFF) * scale / 255;
  const uint16_t g = ((rgb >> 8) & 0xFF) * scale / 255;
  const uint16_t b = (rgb & 0xFF) * scale / 255;
  return ledRgb(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
}

// Dreieckskurve 0..255..0 ueber `periodMs`. Ergibt ein ruhiges Atmen ohne
// Gleitkomma und ohne Tabelle.
uint8_t ledPulse(uint32_t now, uint32_t periodMs) {
  const uint32_t phase = now % periodMs;
  const uint32_t half  = periodMs / 2;
  const uint32_t up    = (phase < half) ? phase : (periodMs - phase);
  return static_cast<uint8_t>((up * 255) / half);
}

// Ereignisblitz anfordern. Wird von der Kartenverarbeitung benutzt.
//
// ledFlashMs == 0 heisst ausdruecklich "kein Blitz". Ohne dieses Kennzeichen
// bliebe der alte Zeitpunkt fuer immer stehen, und der Vergleich
// (int32_t)(now - ledFlashMs) < 0 wuerde nach rund 25 Tagen Laufzeit wieder
// wahr - die Lampe zeigte dann wochenlang die alte Blitzfarbe.
void ledFlash(uint32_t rgb) {
  app.ledFlashRgb = rgb;
  app.ledFlashMs  = millis() + kLedFlashMs;
  if (app.ledFlashMs == 0) app.ledFlashMs = 1;
}

// Farbe, die dem aktuellen Verbindungszustand entspricht
uint32_t ledConnectionColour() {
  if (!app.connection.wifiConnected)   return ledRgb(255, 0, 0);      // rot
  if (!app.connection.targetReachable) return ledRgb(0, 80, 255);     // blau
  if (!app.connection.authOk)          return ledRgb(255, 170, 0);    // gelb
  return ledRgb(0, 255, 80);                                          // gruen
}

void serviceLed(uint32_t now) {
  if (!app.settings.ledEnabled) {
    // Einmal ausschalten, danach nichts mehr senden.
    if (app.ledLastRgb[0] != 0 || app.ledLastRgb[1] != 0 || app.ledLastRgb[2] != 0) {
      for (uint16_t i = 0; i < kLedCount; ++i) {
        gLed.setPixelColor(i, 0);
        app.ledLastRgb[i] = 0;
      }
      gLed.show();
    }
    return;
  }

  if (static_cast<int32_t>(now - app.ledNextMs) < 0) return;
  app.ledNextMs = now + kLedFrameMs;

  uint32_t rgb[kLedCount] = {0, 0, 0};

  const bool flashOn = (app.ledFlashMs != 0) &&
                       (static_cast<int32_t>(now - app.ledFlashMs) < 0);
  if (!flashOn) app.ledFlashMs = 0;      // abgelaufenen Blitz vergessen

  if (flashOn) {
    // Ereignisblitz hat Vorrang, betrifft alle drei und klingt aus.
    const uint32_t leftMs = app.ledFlashMs - now;
    const uint32_t c = ledScale(app.ledFlashRgb,
                                static_cast<uint8_t>((leftMs * 255) / kLedFlashMs));
    for (uint16_t i = 0; i < kLedCount; ++i) rgb[i] = c;

  } else if (app.screen == ScreenMode::Busy) {
    // Upload: die drei LEDs sind ein Fortschrittsbalken. Erledigte Abschnitte
    // leuchten voll, der gerade laufende pulsiert, der Rest bleibt dunkel.
    // Ist die Dateigroesse unbekannt, laeuft stattdessen ein Lauflicht.
    const uint32_t base = ledRgb(0, 220, 255);
    if (app.busyTotal > 0) {
      // Fortschritt in 256steln je LED, damit die Rechnung ganzzahlig
      // bleibt: 0 .. kLedCount*256
      const uint32_t done = (256ULL * kLedCount * app.busySent) / app.busyTotal;
      for (uint16_t i = 0; i < kLedCount; ++i) {
        const uint32_t lo = 256u * i;
        if (done >= lo + 256u) {
          rgb[i] = base;                                    // fertig
        } else if (done > lo || i == 0) {
          // Die erste LED pulsiert schon bei 0 % mit - sonst saehe der Start
          // eines Uploads aus, als waere die Lampe kaputt.
          // Der laufende Abschnitt pulsiert, damit man sieht, dass es weitergeht
          const uint8_t fill = static_cast<uint8_t>(60 + (done - lo) * 195 / 256);
          const uint8_t puls = static_cast<uint8_t>(120 + ledPulse(now, 500) * 135 / 255);
          rgb[i] = ledScale(base, static_cast<uint8_t>((fill * puls) / 255));
        } else {
          rgb[i] = 0;                                       // noch nichts
        }
      }
    } else {
      const uint16_t active = (now / 160) % kLedCount;
      for (uint16_t i = 0; i < kLedCount; ++i) {
        rgb[i] = (i == active) ? base : ledScale(base, 25);
      }
    }

  } else if (app.portalActive) {
    // Portal: magentafarbenes Lauflicht, deutlich langsamer als der Upload.
    const uint32_t base   = ledRgb(255, 0, 200);
    const uint16_t active = (now / 400) % kLedCount;
    for (uint16_t i = 0; i < kLedCount; ++i) {
      rgb[i] = (i == active) ? ledScale(base, 60 + ledPulse(now, 1600) * 195 / 255)
                             : ledScale(base, 25);
    }

  } else {
    // Verbindungszustand: alle drei in derselben Farbe.
    const uint32_t c = ledConnectionColour();
    for (uint16_t i = 0; i < kLedCount; ++i) rgb[i] = c;
  }

  // Nur senden, wenn sich wirklich etwas geaendert hat.
  bool changed = (app.settings.ledBrightness != app.ledLastBright);
  for (uint16_t i = 0; i < kLedCount && !changed; ++i) changed = (rgb[i] != app.ledLastRgb[i]);
  if (!changed) return;

  app.ledLastBright = app.settings.ledBrightness;
  gLed.setBrightness(app.settings.ledBrightness);
  for (uint16_t i = 0; i < kLedCount; ++i) {
    app.ledLastRgb[i] = rgb[i];
    gLed.setPixelColor(i, gLed.Color((rgb[i] >> 16) & 0xFF, (rgb[i] >> 8) & 0xFF, rgb[i] & 0xFF));
  }
  gLed.show();
}

bool requireNetwork(uint32_t now) {
  if (netReady()) return true;
  beginWiFi(now);
  setModal("NO WIFI", kColWarn, now);
  return false;
}

// ---------------------------------------------------------------------------
// Einfache Maschinen-Kommandos
// ---------------------------------------------------------------------------
void clearPendingPowerOff() { app.pendingPowerOff = false; }

void simpleCommand(const char* path, const String& okText, const String& failText,
                   uint16_t okColor, uint32_t now) {
  if (!requireNetwork(now)) return;
  const ApiResponse response = sendApiRequest("PUT", path, true);
  if (response.apiOk) {
    beep(2400, 40);
    setModal(okText, okColor, now);
  } else {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? failText : response.errors, kColErr, now, 2000);
  }
}

void performReset(uint32_t now)      { clearPendingPowerOff(); simpleCommand("/v1/machine:reset", "RESET", "RESET FAILED", kColOk, now); }
void performHardReset(uint32_t now)  { clearPendingPowerOff(); simpleCommand("/v1/machine:reboot", "REBOOT", "REBOOT FAILED", kColWarn, now); }
void performMenuButton(uint32_t now) { clearPendingPowerOff(); simpleCommand("/v1/machine:menu_button", "ULTIMATE MENU", "MENU FAILED", kColInfo, now); }

void performPowerOff(uint32_t now) {
  clearPendingPowerOff();
  simpleCommand("/v1/machine:poweroff", "POWER OFF", "POWEROFF FAILED", kColWarn, now);
}

void requestPowerOff(uint32_t now) {
  // Ohne erreichbaren c64u gibt es nichts auszuschalten.
  if (!app.connection.targetReachable) {
    app.pendingPowerOff = false;
    setModal("c64u NICHT ERREICHBAR", kColErr, now, 2000);
    return;
  }
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs <= powerOffConfirmMs())) {
    performPowerOff(now);
    return;
  }
  app.pendingPowerOff     = true;
  app.pendingPowerOffAtMs = now;
  beep(900, 60);
  setModal("POWER OFF? NOCHMAL TIPPEN!", kColWarn, now, powerOffConfirmMs());
}

void setCpuSpeed(int cpuIndex, uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;

  String detail;
  if (!resolveCpuPath(&detail)) { setModal(detail, kColErr, now, 2000); return; }
  if (app.cpuChoiceCount == 0) refreshCpuChoices();

  const int idx = std::max(0, std::min(cpuIndex, static_cast<int>(app.cpuChoiceCount) - 1));
  const String displayValue = app.cpuDisplayOptions[idx];
  const String path = "/v1/configs/" + urlEncode(app.cpuCategory) + "/" + urlEncode(app.cpuItem)
                    + "?value=" + urlEncode(app.cpuWireOptions[idx]);

  const ApiResponse response = sendApiRequest("PUT", path, true);
  if (response.apiOk) {
    refreshCpuValue();
    beep(2600, 40);
    setModal(displayValue, kColOk, now);
  } else {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? "CPU SET FAILED" : response.errors, kColErr, now, 2000);
  }
}

// ---------------------------------------------------------------------------
// Kernal-ROM wechseln
//
// Der c64u fuehrt den Kernal als Konfigurationseintrag "Kernal ROM" in der
// Kategorie "C64 and Cartridge Settings". Zur Auswahl ("presets") stehen die
// ROM-Dateien, die im c64u abgelegt sind. Gewechselt wird in drei Schritten:
// Wert setzen, Kategorie im Flash sichern (gilt dann auch nach dem
// Ausschalten) und den c64u neu starten (machine:reboot), damit der C64 mit
// dem neuen Kernal hochkommt.
// ---------------------------------------------------------------------------
constexpr const char* kKernalCategory = "C64 and Cartridge Settings";
constexpr const char* kKernalItem     = "Kernal ROM";

// Anzeigename: ohne die Endung .bin bzw. .rom
String kernalLabel(const String& file) {
  String s = trimCopy(file);
  const int dot = s.lastIndexOf('.');
  if (dot > 0) {
    String ext = s.substring(dot + 1);
    ext.toLowerCase();
    if (ext == "bin" || ext == "rom") s = s.substring(0, dot);
  }
  s.trim();
  return s.isEmpty() ? trimCopy(file) : s;
}

bool refreshKernalChoices() {
  const ApiResponse response = sendApiRequest(
      "GET", "/v1/configs/" + urlEncode(kKernalCategory) + "/" + urlEncode(kKernalItem), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;
  JsonVariant item = doc[kKernalCategory][kKernalItem];
  if (item.isNull()) return false;

  app.kernalChoiceCount = 0;
  for (JsonVariant v : item["presets"].as<JsonArray>()) {
    if (app.kernalChoiceCount >= kMaxKernalChoices) break;
    const String name = jsonValueToString(v);
    if (trimCopy(name).isEmpty()) continue;   // leerer Eintrag = kein Ersatz-ROM
    app.kernalOptions[app.kernalChoiceCount++] = name;
  }
  app.currentKernal = jsonValueToString(item["current"]);
  return app.kernalChoiceCount > 0;
}

// Index zu einem Namen (z. B. von einer Karte): erst genau, dann ohne
// Gross-/Kleinschreibung, zuletzt auch ohne Endung. -1 = nicht vorhanden.
int kernalIndexFromName(const String& raw) {
  const String name = trimCopy(raw);
  const int count = static_cast<int>(app.kernalChoiceCount);
  for (int i = 0; i < count; ++i) if (app.kernalOptions[i] == name) return i;
  for (int i = 0; i < count; ++i) if (app.kernalOptions[i].equalsIgnoreCase(name)) return i;
  for (int i = 0; i < count; ++i) {
    if (kernalLabel(app.kernalOptions[i]).equalsIgnoreCase(kernalLabel(name))) return i;
  }
  return -1;
}

void setKernal(int index, uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;
  if (index < 0 || index >= static_cast<int>(app.kernalChoiceCount)) {
    beep(500, 120);
    setModal("KERNAL UNBEKANNT", kColErr, now, 2000);
    return;
  }
  const String name = app.kernalOptions[index];
  if (name == app.currentKernal) {
    setModal("KERNAL IST AKTIV", kColInfo, now, 1600);
    return;
  }

  const String base = "/v1/configs/" + urlEncode(kKernalCategory);
  ApiResponse response = sendApiRequest(
      "PUT", base + "/" + urlEncode(kKernalItem) + "?value=" + urlEncode(name), true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? String("KERNAL FEHLER") : response.errors, kColErr, now, 2400);
    return;
  }
  app.currentKernal = name;

  response = sendApiRequest("PUT", base + ":save_to_flash", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("SPEICHERN FEHLGESCHLAGEN", kColErr, now, 2400);
    return;
  }

  response = sendApiRequest("PUT", "/v1/machine:reboot", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("REBOOT FEHLGESCHLAGEN", kColErr, now, 2400);
    return;
  }
  beep(2600, 40);
  setModal(kernalLabel(name), kColOk, now, 2200);
}

// ---------------------------------------------------------------------------
// Konfiguration speichern und laden
//
// Gespeichert wird im eigenen Format des c64u (.cfg, wie "Save to file" im
// Menue des c64u): je Kategorie ein Abschnitt [Kategorie], darunter
// Eintrag=Wert. Die REST-API kann keine Dateien schreiben, deshalb laeuft der
// Dateizugriff ueber den FTP-Dienst des c64u (Network Settings > FTP File
// Service). Dateien des CoreS3 lassen sich so im Menue des c64u laden und
// umbenennen, und umgekehrt.
// Network Settings, Ethernet Settings und WiFi settings werden beim Speichern
// und Laden immer ausgelassen - sonst koennte eine Konfiguration den c64u so
// umstellen, dass der CoreS3 ihn nicht mehr erreicht.
// Laden ist dauerhaft: Werte per POST /v1/configs setzen, im Flash sichern,
// c64u neu starten.
// ---------------------------------------------------------------------------
constexpr const char* kCfgDefaultDir = "/Flash/config";
constexpr size_t      kCfgMaxEntries = 48;
constexpr size_t      kCfgMaxFile    = 32768;
enum class CfgAskKind  : uint8_t { SaveWhere, LoadWhere, Backup };
enum class CfgBrowse   : uint8_t { Save, Load };
enum class CfgEntryKind: uint8_t { Here, Up, Dir, File };
struct CfgEntry {
  String       name;
  CfgEntryKind kind = CfgEntryKind::Dir;
};
CfgEntry   gCfgEntries[kCfgMaxEntries];
size_t     gCfgCount      = 0;
String     gCfgPath       = "/";
CfgBrowse  gCfgMode       = CfgBrowse::Save;
CfgAskKind gCfgAsk        = CfgAskKind::SaveWhere;
int        gCfgAskIndex   = 0;     // 0 = Ja, 1 = Nein
int        gCfgIndex      = 0;
int        gCfgMenuIndex  = 0;
String     gCfgPendingFile;        // voller Pfad der Datei, die geladen werden soll
String     gCfgCardFiles[24];      // .cfg-Dateien aus /Flash/config fuer die Kartenliste
size_t     gCfgCardCount  = 0;

void publishProgress(size_t sent, size_t total);

bool cfgSkipCategory(const String& cat) {
  return cat.equalsIgnoreCase("Network Settings") || cat.equalsIgnoreCase("Ethernet Settings") ||
         cat.equalsIgnoreCase("WiFi settings");
}

String cfgJoin(const String& dir, const String& name) {
  if (dir.endsWith("/")) return dir + name;
  return dir + "/" + name;
}

String cfgParent(const String& path) {
  const int slash = path.lastIndexOf('/');
  if (slash <= 0) return "/";
  return path.substring(0, slash);
}

String cfgBaseName(const String& path) {
  const int slash = path.lastIndexOf('/');
  return slash >= 0 ? path.substring(slash + 1) : path;
}

// ---- FTP (nur das Noetigste: Anmelden, PASV, LIST, RETR, STOR) ----------
// Liest die Antwort bis zur letzten Zeile ("123 Text") und liefert den Code.
int ftpReply(WiFiClient& c, uint32_t timeoutMs = 8000, String* text = nullptr) {
  String line;
  const uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    while (c.available()) {
      const char ch = static_cast<char>(c.read());
      if (ch == '\n') {
        if (line.length() >= 4 && isdigit(static_cast<unsigned char>(line[0])) &&
            isdigit(static_cast<unsigned char>(line[1])) && isdigit(static_cast<unsigned char>(line[2])) &&
            line[3] == ' ') {
          if (text) *text = line;
          return line.substring(0, 3).toInt();
        }
        line = "";
      } else if (ch != '\r') {
        line += ch;
      }
    }
    if (!c.connected() && !c.available()) return -1;
    delay(2);
  }
  return -1;
}

int ftpCmd(WiFiClient& c, const String& cmd, String* text = nullptr) {
  c.print(cmd + "\r\n");
  return ftpReply(c, 8000, text);
}

bool ftpLogin(WiFiClient& c) {
  if (!c.connect(targetHost().c_str(), 21, 4000)) return false;
  if (ftpReply(c) != 220) return false;
  int code = ftpCmd(c, "USER anonymous");
  if (code == 331) code = ftpCmd(c, "PASS " + (targetPassword().isEmpty() ? String("c64uremote") : targetPassword()));
  if (code != 230) return false;
  return ftpCmd(c, "TYPE I") == 200;
}

// Passiver Modus: der c64u nennt Adresse und Port fuer die Datenverbindung.
bool ftpPasv(WiFiClient& c, WiFiClient& data) {
  String text;
  if (ftpCmd(c, "PASV", &text) != 227) return false;
  const int open = text.indexOf('(');
  const int close = text.indexOf(')', open + 1);
  if (open < 0 || close < 0) return false;
  int v[6];
  int field = 0;
  String part;
  const String inner = text.substring(open + 1, close) + ",";
  for (size_t i = 0; i < inner.length() && field < 6; ++i) {
    if (inner[i] == ',') { v[field++] = part.toInt(); part = ""; }
    else part += inner[i];
  }
  if (field != 6) return false;
  const uint16_t port = static_cast<uint16_t>(v[4] * 256 + v[5]);
  return data.connect(targetHost().c_str(), port, 4000);
}

// Liest die Datenverbindung bis zum Ende (hoechstens maxLen Zeichen).
bool ftpReadAll(WiFiClient& data, String* out, size_t maxLen) {
  uint32_t last = millis();
  while (data.connected() || data.available()) {
    while (data.available()) {
      const int ch = data.read();
      if (ch < 0) break;
      if (out->length() >= maxLen) { data.stop(); return false; }
      *out += static_cast<char>(ch);
      last = millis();
    }
    if (millis() - last > 8000) { data.stop(); return false; }
    delay(1);
  }
  data.stop();
  return true;
}

bool ftpRetr(const String& path, String* out) {
  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "RETR " + path);
    ok = (code == 150 || code == 125) && ftpReadAll(data, out, kCfgMaxFile) && ftpReply(c) == 226;
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  return ok;
}

bool ftpStor(const String& path, const String& content) {
  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "STOR " + path);
    ok = (code == 150 || code == 125);
    if (ok) {
      size_t sent = 0;
      while (sent < content.length()) {
        const size_t n = data.write(reinterpret_cast<const uint8_t*>(content.c_str()) + sent,
                                    std::min<size_t>(1024, content.length() - sent));
        if (n == 0) { ok = false; break; }
        sent += n;
      }
      data.stop();
      ok = (ftpReply(c) == 226) && ok;
    }
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  return ok;
}

// Verzeichnis lesen. Ergebnis: Unterverzeichnisse und .cfg-Dateien.
bool ftpList(const String& dir, bool withFiles, bool withHere) {
  gCfgCount = 0;
  if (withHere && dir != "/") gCfgEntries[gCfgCount++] = {"[ hier speichern ]", CfgEntryKind::Here};
  if (dir != "/")             gCfgEntries[gCfgCount++] = {".. zurueck", CfgEntryKind::Up};

  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  String listing;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "LIST " + dir);
    ok = (code == 150 || code == 125) && ftpReadAll(data, &listing, 16384) && ftpReply(c) == 226;
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  if (!ok) return false;

  // Zeilen wie "drw-rw-rw-   1 user  ftp   0 Jan 01  1980 Name mit Leerzeichen"
  CfgEntry files[kCfgMaxEntries];
  size_t   fileCount = 0;
  int start = 0;
  while (start < static_cast<int>(listing.length())) {
    int end = listing.indexOf('\n', start);
    if (end < 0) end = listing.length();
    String line = listing.substring(start, end);
    start = end + 1;
    line.replace("\r", "");
    if (line.length() < 10) continue;
    const bool isDir = line[0] == 'd';
    int pos = 0;
    for (int field = 0; field < 8 && pos >= 0; ++field) {
      while (pos < static_cast<int>(line.length()) && line[pos] != ' ') ++pos;
      while (pos < static_cast<int>(line.length()) && line[pos] == ' ') ++pos;
    }
    if (pos <= 0 || pos >= static_cast<int>(line.length())) continue;
    const String name = line.substring(pos);
    if (name == "." || name == "..") continue;
    if (isDir) {
      if (gCfgCount < kCfgMaxEntries) gCfgEntries[gCfgCount++] = {name, CfgEntryKind::Dir};
    } else if (withFiles && name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".cfg")) {
      if (fileCount < kCfgMaxEntries) files[fileCount++] = {name, CfgEntryKind::File};
    }
  }
  for (size_t i = 0; i < fileCount && gCfgCount < kCfgMaxEntries; ++i) gCfgEntries[gCfgCount++] = files[i];
  return true;
}

// Uhrzeit per NTP (nur im Heimnetz). Leer, wenn keine gueltige Zeit da ist.
String cfgTimeStamp() {
  struct tm t;
  if (!getLocalTime(&t, 0) || t.tm_year < 124) {
    if (gDirectMode) return "";
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
    if (!getLocalTime(&t, 4000) || t.tm_year < 124) return "";
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d%02d%02d-%02d%02d", t.tm_year % 100, t.tm_mon + 1, t.tm_mday,
           t.tm_hour, t.tm_min);
  return String(buf);
}

// Nur Zeichen, die jedes Dateisystem verkraftet.
String cfgSafeName(const String& in) {
  String out;
  for (size_t i = 0; i < in.length(); ++i) {
    const char ch = in[i];
    if (isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '#' || ch == '+') out += ch;
    else if (ch == ' ' || ch == '.') out += '_';
  }
  return out;
}

// Name fuer eine neue Datei: <Kernal>_<JJMMTT-hhmm>.cfg, hoechstens 31 Zeichen.
// Ist der Kernal-Name zu lang, nur das Datum. Ohne Uhrzeit (kein NTP) "config".
String cfgNewName(const String& prefix, const String& stamp) {
  String base;
  if (stamp.isEmpty())                        base = prefix.isEmpty() ? String("config") : prefix.substring(0, 27);
  else if (prefix.isEmpty() || prefix.length() + 1 + stamp.length() > 27) base = stamp;
  else                                        base = prefix + "_" + stamp;
  return base;
}

// Haengt -2, -3 ... an, falls es den Namen im Verzeichnis schon gibt.
String cfgUniqueName(const String& base) {
  for (int n = 1; n < 100; ++n) {
    const String name = (n == 1 ? base : base + "-" + String(n)) + ".cfg";
    bool taken = false;
    for (size_t i = 0; i < gCfgCount; ++i) {
      if (gCfgEntries[i].kind == CfgEntryKind::File && gCfgEntries[i].name.equalsIgnoreCase(name)) taken = true;
    }
    if (!taken) return name;
  }
  return base + ".cfg";
}

// Aktuelle Konfiguration lesen und als .cfg in dir ablegen. Leer = alles gut.
String cfgSaveTo(const String& dir, const String& prefix, String* savedName) {
  const ApiResponse list = sendApiRequest("GET", "/v1/configs", true);
  if (!list.jsonOk) return "Kategorien fehlen";
  DynamicJsonDocument catDoc(4096);
  if (deserializeJson(catDoc, list.body) != DeserializationError::Ok) return "Kategorien fehlen";
  JsonArray cats = catDoc["categories"].as<JsonArray>();
  const size_t total = cats.size();
  if (total == 0) return "Kategorien fehlen";

  String text;
  text.reserve(8192);
  size_t index = 0;
  for (JsonVariant v : cats) {
    const String cat = v.as<const char*>();
    ++index;
    publishProgress(index, total + 1);
    if (cfgSkipCategory(cat)) continue;
    const ApiResponse r = sendApiRequest("GET", "/v1/configs/" + urlEncode(cat), true);
    if (!r.jsonOk) continue;
    DynamicJsonDocument doc(8192);
    if (deserializeJson(doc, r.body) != DeserializationError::Ok) continue;
    JsonObject items = doc[cat].as<JsonObject>();
    if (items.isNull()) continue;
    text += "[" + cat + "]\n";
    for (JsonPair kv : items) text += String(kv.key().c_str()) + "=" + jsonValueToString(kv.value()) + "\n";
    text += "\n";
  }
  if (text.isEmpty()) return "Kategorien fehlen";

  app.busyDetail = "auf den c64u ...";
  publishProgress(total, total + 1);
  if (!ftpList(dir, true, false)) return "FTP: keine Verbindung";
  const String name = cfgUniqueName(cfgNewName(cfgSafeName(prefix), cfgTimeStamp()));
  if (!ftpStor(cfgJoin(dir, name), text)) return "Datei nicht schreibbar";
  if (savedName) *savedName = name;
  return "";
}

// POST mit JSON-Inhalt (fuer /v1/configs). Liefert den HTTP-Code.
int cfgPostJson(const String& path, const String& payload, String* body) {
  return rawHttpRequest("POST", path, true, body, kRawMaxBody, &payload);
}

void cfgJsonAppend(String& out, const String& s) {
  out += '"';
  for (size_t i = 0; i < s.length(); ++i) {
    const char ch = s[i];
    if (ch == '"' || ch == '\\') { out += '\\'; out += ch; }
    else if (static_cast<uint8_t>(ch) >= 0x20) out += ch;
  }
  out += '"';
}

// .cfg vom c64u laden: setzen, im Flash sichern, neu starten. Leer = alles gut.
String cfgLoadFile(const String& path) {
  String text;
  if (!ftpRetr(path, &text)) return "Datei nicht lesbar";

  // .cfg -> {"Kategorie":{"Eintrag":"Wert",...},...}. Der Wert bleibt
  // unveraendert (" 0 dB" hat ein fuehrendes Leerzeichen).
  String json = "{";
  bool   inCat = false, skip = false, firstCat = true, firstItem = true;
  int    items = 0;
  int    start = 0;
  while (start < static_cast<int>(text.length())) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = text.length();
    String line = text.substring(start, end);
    start = end + 1;
    line.replace("\r", "");
    if (line.isEmpty()) continue;
    if (line[0] == '[' && line.endsWith("]")) {
      if (inCat) json += "}";
      const String cat = line.substring(1, line.length() - 1);
      skip  = cfgSkipCategory(cat);
      inCat = !skip;
      if (inCat) {
        if (!firstCat) json += ",";
        cfgJsonAppend(json, cat);
        json += ":{";
        firstCat  = false;
        firstItem = true;
      }
      continue;
    }
    if (!inCat) continue;
    const int eq = line.indexOf('=');
    if (eq <= 0) continue;
    if (!firstItem) json += ",";
    cfgJsonAppend(json, line.substring(0, eq));
    json += ":";
    cfgJsonAppend(json, line.substring(eq + 1));
    firstItem = false;
    ++items;
  }
  if (inCat) json += "}";
  json += "}";
  if (items == 0) return "Datei leer";

  app.busyDetail = "senden ...";
  publishProgress(1, 3);
  String body;
  const int code = cfgPostJson("/v1/configs", json, &body);
  // 400 = einzelne Eintraege abgelehnt (z. B. reine Anzeigewerte), der Rest gilt.
  if (code != 200 && code != 400) return "Senden fehlgeschlagen";

  app.busyDetail = "im Flash sichern ...";
  publishProgress(2, 3);
  if (!sendApiRequest("PUT", "/v1/configs:save_to_flash", true).apiOk) return "Speichern fehlgeschlagen";

  app.busyDetail = "Neustart ...";
  publishProgress(3, 3);
  if (!sendApiRequest("PUT", "/v1/machine:reboot", true).apiOk) return "Neustart fehlgeschlagen";
  app.currentKernal = "";          // hat sich womoeglich geaendert
  return "";
}

void cfgBeginBusy(const String& title, const String& detail) {
  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = title;
  app.busyDetail   = detail;
  app.busySent     = 0;
  app.busyTotal    = 0;
  drawBusyScreen();
}

void cfgSaveNow(const String& dir, uint32_t now) {
  if (!requireNetwork(now)) return;
  refreshKernalChoices();
  cfgBeginBusy("Config speichern", "lesen ...");
  String name;
  const String err = cfgSaveTo(dir, kernalLabel(app.currentKernal), &name);
  app.screen = ScreenMode::ConfigMenu;
  if (err.isEmpty()) { beep(2600, 40); setModal(String("GESPEICHERT: ") + name, kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgLoadNow(const String& path, bool backup, uint32_t now) {
  if (!requireNetwork(now)) return;
  const ScreenMode back = (app.screen == ScreenMode::Busy) ? app.returnScreen : app.screen;
  cfgBeginBusy("Config laden", cfgBaseName(path));
  if (backup) {
    String name;
    const String err = cfgSaveTo(cfgParent(path), "aktuell", &name);
    if (!err.isEmpty()) {
      app.screen = back;
      beep(500, 160);
      setModal(String("Backup: ") + err, kColErr, millis(), 2600);
      return;
    }
    app.busyDetail = cfgBaseName(path);
  }
  const String err = cfgLoadFile(path);
  app.screen = (back == ScreenMode::CfgAsk || back == ScreenMode::CfgBrowse) ? ScreenMode::ConfigMenu : back;
  if (err.isEmpty()) { beep(2600, 40); setModal(String("GELADEN: ") + cfgBaseName(path), kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgOpenAsk(CfgAskKind kind, uint32_t now) {
  gCfgAsk      = kind;
  gCfgAskIndex = (kind == CfgAskKind::Backup) ? 1 : 0;   // Backup: Vorwahl Nein, sonst Ja
  setScreen(ScreenMode::CfgAsk, now);
}

void cfgOpenBrowse(CfgBrowse mode, const String& dir, uint32_t now) {
  if (!requireNetwork(now)) return;
  gCfgMode  = mode;
  gCfgPath  = dir;
  gCfgIndex = 0;
  if (!ftpList(dir, mode == CfgBrowse::Load, mode == CfgBrowse::Save)) {
    beep(500, 160);
    setModal("FTP: Liste fehlgeschlagen", kColErr, now, 2400);
    return;
  }
  setScreen(ScreenMode::CfgBrowse, now);
}

// Fuer die Kartenliste: .cfg-Dateien aus /Flash/config merken.
void cfgRefreshCardFiles() {
  gCfgCardCount = 0;
  if (!ftpList(kCfgDefaultDir, true, false)) return;
  for (size_t i = 0; i < gCfgCount && gCfgCardCount < 24; ++i) {
    if (gCfgEntries[i].kind == CfgEntryKind::File) gCfgCardFiles[gCfgCardCount++] = gCfgEntries[i].name;
  }
}

void cfgMenuSelect(uint32_t now) {
  beep(2000, 20);
  if (gCfgMenuIndex == 0) cfgOpenAsk(CfgAskKind::SaveWhere, now);
  else                    cfgOpenAsk(CfgAskKind::LoadWhere, now);
}

void cfgAskSelect(uint32_t now) {
  const bool yes = (gCfgAskIndex == 0);
  switch (gCfgAsk) {
    case CfgAskKind::SaveWhere:
      if (yes) cfgSaveNow(kCfgDefaultDir, now);
      else     cfgOpenBrowse(CfgBrowse::Save, "/", now);
      break;
    case CfgAskKind::LoadWhere:
      cfgOpenBrowse(CfgBrowse::Load, yes ? String(kCfgDefaultDir) : String("/"), now);
      break;
    case CfgAskKind::Backup:
      cfgLoadNow(gCfgPendingFile, yes, now);
      break;
  }
}

void cfgBrowseSelect(uint32_t now) {
  if (gCfgCount == 0) return;
  const CfgEntry e = gCfgEntries[std::max(0, std::min(gCfgIndex, static_cast<int>(gCfgCount) - 1))];
  switch (e.kind) {
    case CfgEntryKind::Here: cfgSaveNow(gCfgPath, now); break;
    case CfgEntryKind::Up:   cfgOpenBrowse(gCfgMode, cfgParent(gCfgPath), now); break;
    case CfgEntryKind::Dir:  cfgOpenBrowse(gCfgMode, cfgJoin(gCfgPath, e.name), now); break;
    case CfgEntryKind::File:
      gCfgPendingFile = cfgJoin(gCfgPath, e.name);
      cfgOpenAsk(CfgAskKind::Backup, now);
      break;
  }
}

// ---------------------------------------------------------------------------
// Joystick-Ports
//
// Einen eigenen "machine:"-Befehl fuer das Tauschen der Ports gibt es in der
// ReST-API nicht. Der c64u fuehrt die Belegung als Konfigurationseintrag
// "Joystick Swapper" in der Kategorie "U64 Specific Settings"; gesetzt wird
// also ueber /v1/configs, genau wie die CPU-Stufe. Die Werteliste kommt vom
// Geraet und heisst je nach Firmware "Normal", "Swapped", "WASD Port 1",
// "WASD Port 2".
// ---------------------------------------------------------------------------

// Kurzform fuer die Karte: "Swapped" -> "SWAPPED", "WASD Port 1" -> "WASD1".
String joyTokenFromValue(const String& value) {
  String upper = trimCopy(value);
  upper.toUpperCase();
  if (upper.indexOf("WASD") >= 0) {
    const String digits = extractDigits(upper);
    return digits.isEmpty() ? String("WASD") : ("WASD" + digits);
  }
  if (upper.indexOf("SWAP")   >= 0) return "SWAPPED";
  if (upper.indexOf("NORMAL") >= 0) return "NORMAL";
  upper.replace(" ", "");
  return upper;
}

// Sucht zu einer Kurzform den Wert, den der c64u erwartet. Ist die Liste noch
// unbekannt, wird die Kurzform unveraendert durchgereicht.
String joyValueFromToken(const String& token) {
  const String want = joyTokenFromValue(token);
  for (size_t i = 0; i < app.joyChoiceCount; ++i) {
    if (joyTokenFromValue(app.joyOptions[i]) == want) return app.joyOptions[i];
  }
  return trimCopy(token);
}

// Kurzer Text fuer Liste und Meldung.
String joyLabelFromToken(const String& token) {
  const String t = joyTokenFromValue(token);
  if (t == "NORMAL")  return "Normal";
  if (t == "SWAPPED") return "Swapped";
  if (t == "WASD")    return "WASD";
  if (t.startsWith("WASD")) return "WASD P" + t.substring(4);
  return trimCopy(token);
}

// Sucht in einer Kategorie den Eintrag mit "Joystick" im Namen.
bool inspectJoyCategory(const String& category, String* itemOut, String* valueOut) {
  const ApiResponse response = sendApiRequest("GET", "/v1/configs/" + urlEncode(category), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant categoryObject = doc[category];
  if (categoryObject.isNull()) {
    for (JsonPair kv : doc.as<JsonObject>()) {
      if (String(kv.key().c_str()) != "errors" && kv.value().is<JsonObject>()) {
        categoryObject = kv.value();
        break;
      }
    }
  }
  if (categoryObject.isNull() || !categoryObject.is<JsonObject>()) return false;

  for (JsonPair kv : categoryObject.as<JsonObject>()) {
    const String key = kv.key().c_str();
    if (key.indexOf("Joystick") >= 0) {
      *itemOut  = key;
      *valueOut = jsonValueToString(kv.value());
      return true;
    }
  }
  return false;
}

// Holt Werteliste und aktuellen Stand des gefundenen Eintrags.
bool refreshJoyChoices() {
  if (app.joyCategory.isEmpty() || app.joyItem.isEmpty()) return false;

  const ApiResponse response = sendApiRequest(
      "GET", "/v1/configs/" + urlEncode(app.joyCategory) + "/" + urlEncode(app.joyItem), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant itemObject = doc[app.joyCategory][app.joyItem];
  if (itemObject.isNull()) return false;

  app.joyChoiceCount = 0;
  JsonArray values = itemObject["values"].as<JsonArray>();
  for (JsonVariant value : values) {
    if (app.joyChoiceCount >= kMaxJoyChoices) break;
    app.joyOptions[app.joyChoiceCount] = trimCopy(jsonValueToString(value));
    app.joyChoiceCount += 1;
  }
  if (app.joyChoiceCount == 0) return false;

  app.joyValue = trimCopy(jsonValueToString(itemObject["current"]));
  return true;
}

// Findet Kategorie und Eintragsnamen einmalig heraus und merkt sie sich.
bool resolveJoyPath(String* detailOut = nullptr) {
  if (app.joyPathKnown) {
    if (app.joyChoiceCount == 0) refreshJoyChoices();
    return true;
  }

  String item, value;
  if (inspectJoyCategory("U64 Specific Settings", &item, &value)) {
    app.joyCategory  = "U64 Specific Settings";
    app.joyItem      = item;
    app.joyValue     = trimCopy(value);
    app.joyPathKnown = true;
    refreshJoyChoices();
    return true;
  }

  const ApiResponse listResponse = sendApiRequest("GET", "/v1/configs", true);
  if (!listResponse.apiOk) {
    if (detailOut) *detailOut = listResponse.errors.isEmpty() ? "Config list failed" : listResponse.errors;
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, listResponse.body) != DeserializationError::Ok) {
    if (detailOut) *detailOut = "Config list parse failed";
    return false;
  }

  JsonArray categories = doc["categories"].as<JsonArray>();
  for (JsonVariant valueVariant : categories) {
    const String category = valueVariant.as<const char*>();
    if (inspectJoyCategory(category, &item, &value)) {
      app.joyCategory  = category;
      app.joyItem      = item;
      app.joyValue     = trimCopy(value);
      app.joyPathKnown = true;
      refreshJoyChoices();
      return true;
    }
  }
  if (detailOut) *detailOut = "Joystick item not found";
  return false;
}

// Setzt die Portbelegung auf einen festen Wert.
void applyJoystickValue(const String& wanted, uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;

  String detail;
  if (!resolveJoyPath(&detail)) { setModal(detail, kColErr, now, 2000); return; }

  const String target = joyValueFromToken(wanted);
  const String path   = "/v1/configs/" + urlEncode(app.joyCategory) + "/" + urlEncode(app.joyItem)
                      + "?value=" + urlEncode(target);

  const ApiResponse response = sendApiRequest("PUT", path, true);
  if (response.apiOk) {
    app.joyValue = target;
    beep(2600, 40);
    setModal("JOY " + joyLabelFromToken(target), kColOk, now);
  } else {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? "JOY SET FAILED" : response.errors, kColErr, now, 2000);
  }
}

// Schaltet zwischen "Normal" und "Swapped" hin und her. Steht der c64u auf
// einem WASD-Modus, geht es zurueck auf "Normal".
void toggleJoystickSwap(uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;

  String detail;
  if (!resolveJoyPath(&detail)) { setModal(detail, kColErr, now, 2000); return; }
  refreshJoyChoices();

  applyJoystickValue(joyTokenFromValue(app.joyValue) == "NORMAL" ? "SWAPPED" : "NORMAL", now);
}

// Schaltet im Settings-Menue durch alle Werte, die der c64u anbietet.
void cycleJoystickValue(uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;

  String detail;
  if (!resolveJoyPath(&detail)) { setModal(detail, kColErr, now, 2000); return; }
  refreshJoyChoices();
  if (app.joyChoiceCount == 0) { setModal("JOY?", kColErr, now, 2000); return; }

  size_t index = 0;
  for (size_t i = 0; i < app.joyChoiceCount; ++i) {
    if (joyTokenFromValue(app.joyOptions[i]) == joyTokenFromValue(app.joyValue)) { index = i; break; }
  }
  index = (index + 1) % app.joyChoiceCount;
  applyJoystickValue(app.joyOptions[index], now);
}

void runConnectionTest(uint32_t now) {
  clearPendingPowerOff();
  refreshConnectionStatus(now, true);

  if (!configReady()) {
    setModal("CONFIG MISSING", kColWarn, now, 1800);
  } else if (!app.connection.wifiConnected) {
    beginWiFi(now);
    setModal("WIFI NOT READY", kColWarn, now, 1800);
  } else if (app.connection.authOk) {
    refreshCpuValue();
    setModal("AUTH OK", kColOk, now, 1400);
  } else if (app.connection.targetReachable) {
    setModal("AUTH FAILED", kColWarn, now, 1800);
  } else {
    setModal("TARGET OFFLINE", kColErr, now, 1800);
  }
  app.barDirty = true;
}

// ===========================================================================
//  PETSCII-Tastatureingabe (fuer Autostart nach dem Mounten)
// ===========================================================================
String toHex(const uint8_t* data, size_t len) {
  static const char* hex = "0123456789ABCDEF";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out += hex[(data[i] >> 4) & 0x0F];
    out += hex[data[i] & 0x0F];
  }
  return out;
}

// Schreibt bis zu 10 PETSCII-Zeichen in den Tastaturpuffer des C64
// ($0277..$0280) und setzt die Anzahl in NDX ($C6).
bool typeToC64(const uint8_t* petscii, size_t len) {
  if (len == 0 || len > 10) return false;

  // LSTX / NDX zuruecksetzen
  if (!sendApiRequest("PUT", "/v1/machine:writemem?address=C5&data=0000", true).apiOk) return false;
  if (!sendApiRequest("PUT", "/v1/machine:writemem?address=277&data=" + toHex(petscii, len), true).apiOk) return false;

  const uint8_t count = static_cast<uint8_t>(len);
  return sendApiRequest("PUT", "/v1/machine:writemem?address=C6&data=" + toHex(&count, 1), true).apiOk;
}

// Liest ein einzelnes Byte aus dem C64-Speicher (per DMA).
// readmem liefert die Daten als Binaeranhang, deshalb direkt aus dem Stream.
bool readC64Byte(uint16_t address, uint8_t* out) {
  if (!netReady()) return false;

  char path[72];
  snprintf(path, sizeof(path), "/v1/machine:readmem?address=%X&length=1", address);

  String body;
  int code = rawHttpRequest("GET", path, true, &body, 64);
  for (uint8_t attempt = 1; attempt < kApiConnectAttempts && code == HTTPC_ERROR_CONNECTION_REFUSED;
       ++attempt) {
    delay(kApiRetryDelayMs);
    code = rawHttpRequest("GET", path, true, &body, 64);
  }
  if (code != 200 || body.length() < 1) return false;
  *out = static_cast<uint8_t>(body[0]);
  return true;
}

// $CC (BLNSW) ist 0, solange der Cursor blinkt - also genau dann, wenn BASIC
// auf Eingaben wartet. Waehrend LOAD/RUN ist der Wert ungleich 0.
// Damit laesst sich zuverlaessig erkennen, wann die Diskette fertig geladen
// hat, ohne mit festen Wartezeiten zu raten.
constexpr uint16_t kAddrCursorBlink = 0x00CC;

bool waitCursorBlinking(bool wantBlinking, uint32_t timeoutMs, const char* label) {
  const uint32_t start = millis();
  uint8_t stable = 0;
  uint32_t lastUi = 0;

  while (millis() - start < timeoutMs) {
    uint8_t value = 0xFF;
    if (readC64Byte(kAddrCursorBlink, &value)) {
      const bool blinking = (value == 0);
      if (blinking == wantBlinking) {
        if (++stable >= 2) return true;
      } else {
        stable = 0;
      }
    } else {
      stable = 0;
    }

    const uint32_t now = millis();
    // Diese Schleife blockiert bis zu 15 s. Die Lampe wird deshalb hier von
    // Hand mitgenommen, sonst friert sie auf ihrem letzten Wert ein.
    serviceLed(now);
    if (now - lastUi > 400) {
      lastUi = now;
      app.busyDetail = String(label) + " (" + String((timeoutMs - (now - start)) / 1000) + "s)";
      drawBusyScreen();
      pushFrame();
    }
    delay(250);
  }
  return false;
}

// Ermittelt das Laufwerk am IEC-Bus 8. Bei "Auto" wird die Zuordnung live
// beim c64u abgefragt, damit .d64 wirklich als Geraet 8 erscheint.
String resolveTargetDrive() {
  if (app.settings.uploadDrive == UploadDriveMode::DriveA) return "a";
  if (app.settings.uploadDrive == UploadDriveMode::DriveB) return "b";

  const ApiResponse response = sendApiRequest("GET", "/v1/drives", true);
  if (response.apiOk) {
    DynamicJsonDocument doc(4096);
    if (deserializeJson(doc, response.body) == DeserializationError::Ok) {
      JsonArray drives = doc["drives"].as<JsonArray>();
      for (JsonVariant item : drives) {
        if (!item.is<JsonObject>()) continue;
        for (JsonPair kv : item.as<JsonObject>()) {
          const String key = kv.key().c_str();
          if (key != "a" && key != "b") continue;          // softiec ueberspringen
          if (!kv.value().is<JsonObject>()) continue;
          JsonObject drive = kv.value().as<JsonObject>();
          if (drive["bus_id"].as<int>() == 8) return key;
        }
      }
    }
  }
  return "a";   // Werkseinstellung von Laufwerk A ist Bus 8
}

// lO"*",8,1<CR>   ("lO" = abgekuerztes LOAD, passt so in 10 Zeichen)
bool typeLoadFirstFile() {
  static const uint8_t seq[] = {0x4C, 0xCF, 0x22, 0x2A, 0x22, 0x2C, 0x38, 0x2C, 0x31, 0x0D};
  return typeToC64(seq, sizeof(seq));
}

// rU<CR>          ("rU" = abgekuerztes RUN)
bool typeRun() {
  static const uint8_t seq[] = {0x52, 0xD5, 0x0D};
  return typeToC64(seq, sizeof(seq));
}

// ===========================================================================
//  Streaming-Upload von der microSD an den c64u
//  Grosse Dateien (z. B. 175 kB .d64) werden in kleinen Bloecken gesendet,
//  damit kein RAM-Puffer in Dateigroesse benoetigt wird.
// ===========================================================================
struct UploadResult {
  bool   ok       = false;
  int    httpCode = -1;
  String message;
};

void publishProgress(size_t sent, size_t total) {
  app.busySent  = sent;
  app.busyTotal = total;
  drawBusyScreen();
  pushFrame();
  // Der Upload blockiert die Hauptschleife. Damit die Lampe trotzdem
  // pulsiert, wird sie hier von Hand mitgenommen.
  serviceLed(millis());
}

// Liefert alles bis zum Doppel-CRLF und danach den Body (max. 1 kB).
UploadResult uploadResultFrom(int httpCode, const String& body) {
  UploadResult result;
  result.httpCode = httpCode;
  result.ok       = httpCode >= 200 && httpCode < 300;
  if (httpCode <= 0) {
    result.message = httpCode == HTTPC_ERROR_READ_TIMEOUT ? String("Timeout")
                                                          : HTTPClient::errorToString(httpCode);
    return result;
  }

  DynamicJsonDocument doc(1024);
  if (deserializeJson(doc, body) == DeserializationError::Ok) {
    const String errors = extractErrors(doc);
    if (!errors.isEmpty()) { result.ok = false; result.message = errors; }
  }
  if (result.message.isEmpty()) {
    result.message = result.ok ? "OK" : (result.httpCode == 403 ? "Forbidden (Passwort?)"
                                                               : String("HTTP ") + result.httpCode);
  }
  return result;
}

// urlPath        z. B. "/v1/runners:run_prg" - Argumente wie type/mode gehoeren
//                in die Query, NICHT als Multipart-Textfeld: die Ultimate-
//                Firmware behandelt jeden Multipart-Teil als Anhang und wuerde
//                ein vorangestelltes Textfeld als Datei ohne Endung deuten
//                ("Invalid type").
// multipartName  leer  -> Datei als reiner Body (octet-stream)
//                sonst -> multipart/form-data mit genau diesem einen Dateifeld
UploadResult uploadFile(const String& urlPath, File& file, const String& fileName,
                        const String& multipartName) {
  UploadResult result;
  const size_t fileSize = file.size();

  int fd = -1;
  int opened = HTTPC_ERROR_CONNECTION_REFUSED;
  for (uint8_t attempt = 0; attempt < kApiConnectAttempts && opened != 0; ++attempt) {
    if (attempt > 0) delay(kApiRetryDelayMs);
    opened = rawOpen(gDirectMode ? kHttpConnectDirectMs : kHttpConnectTimeoutMs, &fd);
  }
  if (opened != 0) {
    result.message = "Verbindung fehlgeschlagen";
    return result;
  }

  const bool multipart = !multipartName.isEmpty();
  const String boundary = "----C64uRemoteBoundary7A31";

  String head;
  String tail;
  size_t contentLength = fileSize;

  if (multipart) {
    head += "--" + boundary + "\r\n";
    head += "Content-Disposition: form-data; name=\"" + multipartName +
            "\"; filename=\"" + fileName + "\"\r\n";
    head += "Content-Type: application/octet-stream\r\n\r\n";
    tail  = "\r\n--" + boundary + "--\r\n";
    contentLength = head.length() + fileSize + tail.length();
  }

  String request;
  request.reserve(320);
  request += "POST " + urlPath + " HTTP/1.1\r\n";
  request += "Host: " + targetHost() + "\r\n";
  if (!targetPassword().isEmpty()) request += "X-Password: " + targetPassword() + "\r\n";
  request += "Content-Type: ";
  request += multipart ? ("multipart/form-data; boundary=" + boundary) : String("application/octet-stream");
  request += "\r\n";
  request += "Content-Length: " + String(contentLength) + "\r\n";
  request += "Connection: close\r\n\r\n";

  bool sendOk = rawSendAll(fd, reinterpret_cast<const uint8_t*>(request.c_str()), request.length(),
                           kUploadSendMs);
  if (sendOk && multipart && !head.isEmpty()) {
    sendOk = rawSendAll(fd, reinterpret_cast<const uint8_t*>(head.c_str()), head.length(), kUploadSendMs);
  }

  // ---- Datei blockweise senden ----
  static uint8_t buffer[kUploadChunk];
  size_t sent = 0;
  uint32_t lastUi = 0;
  while (sendOk && sent < fileSize) {
    const int chunk = file.read(buffer, kUploadChunk);
    if (chunk <= 0) break;
    if (!rawSendAll(fd, buffer, static_cast<size_t>(chunk), kUploadSendMs)) {
      ::close(fd);
      result.message = "Upload abgebrochen";
      return result;
    }
    sent += static_cast<size_t>(chunk);

    const uint32_t now = millis();
    if (now - lastUi > 120) {
      lastUi = now;
      publishProgress(sent, fileSize);
    }
  }
  if (sendOk && multipart && !tail.isEmpty()) {
    sendOk = rawSendAll(fd, reinterpret_cast<const uint8_t*>(tail.c_str()), tail.length(), kUploadSendMs);
  }
  if (!sendOk) {
    ::close(fd);
    result.message = "Upload abgebrochen";
    return result;
  }
  publishProgress(fileSize, fileSize);

  String body;
  const int code = rawReadResponse(fd, kUploadReplyMs, &body, 1024);
  ::close(fd);
  return uploadResultFrom(code, body);
}

// ===========================================================================
//  microSD
// ===========================================================================
bool initSd() {
  app.sdReady = SD.begin(kSdCsPin, SPI, 20000000);
  if (!app.sdReady) {
    delay(50);
    app.sdReady = SD.begin(kSdCsPin, SPI, 4000000);
  }
  return app.sdReady;
}

String lowerExt(const String& name) {
  const int dot = name.lastIndexOf('.');
  if (dot < 0) return "";
  String ext = name.substring(dot + 1);
  ext.toLowerCase();
  return ext;
}

bool isSupportedExt(const String& ext) {
  return ext == "prg" || ext == "crt" || ext == "sid" || ext == "mod" ||
         ext == "d64" || ext == "d71" || ext == "d81" || ext == "g64" || ext == "g71";
}

bool isDiskImageExt(const String& ext) {
  return ext == "d64" || ext == "d71" || ext == "d81" || ext == "g64" || ext == "g71";
}

String joinPath(const String& dir, const String& name) {
  if (dir.endsWith("/")) return dir + name;
  return dir + "/" + name;
}

String parentPath(const String& path) {
  if (path == "/" || path.isEmpty()) return "/";
  String p = path;
  if (p.endsWith("/")) p.remove(p.length() - 1);
  const int slash = p.lastIndexOf('/');
  if (slash <= 0) return "/";
  return p.substring(0, slash);
}

String baseName(const String& path) {
  const int slash = path.lastIndexOf('/');
  return slash < 0 ? path : path.substring(slash + 1);
}

void sortDirEntries() {
  // Ordner zuerst, danach alphabetisch (einfacher Insertion Sort, n <= 160)
  for (size_t i = 1; i < app.sdCount; ++i) {
    DirEntryInfo key = app.sdEntries[i];
    size_t j = i;
    while (j > 0) {
      const DirEntryInfo& prev = app.sdEntries[j - 1];
      const bool keyFirst = (key.isDir != prev.isDir) ? key.isDir
                                                      : (strcasecmp(key.name.c_str(), prev.name.c_str()) < 0);
      if (!keyFirst) break;
      app.sdEntries[j] = prev;
      --j;
    }
    app.sdEntries[j] = key;
  }
}

bool readDirectory(const String& path) {
  app.sdCount = 0;
  app.sdIndex = 0;

  if (!app.sdReady && !initSd()) return false;

  File dir = SD.open(path);
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return false; }

  while (app.sdCount < kMaxDirEntries) {
    File entry = dir.openNextFile();
    if (!entry) break;

    String name = baseName(String(entry.name()));
    const bool isDir = entry.isDirectory();
    entry.close();

    if (name.isEmpty() || name.startsWith(".")) continue;
    const String ext = lowerExt(name);
    if (!isDir) {
      // Zufallskarte: nur Ordner anbieten
      if (app.sdPickMode == 3) continue;
      else if (app.sdPickMode == 2) { if (ext != "nfc") continue; }
      else if (!isSupportedExt(ext)) continue;
    }

    app.sdEntries[app.sdCount].name  = name;
    app.sdEntries[app.sdCount].isDir = isDir;
    app.sdCount++;
  }
  dir.close();
  sortDirEntries();
  app.sdPath = path;
  return true;
}

// ===========================================================================
//  Netzkonfiguration: speichern, laden, pflegen
//
//  Speicher:  NVS-Namensraum "c64unet"
//               wn        Anzahl der Profile (0..kWifiProfileMax)
//               s0..s3    SSID
//               p0..p3    Passwort
//               host      Adresse des c64u
//               hpass     Passwort des c64u
//               dmode     Direktmodus an (1) / aus (0)
//               dssid     SSID des Direktnetzes
//               dpass     Passwort des Direktnetzes
//               dnet      Adressbereich des Direktnetzes, z.B. "192.168.4"
//             Ist noch nichts gespeichert, kommen die Werte aus build_env.h.
//
//  Eingabewege: NFC-Karte, /wifi.txt auf der SD-Karte, Setup-Portal.
// ===========================================================================
constexpr const char* kNetNamespace = "c64unet";

void saveNetConfig() {
  prefs.begin(kNetNamespace, false);
  prefs.putUChar("wn", static_cast<uint8_t>(gWifiCount));
  for (size_t i = 0; i < kWifiProfileMax; ++i) {
    char keySsid[6];
    char keyPass[6];
    snprintf(keySsid, sizeof(keySsid), "s%u", static_cast<unsigned>(i));
    snprintf(keyPass, sizeof(keyPass), "p%u", static_cast<unsigned>(i));
    if (i < gWifiCount) {
      prefs.putString(keySsid, gWifiProfiles[i].ssid);
      prefs.putString(keyPass, gWifiProfiles[i].pass);
    } else {
      prefs.remove(keySsid);
      prefs.remove(keyPass);
    }
  }
  prefs.putString("host",  gTargetHost);
  prefs.putString("hpass", gTargetPass);
  prefs.putBool("dmode",   gDirectMode);
  prefs.putString("dssid", gDirectSsid);
  prefs.putString("dpass", gDirectPass);
  prefs.putString("dnet",  gDirectNet);
  prefs.putString("cmac",  gC64Mac);
  prefs.end();
}

void loadNetConfig() {
  gWifiCount = 0;
  gWifiTry   = 0;

  prefs.begin(kNetNamespace, true);
  const uint8_t stored = prefs.getUChar("wn", 0);
  for (uint8_t i = 0; i < stored && gWifiCount < kWifiProfileMax; ++i) {
    char keySsid[6];
    char keyPass[6];
    snprintf(keySsid, sizeof(keySsid), "s%u", static_cast<unsigned>(i));
    snprintf(keyPass, sizeof(keyPass), "p%u", static_cast<unsigned>(i));
    const String ssid = prefs.getString(keySsid, "");
    if (ssid.isEmpty()) continue;
    gWifiProfiles[gWifiCount].ssid = ssid;
    gWifiProfiles[gWifiCount].pass = prefs.getString(keyPass, "");
    ++gWifiCount;
  }
  gTargetHost = prefs.getString("host",  "");
  gTargetPass = prefs.getString("hpass", "");
  gDirectMode = prefs.getBool("dmode", false);
  gDirectSsid = prefs.getString("dssid", kDirectSsidDef);
  gDirectPass = prefs.getString("dpass", kDirectPassDef);
  gDirectNet  = prefs.getString("dnet",  kDirectNetDef);
  gC64Mac     = normalizeMac(prefs.getString("cmac", ""));
  prefs.end();

  // Unbrauchbare Werte des Direktnetzes durch die Vorgaben ersetzen. WPA2
  // verlangt acht bis 63 Zeichen Passwort.
  if (gDirectSsid.isEmpty() || gDirectSsid.length() > 32) gDirectSsid = kDirectSsidDef;
  if (gDirectPass.length() < 8 || gDirectPass.length() > 63) gDirectPass = kDirectPassDef;
  if (!directNetValid(gDirectNet)) gDirectNet = kDirectNetDef;
  gDirectHost = directIp(kDirectC64Host);

  // Leere Felder werden aus build_env.h aufgefuellt. Ein dort eingetragenes
  // c64u-Passwort laesst sich damit nicht auf "leer" setzen - dafuer den
  // Eintrag in build_env.h loeschen und neu uebersetzen.
  if (gTargetHost.isEmpty()) gTargetHost = buildHost();
  if (gTargetPass.isEmpty()) gTargetPass = buildHostPass();

  if (gWifiCount == 0 && !buildWifiSsid().isEmpty()) {
    gWifiProfiles[0].ssid = buildWifiSsid();
    gWifiProfiles[0].pass = buildWifiPass();
    gWifiCount = 1;
  }
}

// ---------------------------------------------------------------------------
// Direktmodus umschalten
// ---------------------------------------------------------------------------
// Alles, was zur alten Verbindung gehoert (Statustest, gefundene Adresse,
// CPU-Wert), wird verworfen - danach wird frisch geprueft.
void resetDirectState() {
  probeAbort();
  app.connection            = ConnectionState();
  app.lastConnectionProbeMs = 0;
  app.currentCpuValue       = "Unknown";
  gDirectConfirmed          = "";
  gDirectMisses             = 0;
  gDirectHost               = directIp(kDirectC64Host);
}

// reconnect = false: der Aufrufer verbindet anschliessend selbst (z.B. mit
// einem gerade gewaehlten Netz).
void setDirectMode(bool on, uint32_t now, bool reconnect = true) {
  if (gDirectMode == on) return;
  gDirectMode = on;
  saveNetConfig();
  resetDirectState();
  if (!on) {
    stopDirectAp();
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
  }
  app.lastWiFiAttemptMs = 0;
  if (reconnect && !app.portalActive) beginWiFi(now);   // startet den AP bzw. verbindet ins WLAN
}

// Neuer Adressbereich. Laeuft der Direktmodus, startet der AP gleich neu -
// der c64u meldet sich dann von selbst wieder an.
void setDirectNet(const String& net, uint32_t now) {
  if (!directNetValid(net) || net == gDirectNet) return;
  gDirectNet = net;
  saveNetConfig();
  resetDirectState();
  if (gDirectMode && !app.portalActive) {
    stopDirectAp();
    startDirectAp(now);
  }
}

// Neue Netznummer (0 = ohne Nummer). Laeuft der Direktmodus, startet der AP
// mit neuem Namen und Kanal gleich neu.
void setDirectNum(int num, uint32_t now) {
  gDirectSsid = num <= 0 ? String(kDirectSsidDef) : String(kDirectSsidDef) + "-" + String(num);
  saveNetConfig();
  resetDirectState();
  if (gDirectMode && !app.portalActive) {
    stopDirectAp();
    startDirectAp(now);
  }
}

// Neues Netz vorne einsortieren. Ein bereits bekanntes Netz bekommt nur ein
// neues Passwort, das aelteste faellt bei Bedarf hinten heraus.
bool wifiAddProfile(const String& ssidRaw, const String& pass, bool store = true) {
  const String ssid = trimCopy(ssidRaw);
  if (ssid.isEmpty() || ssid.length() > 32) return false;
  if (pass.length() > 63) return false;

  size_t found = kWifiProfileMax;
  for (size_t i = 0; i < gWifiCount; ++i) {
    if (gWifiProfiles[i].ssid == ssid) { found = i; break; }
  }

  if (found < gWifiCount) {
    gWifiProfiles[found].pass = pass;
    for (size_t i = found; i > 0; --i) {
      const WifiProfile tmp = gWifiProfiles[i];
      gWifiProfiles[i]      = gWifiProfiles[i - 1];
      gWifiProfiles[i - 1]  = tmp;
    }
  } else {
    if (gWifiCount < kWifiProfileMax) ++gWifiCount;
    for (size_t i = gWifiCount - 1; i > 0; --i) gWifiProfiles[i] = gWifiProfiles[i - 1];
    gWifiProfiles[0].ssid = ssid;
    gWifiProfiles[0].pass = pass;
  }

  gWifiTry = 0;
  if (store) saveNetConfig();
  return true;
}

bool wifiRemoveProfile(size_t index) {
  if (index >= gWifiCount) return false;
  for (size_t i = index; i + 1 < gWifiCount; ++i) gWifiProfiles[i] = gWifiProfiles[i + 1];
  --gWifiCount;
  gWifiProfiles[gWifiCount] = WifiProfile();
  gWifiTry = 0;
  saveNetConfig();
  return true;
}

void wifiClearProfiles() {
  for (size_t i = 0; i < kWifiProfileMax; ++i) gWifiProfiles[i] = WifiProfile();
  gWifiCount = 0;
  gWifiTry   = 0;
  saveNetConfig();
}

int wifiProfileIndex(const String& ssid) {
  for (size_t i = 0; i < gWifiCount; ++i) {
    if (gWifiProfiles[i].ssid == ssid) return static_cast<int>(i);
  }
  return -1;
}

// ---------------------------------------------------------------------------
// Kartentext im WLAN-Schema lesen
//
//     WIFI:S:<ssid>;T:WPA;P:<passwort>;;
//
// Das ist dasselbe Format, das WLAN-QR-Codes verwenden. Jede Handy-App, die
// einen NDEF-Text-Record schreiben kann, ist damit einsetzbar. Als Kurzform
// wird auch "WIFI:<ssid>;<passwort>" akzeptiert.
// ---------------------------------------------------------------------------
bool parseWifiText(const String& raw, String* ssidOut, String* passOut) {
  String text = trimCopy(raw);
  if (text.length() < 6) return false;

  String head = text.substring(0, 5);
  head.toUpperCase();
  if (head != "WIFI:") return false;

  String ssid;
  String pass;
  bool   sawField = false;

  unsigned i = 5;
  while (i < text.length()) {
    String key;
    while (i < text.length() && text[i] != ':' && text[i] != ';') key += text[i++];
    if (i >= text.length()) break;
    if (text[i] == ';') { ++i; continue; }      // Feld ohne Wert
    ++i;                                        // Doppelpunkt ueberspringen

    String value;
    while (i < text.length() && text[i] != ';') {
      if (text[i] == '\\' && i + 1 < text.length()) { value += text[i + 1]; i += 2; continue; }
      value += text[i++];
    }
    if (i < text.length()) ++i;                 // Semikolon ueberspringen

    key.toUpperCase();
    if (key == "S")      { ssid = value; sawField = true; }
    else if (key == "P") { pass = value; sawField = true; }
  }

  // Kurzform ohne Feldnamen: WIFI:<ssid>;<passwort>
  if (!sawField) {
    String rest = text.substring(5);
    const int sep = rest.indexOf(';');
    if (sep < 0) { ssid = trimCopy(rest); }
    else         { ssid = trimCopy(rest.substring(0, sep)); pass = rest.substring(sep + 1); }
    // Ein abschliessendes Semikolon gehoert nicht zum Passwort
    while (pass.endsWith(";")) pass.remove(pass.length() - 1);
  }

  if (ssid.isEmpty()) return false;
  if (ssidOut) *ssidOut = ssid;
  if (passOut) *passOut = pass;
  return true;
}

// Gegenstueck zu parseWifiText: aus SSID und Passwort einen Kartentext bauen.
// Sonderzeichen werden wie im QR-Schema mit Backslash geschuetzt.
String wifiCardText(const String& ssid, const String& pass) {
  auto escape = [](const String& in) {
    String out;
    for (unsigned i = 0; i < in.length(); ++i) {
      const char c = in[i];
      if (c == '\\' || c == ';' || c == ':' || c == ',' || c == '"') out += '\\';
      out += c;
    }
    return out;
  };
  String text = "WIFI:S:" + escape(ssid) + ";T:";
  text += pass.isEmpty() ? "nopass" : "WPA";
  text += ";P:" + escape(pass) + ";;";
  return text;
}

// Steht eine WLAN-Karte auf dem Leser, ohne dass gerade danach gefragt wurde?
bool textLooksLikeWifi(const String& text) {
  String head = trimCopy(text).substring(0, 5);
  head.toUpperCase();
  return head == "WIFI:";
}

// ---------------------------------------------------------------------------
// /wifi.txt von der SD-Karte
//
//     # Kommentar
//     ssid = MeinWLAN
//     pass = geheim
//
//     ssid = Zweitnetz
//     pass = auchgeheim
//
//     host     = 192.168.0.64
//     hostpass =
//
//     direct      = aus              Direktmodus: an / aus
//     direct_ssid = C64uRemote-Direct
//     direct_pass = c64ultimate      mindestens acht Zeichen
//     direct_net  = 192.168.4        CoreS3 = .1, c64u = .64
//
// Jede neue Zeile "ssid" beginnt einen neuen Eintrag. Die Datei darf bis zu
// kWifiProfileMax Netze enthalten.
// ---------------------------------------------------------------------------
String stripQuotes(const String& value) {
  String v = trimCopy(value);
  if (v.length() >= 2 &&
      ((v.startsWith("\"") && v.endsWith("\"")) || (v.startsWith("'") && v.endsWith("'")))) {
    v = v.substring(1, v.length() - 1);
  }
  return v;
}

size_t loadWifiFromSd(String* errorOut) {
  if (!app.sdReady && !initSd()) {
    if (errorOut) *errorOut = "keine SD-Karte";
    return 0;
  }
  File file = SD.open(kWifiFileSd, FILE_READ);
  if (!file) {
    if (errorOut) *errorOut = "wifi.txt fehlt";
    return 0;
  }

  size_t added     = 0;
  bool   sawDirect = false;     // Datei enthaelt Angaben zum Direktmodus
  String ssid;
  String pass;

  auto flush = [&]() {
    if (!ssid.isEmpty() && wifiAddProfile(ssid, pass, false)) ++added;
    ssid = "";
    pass = "";
  };

  while (file.available()) {
    String line = file.readStringUntil('\n');
    line.trim();
    if (line.isEmpty() || line.startsWith("#") || line.startsWith(";")) continue;

    const int eq = line.indexOf('=');
    if (eq <= 0) continue;

    String key = line.substring(0, eq);
    key.trim();
    key.toLowerCase();
    const String value = stripQuotes(line.substring(eq + 1));

    if (key == "ssid")                              { flush(); ssid = value; }
    else if (key == "pass" || key == "password")    { pass = value; }
    else if (key == "host")                         { if (!value.isEmpty()) gTargetHost = value; }
    else if (key == "mac" || key == "c64u_mac" || key == "wol_mac") {
      const String mac = normalizeMac(value);
      if (!mac.isEmpty()) gC64Mac = mac;
    }
    else if (key == "hostpass" || key == "hostpassword") { gTargetPass = value; }
    else if (key == "direct") {
      String v = value;
      v.toLowerCase();
      gDirectMode = (v == "1" || v == "on" || v == "an" || v == "ja" || v == "yes" || v == "true");
      sawDirect   = true;
    }
    else if (key == "direct_ssid") {
      if (!value.isEmpty() && value.length() <= 32) gDirectSsid = value;
      sawDirect = true;
    }
    else if (key == "direct_pass" || key == "direct_password") {
      if (value.length() >= 8 && value.length() <= 63) gDirectPass = value;
      sawDirect = true;
    }
    else if (key == "direct_net") {
      if (directNetValid(value)) gDirectNet = value;
      sawDirect = true;
    }
  }
  flush();
  file.close();

  gDirectHost = directIp(kDirectC64Host);
  saveNetConfig();
  // Eine Datei nur mit Direktmodus-Angaben ist kein Fehler.
  if (added == 0 && !sawDirect && errorOut) *errorOut = "keine SSID in wifi.txt";
  return added;
}

// ---------------------------------------------------------------------------
// Gegenstueck zu loadWifiFromSd: alle gespeicherten Netze samt Adresse und
// Passwort des c64u als /wifi.txt auf die SD-Karte schreiben.
//
// Eine bereits vorhandene Datei wird vorher nach /wifi.bak umbenannt, es geht
// also nichts verloren. Die Passwoerter stehen im Klartext in der Datei -
// darauf weist der Kopf der Datei noch einmal hin.
//
// Rueckgabe: Anzahl der geschriebenen Netze, 0 bei einem Fehler.
// ---------------------------------------------------------------------------
size_t saveWifiToSd(String* errorOut) {
  if (gWifiCount == 0) {
    if (errorOut) *errorOut = "nichts gespeichert";
    return 0;
  }
  if (!app.sdReady && !initSd()) {
    if (errorOut) *errorOut = "keine SD-Karte";
    return 0;
  }

  // Vorhandene Datei zur Seite legen. Ein alter Sicherungsstand muss dafuer
  // weichen, sonst schlaegt SD.rename() fehl.
  if (SD.exists(kWifiFileSd)) {
    if (SD.exists(kWifiFileSdBak)) SD.remove(kWifiFileSdBak);
    if (!SD.rename(kWifiFileSd, kWifiFileSdBak)) SD.remove(kWifiFileSd);
  }

  File file = SD.open(kWifiFileSd, FILE_WRITE);
  if (!file) {
    if (errorOut) *errorOut = "schreiben ging nicht";
    return 0;
  }

  file.println("# ---------------------------------------------------------------------------");
  file.println("# C64uRemote - WLAN-Zugangsdaten fuer den M5Stack Core");
  file.println("#");
  file.println("# Vom Geraet geschrieben ueber  Setup > WLAN > Auf SD sichern.");
  file.println("# Zurueckgelesen wird die Datei ueber  Setup > WLAN > Von SD laden");
  file.println("# oder beim Start, solange noch kein Netz im Geraet gespeichert ist.");
  file.println("#");
  file.println("# Achtung: die Passwoerter stehen hier im Klartext.");
  file.println("# ---------------------------------------------------------------------------");
  file.println();

  size_t written = 0;
  for (size_t i = 0; i < gWifiCount; ++i) {
    if (gWifiProfiles[i].ssid.isEmpty()) continue;
    file.print("ssid = ");
    file.println(gWifiProfiles[i].ssid);
    file.print("pass = ");
    file.println(gWifiProfiles[i].pass);
    file.println();
    ++written;
  }

  file.println("# Adresse und Passwort des Ultimate 64 / 1541 Ultimate II+");
  file.print("host     = ");
  file.println(gTargetHost);
  file.print("hostpass = ");
  file.println(gTargetPass);
  file.println();

  file.println("# Direktmodus: eigenes WLAN ohne Router, c64u unter <direct_net>.64");
  file.print("direct      = ");
  file.println(gDirectMode ? "an" : "aus");
  file.print("direct_ssid = ");
  file.println(gDirectSsid);
  file.print("direct_pass = ");
  file.println(gDirectPass);
  file.print("direct_net  = ");
  file.println(gDirectNet);

  file.flush();
  file.close();

  if (written == 0) {
    if (errorOut) *errorOut = "kein Netz zu sichern";
    SD.remove(kWifiFileSd);
    return 0;
  }
  return written;
}

// ---------------------------------------------------------------------------
// Netzsuchlauf. Der Aufruf blockiert einige Sekunden - der Aufrufer zeigt
// vorher einen Hinweis an.
// ---------------------------------------------------------------------------
void wifiRunScan() {
  app.wifiScanCount = 0;
  app.wifiScanIndex = 0;

  if (!app.portalActive && WiFi.getMode() == WIFI_OFF) WiFi.mode(WIFI_STA);
  // Im Direktmodus laeuft nur der AP - suchen kann aber nur der Station-Teil.
  // Fuer die Dauer der Suche kommt er dazu; angemeldete Geraete koennen dabei
  // kurz den Kontakt verlieren.
  const bool directScan = gDirectMode && !app.portalActive && WiFi.getMode() == WIFI_AP;
  if (directScan) WiFi.mode(WIFI_AP_STA);

  const int found = WiFi.scanNetworks(false, false);
  for (int i = 0; i < found && app.wifiScanCount < kWifiScanMax; ++i) {
    const String ssid = WiFi.SSID(i);
    if (ssid.isEmpty()) continue;

    bool duplicate = false;
    for (size_t k = 0; k < app.wifiScanCount; ++k) {
      if (gWifiScan[k].ssid == ssid) { duplicate = true; break; }
    }
    if (duplicate) continue;

    gWifiScan[app.wifiScanCount].ssid = ssid;
    gWifiScan[app.wifiScanCount].rssi = WiFi.RSSI(i);
    gWifiScan[app.wifiScanCount].open = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    ++app.wifiScanCount;
  }
  WiFi.scanDelete();
  if (directScan) WiFi.mode(WIFI_AP);
}

// Vor dem ersten Verbindungsversuch das staerkste bekannte Netz heraussuchen.
// Nur sinnvoll, wenn mehr als ein Profil gespeichert ist.
void wifiPickBestProfile() {
  if (gDirectMode || gWifiCount < 2) return;

  WiFi.mode(WIFI_STA);
  const int found = WiFi.scanNetworks(false, false);
  int     bestProfile = -1;
  int32_t bestRssi    = -1000;
  for (int i = 0; i < found; ++i) {
    const int profile = wifiProfileIndex(WiFi.SSID(i));
    if (profile >= 0 && WiFi.RSSI(i) > bestRssi) {
      bestRssi    = WiFi.RSSI(i);
      bestProfile = profile;
    }
  }
  WiFi.scanDelete();
  if (bestProfile >= 0) gWifiTry = static_cast<size_t>(bestProfile);
}

// ===========================================================================
//  Setup-Portal: eigener Accesspoint mit kleiner Weboberflaeche
// ===========================================================================
WebServer gPortal(80);
DNSServer gPortalDns;
bool      gPortalRoutesReady = false;

String htmlEscape(const String& raw) {
  String out;
  out.reserve(raw.length() + 8);
  for (unsigned i = 0; i < raw.length(); ++i) {
    const char c = raw[i];
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += c;        break;
    }
  }
  return out;
}

const char* kPortalStyle =
    "<style>body{background:#0b1220;color:#dce6f8;font-family:system-ui,sans-serif;"
    "margin:0;padding:18px;}h1{font-size:20px;color:#8ce4ff;margin:0 0 4px;}"
    "p{color:#9cbee4;font-size:13px;margin:4px 0 14px;}"
    "label{display:block;margin:12px 0 4px;font-size:13px;color:#9cbee4;}"
    "input,select{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;"
    "border:1px solid #426084;background:#101a2c;color:#dce6f8;font-size:16px;}"
    "button{margin-top:18px;width:100%;padding:12px;border:0;border-radius:8px;"
    "background:#2f6bb0;color:#fff;font-size:16px;}"
    "ul{padding-left:18px;color:#9cbee4;font-size:13px;}"
    "hr{border:0;border-top:1px solid #24344f;margin:20px 0;}</style>";

void portalSendRoot() {
  app.portalTouchedMs = millis();

  String page;
  page.reserve(3000);
  page += "<!doctype html><html lang=\"de\"><head><meta charset=\"utf-8\">";
  page += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
  page += "<title>C64uRemote WLAN</title>";
  page += kPortalStyle;
  page += "</head><body><h1>C64uRemote</h1>";
  page += "<p>WLAN-Zugangsdaten eintragen. Sie werden im Geraet gespeichert - "
          "der Quelltext muss dafuer nicht mehr uebersetzt werden.</p>";

  page += "<form method=\"POST\" action=\"/save\">";

  page += "<label for=\"ssid\">Gefundene Netze</label>";
  page += "<select id=\"ssid\" name=\"ssid\">";
  page += "<option value=\"\">-- bitte waehlen --</option>";
  for (size_t i = 0; i < app.wifiScanCount; ++i) {
    page += "<option value=\"" + htmlEscape(gWifiScan[i].ssid) + "\">";
    page += htmlEscape(gWifiScan[i].ssid);
    page += " (" + String(static_cast<int>(gWifiScan[i].rssi)) + " dBm)";
    page += "</option>";
  }
  page += "</select>";

  page += "<label for=\"ssid2\">oder SSID von Hand</label>";
  page += "<input id=\"ssid2\" name=\"ssid2\" maxlength=\"32\" autocomplete=\"off\">";

  page += "<label for=\"pass\">WLAN-Passwort</label>";
  page += "<input id=\"pass\" name=\"pass\" type=\"password\" maxlength=\"63\">";

  page += "<hr><label for=\"host\">c64u-Adresse (optional)</label>";
  page += "<input id=\"host\" name=\"host\" value=\"" + htmlEscape(gTargetHost) + "\">";
  page += "<label for=\"hpass\">c64u-Passwort (optional)</label>";
  page += "<input id=\"hpass\" name=\"hpass\" type=\"password\" maxlength=\"63\">";

  page += "<button type=\"submit\">Speichern und verbinden</button></form>";

  page += "<hr><p>Gespeicherte Netze (" + String(static_cast<unsigned>(gWifiCount)) + "/" +
          String(static_cast<unsigned>(kWifiProfileMax)) + "):</p><ul>";
  if (gWifiCount == 0) page += "<li>noch keins</li>";
  for (size_t i = 0; i < gWifiCount; ++i) page += "<li>" + htmlEscape(gWifiProfiles[i].ssid) + "</li>";
  page += "</ul></body></html>";

  gPortal.send(200, "text/html; charset=utf-8", page);
}

void portalSendSaved() {
  String ssid = trimCopy(gPortal.arg("ssid2"));
  if (ssid.isEmpty()) ssid = trimCopy(gPortal.arg("ssid"));
  const String pass  = gPortal.arg("pass");
  const String host  = trimCopy(gPortal.arg("host"));
  const String hpass = gPortal.arg("hpass");

  bool ok = false;
  if (!ssid.isEmpty()) ok = wifiAddProfile(ssid, pass, false);
  if (!host.isEmpty())  gTargetHost = host;
  if (!hpass.isEmpty()) gTargetPass = hpass;
  saveNetConfig();

  String page;
  page.reserve(900);
  page += "<!doctype html><html lang=\"de\"><head><meta charset=\"utf-8\">";
  page += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
  page += kPortalStyle;
  page += "</head><body><h1>";
  page += ok ? "Gespeichert" : "Nichts gespeichert";
  page += "</h1><p>";
  if (ok) {
    page += "Das Geraet schaltet den Accesspoint jetzt ab und verbindet sich mit \"";
    page += htmlEscape(ssid);
    page += "\". Diese Verbindung bricht dabei ab - das ist normal.";
  } else {
    page += "Es war keine SSID angegeben. <a style=\"color:#8ce4ff\" href=\"/\">Zurueck</a>";
  }
  page += "</p></body></html>";

  gPortal.send(200, "text/html; charset=utf-8", page);

  app.portalTouchedMs = millis();
  if (ok) app.portalCloseAtMs = millis() + kPortalCloseMs;
}

void portalRedirect() {
  app.portalTouchedMs = millis();
  gPortal.sendHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/", true);
  gPortal.send(302, "text/plain", "");
}

void startPortal(uint32_t now) {
  if (app.portalActive) return;

  // Der Accesspoint laeuft bewusst ohne Station-Teil. Bleibt die STA aktiv,
  // sucht sie im Hintergrund weiter nach dem gespeicherten Netz - dabei
  // wechselt der Funkkanal, und angemeldete Handys fliegen nach wenigen
  // Sekunden wieder raus ("Portal beendet sich von selbst").
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  gDirectApUp = false;                        // ein laufender Direkt-AP wird ersetzt
  delay(60);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);                       // kein Modem-Sleep im AP-Betrieb
  WiFi.softAPConfig(IPAddress(192, 168, 4, 1), IPAddress(192, 168, 4, 1),
                    IPAddress(255, 255, 255, 0));
  // Fester Kanal 1, damit der AP nicht mehr umgeschaltet werden kann.
  WiFi.softAP(kPortalSsid, kPortalPass, 1 /*Kanal*/, 0 /*sichtbar*/, 4 /*Clients*/);
  delay(120);

  if (!gPortalRoutesReady) {
    gPortal.on("/", HTTP_GET, portalSendRoot);
    gPortal.on("/save", HTTP_POST, portalSendSaved);
    gPortal.onNotFound(portalRedirect);
    gPortalRoutesReady = true;
  }
  gPortalDns.setErrorReplyCode(DNSReplyCode::NoError);
  gPortalDns.start(kPortalDnsPort, "*", WiFi.softAPIP());
  gPortal.begin();

  app.portalActive    = true;
  app.portalTouchedMs = now;
  app.portalCloseAtMs = 0;
  Serial.printf("Setup-Portal aktiv: SSID %s, IP %s, Heap %u\n", kPortalSsid,
                WiFi.softAPIP().toString().c_str(),
                static_cast<unsigned>(ESP.getFreeHeap()));
}

void stopPortal(uint32_t now) {
  if (!app.portalActive) return;
  gPortal.stop();
  gPortalDns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);    // beim Portalstart abgeschaltet
  app.portalActive    = false;
  app.portalCloseAtMs = 0;
  app.lastWiFiAttemptMs = 0;      // sofort neu verbinden
  beginWiFi(now);
  Serial.println("Setup-Portal beendet");
}

void servicePortal(uint32_t now) {
  if (!app.portalActive) return;

  gPortalDns.processNextRequest();
  gPortal.handleClient();

  // Solange ein Geraet angemeldet ist, laeuft die Leerlaufuhr nicht weiter.
  if (WiFi.softAPgetStationNum() > 0) app.portalTouchedMs = now;

  if (app.portalCloseAtMs != 0 &&
      static_cast<int32_t>(now - app.portalCloseAtMs) >= 0) {
    stopPortal(now);
    // Ohne Wechsel bliebe die Portalseite mit SSID und Passwort stehen,
    // obwohl der Accesspoint schon abgeschaltet ist.
    if (app.screen == ScreenMode::WifiPortal) setScreen(ScreenMode::WifiMenu, now);
    setModal("WLAN GESPEICHERT", kColOk, now, 2000);
    return;
  }
  if (now - app.portalTouchedMs >= kPortalIdleMs) {
    stopPortal(now);
    if (app.screen == ScreenMode::WifiPortal) setScreen(ScreenMode::WifiMenu, now);
    setModal("PORTAL BEENDET", kColWarn, now, 1800);
  }
}

// ===========================================================================
//  Datei an den c64u schicken und starten
// ===========================================================================
void startFileOnC64(const String& fullPath, uint32_t now) {
  const String ext  = lowerExt(fullPath);
  const String name = baseName(fullPath);

  if (!requireNetwork(now)) return;
  if (!isSupportedExt(ext)) {
    Serial.printf("Nicht unterstuetzt: '%s'  (Endung '%s')\n", fullPath.c_str(), ext.c_str());
    app.rfidHint = name.isEmpty() ? String("Pfad leer") : name;
    setModal(ext.isEmpty() ? String("KEINE DATEIENDUNG") : ("TYP UNBEKANNT: " + ext),
             kColErr, now, 2600);
    return;
  }

  if (!app.sdReady && !initSd()) { setModal("KEINE SD-KARTE", kColErr, now, 2000); return; }

  File file = SD.open(fullPath, FILE_READ);
  if (!file) { setModal("DATEI FEHLT", kColErr, now, 2200); return; }
  if (file.isDirectory()) { file.close(); setModal("IST EIN ORDNER", kColErr, now, 2000); return; }

  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = "Upload";
  app.busyDetail   = name;
  app.busySent     = 0;
  app.busyTotal    = file.size();
  drawBusyScreen();
  pushFrame();

  UploadResult result;
  const bool diskImage = isDiskImageExt(ext);
  String targetDrive;

  if (diskImage) {
    targetDrive = resolveTargetDrive();
    app.busyDetail = name + "  ->  Laufwerk " + targetDrive;
    drawBusyScreen();
    pushFrame();
    // type und mode als Query-Argumente, die Datei als einziger Multipart-Teil
    const String mountUrl = "/v1/drives/" + targetDrive + ":mount"
                            + "?type=" + ext + "&mode=" + kMountMode;
    Serial.println(mountUrl.c_str());
    result = uploadFile(mountUrl, file, name, "file");
  } else if (ext == "prg") {
    result = uploadFile("/v1/runners:run_prg", file, name, "");
  } else if (ext == "crt") {
    result = uploadFile("/v1/runners:run_crt", file, name, "");
  } else if (ext == "sid") {
    result = uploadFile("/v1/runners:sidplay", file, name, "");
  } else {  // mod
    result = uploadFile("/v1/runners:modplay", file, name, "");
  }
  file.close();

  const uint32_t after = millis();
  if (!result.ok) {
    beep(500, 160);
    app.screen = app.returnScreen;
    app.screenDirty = true;
    app.home.dirty  = true;
    setModal(result.message, kColErr, after, 2600);
    return;
  }

  // ---- Disk-Image: Laufwerk aktivieren und erstes Programm starten ----
  if (diskImage) {
    app.busyTitle  = "Laufwerk 8";
    app.busySent   = 0;
    app.busyTotal  = 0;
    app.busyDetail = "Laufwerk einschalten";
    drawBusyScreen();
    pushFrame();

    // ":on" schaltet das Laufwerk ein bzw. setzt es zurueck. Damit liegt das
    // gerade gemountete Image auch dann am IEC-Bus, wenn Laufwerk A vorher
    // deaktiviert war.
    sendApiRequest("PUT", "/v1/drives/" + targetDrive + ":on", true);

    if (app.settings.diskAction != DiskActionMode::Mount) {
      app.busyDetail = "Reset";
      drawBusyScreen();
      pushFrame();
      sendApiRequest("PUT", "/v1/machine:reset", true);

      if (app.settings.diskAction == DiskActionMode::MountRun) {
        // Auf den BASIC-Prompt warten, dann LOAD"*",8,1 in den
        // Tastaturpuffer schreiben.
        waitCursorBlinking(true, 15000, "warte auf READY");
        app.busyDetail = "LOAD \"*\",8,1";
        drawBusyScreen();
        pushFrame();
        typeLoadFirstFile();

        // Ladevorgang abwarten: erst muss der Cursor aufhoeren zu blinken
        // (LOAD laeuft), danach blinkt er wieder (READY) - dann kommt RUN.
        waitCursorBlinking(false, 6000, "starte LOAD");
        if (waitCursorBlinking(true, 180000, "lade von Diskette")) {
          app.busyDetail = "RUN";
          drawBusyScreen();
          pushFrame();
          typeRun();
        } else {
          beep(700, 140);
          app.screen      = app.returnScreen;
          app.screenDirty = true;
          app.home.dirty  = true;
          setModal("LADEN DAUERT ZU LANGE", kColWarn, millis(), 2600);
          return;
        }
      }
    }
  }

  beep(2800, 60);
  app.screen      = app.returnScreen;
  app.screenDirty = true;
  app.home.dirty  = true;
  setModal(String(diskImage ? "LAEUFT: " : "GESTARTET: ") + name, kColOk, millis(), 2000);
}

// ===========================================================================
//  RFID2 (WS1850S) - NFC-Karten lesen und beschreiben
// ---------------------------------------------------------------------------
//  Das Kartenformat ist bewusst identisch zu dem des TeensyROM NFC-Loaders
//  bzw. des Zaparoo/TapTo-Projekts, damit dieselbe Karte an beiden Systemen
//  funktioniert:
//
//      Ein einzelner NDEF-Record, Typ "Text" (Well Known, UTF-8),
//      Inhalt = Pfad zur Programmdatei, z. B.  SD:OneLoad v5/Bubble Bobble.crt
//
//  Erlaubte Praefixe: "SD:", "USB:", "TR:" oder gar keins (dann gilt SD).
//  Ein "?" als Dateiname startet eine zufaellige Datei aus dem Verzeichnis.
//
//  Ablage auf der Karte:
//
//  A) NTAG213/215/216, MIFARE Ultralight (SAK 0x00, 4-Byte-Seiten, kein
//     Schluessel): NDEF-TLV ab Seite 4. Seiten 0..3 (UID, Lock-Bytes,
//     Capability Container) bleiben unberuehrt.
//
//  B) MIFARE Classic 1K/4K/Mini (16-Byte-Bloecke): NDEF-TLV in den
//     Datenbloecken ab Block 4 (Sektor-Trailer werden uebersprungen).
//     Authentifiziert wird zuerst mit dem NDEF-Schluessel D3F7D3F7D3F7,
//     ersatzweise mit dem Werksschluessel FFFFFFFFFFFF. Trailer und MAD
//     werden nie geschrieben - eine Karte kann dadurch nicht unbrauchbar
//     werden, eine unformatierte Classic-Karte ist dann aber ggf. nur an
//     diesem Geraet lesbar.
//
//  Zusaetzlich wird beim Lesen weiterhin das alte Rohformat "C64UPATH"
//  erkannt, damit bereits beschriebene Karten weiter funktionieren.
// ===========================================================================
constexpr size_t  kMaxTextLen   = 246;   // wie TeensyROM
constexpr size_t  kNdefBufSize  = 288;   // TLV + Record + Text + Reserve
constexpr uint8_t kUlDataPage   = 4;     // NDEF beginnt auf Seite 4
constexpr uint8_t kMagic[8]     = {'C', '6', '4', 'U', 'P', 'A', 'T', 'H'};

enum class CardKind : uint8_t { None, Classic, Ultralight };

// MIFARE-Classic-Schluessel: erst der NDEF-Standard, dann der Werksschluessel
MFRC522_I2C::MIFARE_Key kKeyNdef    = {{0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7}};
MFRC522_I2C::MIFARE_Key kKeyFactory = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
bool gClassicNdefFormatted = false;      // Ergebnis der letzten Authentifizierung
bool gClassicTryNdefFirst  = true;       // pro Karte zurueckgesetzt

uint8_t trailerForBlock(uint8_t block) { return static_cast<uint8_t>((block / 4) * 4 + 3); }

// Linearer Index -> Datenblock, Sektor-Trailer werden ausgelassen.
// 0->4, 1->5, 2->6, 3->8, 4->9, 5->10, 6->12 ...
uint8_t classicDataBlock(size_t index) {
  const size_t sector = 1 + index / 3;
  return static_cast<uint8_t>(sector * 4 + (index % 3));
}

// Nach einem fehlgeschlagenen Auth ist die Karte im HALT-Zustand und
// antwortet nur noch auf WUPA - REQA (PICC_IsNewCardPresent) findet sie dann
// nicht mehr. Deshalb hier gezielt aufwecken und neu auswaehlen.
bool reselectCard() {
  uint8_t atqa[2];
  uint8_t size = sizeof(atqa);
  if (rfid.PICC_WakeupA(atqa, &size) != MFRC522_I2C::STATUS_OK) return false;
  return rfid.PICC_Select(&(rfid.uid), 0) == MFRC522_I2C::STATUS_OK;
}

bool classicAuth(uint8_t block) {
  const uint8_t trailer = trailerForBlock(block);

  // Den zuletzt erfolgreichen Schluessel zuerst probieren, sonst kostet jeder
  // Block einen unnoetigen Fehlversuch samt Neuauswahl.
  MFRC522_I2C::MIFARE_Key* keys[2] = {
      gClassicTryNdefFirst ? &kKeyNdef : &kKeyFactory,
      gClassicTryNdefFirst ? &kKeyFactory : &kKeyNdef};

  for (int i = 0; i < 2; ++i) {
    if (rfid.PCD_Authenticate(MFRC522_I2C::PICC_CMD_MF_AUTH_KEY_A, trailer, keys[i],
                              &(rfid.uid)) == MFRC522_I2C::STATUS_OK) {
      gClassicNdefFormatted = (keys[i] == &kKeyNdef);
      gClassicTryNdefFirst  = gClassicNdefFormatted;
      return true;
    }
    rfid.PCD_StopCrypto1();
    if (!reselectCard()) return false;
  }
  return false;
}

// ---------------------------------------------------------------------------
// Schluessel-Woerterbuch fuer das Klonen fremder MIFARE-Classic-Karten
// ---------------------------------------------------------------------------
const uint8_t kKeyDict[][6] = {
    {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF},   // Werksschluessel
    {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5},   // MAD / NDEF Sektor 0
    {0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7},   // NDEF-Daten
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    {0xB0, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5},
    {0x4D, 0x3A, 0x99, 0xC3, 0x51, 0xDD},
    {0x1A, 0x98, 0x2C, 0x7E, 0x45, 0x9A},
    {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
    {0x71, 0x4C, 0x5C, 0x88, 0x6E, 0x97},
    {0x58, 0x7E, 0xE5, 0xF9, 0x35, 0x0F},
    {0xA0, 0x47, 0x8C, 0xC3, 0x90, 0x91},
    {0x53, 0x3C, 0xB6, 0xC7, 0x23, 0xF6},
    {0x8F, 0xD0, 0xA4, 0xF2, 0x56, 0xE9},
};
constexpr size_t kKeyDictCount = sizeof(kKeyDict) / sizeof(kKeyDict[0]);

// Trailer-Block eines beliebigen Blocks (1K/4K)
uint8_t blockTrailer(uint16_t block) {
  if (block < 128) return static_cast<uint8_t>((block / 4) * 4 + 3);
  const uint16_t b = block - 128;
  return static_cast<uint8_t>(128 + (b / 16) * 16 + 15);
}
bool blockIsTrailer(uint16_t block) { return blockTrailer(block) == block; }

// Prueft, ob die Zugriffsbits eines Trailers (Bytes 6,7,8) in sich stimmig
// sind. Ein ungueltiges Muster wuerde den Sektor beim Schreiben unwiderruflich
// sperren - solche Trailer werden daher NICHT geschrieben.
bool validAccessBits(uint8_t b6, uint8_t b7, uint8_t b8) {
  const uint8_t c1i = b6 & 0x0F;          // ~C1
  const uint8_t c2i = b6 >> 4;            // ~C2
  const uint8_t c1  = b7 >> 4;            //  C1
  const uint8_t c3i = b7 & 0x0F;          // ~C3
  const uint8_t c3  = b8 >> 4;            //  C3
  const uint8_t c2  = b8 & 0x0F;          //  C2
  return c1i == static_cast<uint8_t>(~c1 & 0x0F) &&
         c2i == static_cast<uint8_t>(~c2 & 0x0F) &&
         c3i == static_cast<uint8_t>(~c3 & 0x0F);
}

// Authentifiziert den Sektor eines Trailer-Blocks per Woerterbuch.
// Liefert den gefundenen Schluessel und den Typ (A/B) zurueck.
bool classicAuthDict(uint8_t trailer, uint8_t* keyOut, char* typeOut) {
  const uint8_t cmds[2] = {MFRC522_I2C::PICC_CMD_MF_AUTH_KEY_A,
                           MFRC522_I2C::PICC_CMD_MF_AUTH_KEY_B};
  const char letters[2] = {'A', 'B'};

  for (size_t i = 0; i < kKeyDictCount; ++i) {
    MFRC522_I2C::MIFARE_Key key;
    memcpy(key.keyByte, kKeyDict[i], 6);
    for (int t = 0; t < 2; ++t) {
      if (rfid.PCD_Authenticate(cmds[t], trailer, &key, &(rfid.uid)) ==
          MFRC522_I2C::STATUS_OK) {
        if (keyOut) memcpy(keyOut, kKeyDict[i], 6);
        if (typeOut) *typeOut = letters[t];
        return true;
      }
      rfid.PCD_StopCrypto1();
      if (!reselectCard()) return false;   // Karte weg
    }
  }
  return false;
}

bool rfidReadBlock(uint8_t block, uint8_t* out16) {
  if (!classicAuth(block)) return false;
  uint8_t buffer[18];
  uint8_t size = sizeof(buffer);
  if (rfid.MIFARE_Read(block, buffer, &size) != MFRC522_I2C::STATUS_OK) return false;
  memcpy(out16, buffer, 16);
  return true;
}

bool rfidWriteBlock(uint8_t block, const uint8_t* data16) {
  if (!classicAuth(block)) return false;
  return rfid.MIFARE_Write(block, const_cast<uint8_t*>(data16), 16) == MFRC522_I2C::STATUS_OK;
}

void rfidRelease() {
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// ---------------------------------------------------------------------------
// Funkfeld des NFC-Lesers nur bei Bedarf
//
// Der Treiber laesst das 13,56-MHz-Feld nach dem Start dauerhaft an. Beim
// M5Dial, dessen Leser direkt neben der WLAN-Antenne sitzt, hat das den
// WLAN-Empfang spuerbar gestoert. Hier sitzt der Leser zwar weiter weg, das
// Feld ist trotzdem nur fuer die eigentliche Probe an und nur so lange eine
// Karte bearbeitet wird - das spart ausserdem Strom.
// ---------------------------------------------------------------------------
bool gRfidFieldOn = true;   // nach PCD_Init an / on after PCD_Init

void rfidFieldOn() {
  if (gRfidFieldOn) return;
  rfid.PCD_AntennaOn();
  gRfidFieldOn = true;
  delay(5);   // Karte braucht nach dem Einschalten ~5 ms / card needs ~5 ms after power-up
}

void rfidFieldOff() {
  if (!gRfidFieldOn) return;
  rfid.PCD_AntennaOff();
  gRfidFieldOn = false;
}

bool gRfidHold = false;   // bearbeitete Karte liegt noch auf, Feld bleibt an
bool rfidHeldCardGone();

bool cardPresent() {
  if (!rfidHeldCardGone()) return false;
  rfidFieldOn();
  const bool found = rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial();
  if (found) gClassicTryNdefFirst = true;   // bei jeder neuen Karte neu ermitteln
  else       rfidFieldOff();
  return found;
}

// ---------------------------------------------------------------------------
// Schnelle Anwesenheitsprobe fuer die Hintergrundabfrage
//
// Liegt keine Karte auf, wartet der MFRC522 nach dem REQA-Kommando, bis sein
// interner Timer ablaeuft - PCD_Init() stellt dafuer 0x03E8 = 1000 Schritte
// zu je 25 us ein, also 25 ms. Genau so lange haengt die Hauptschleife.
//
// Eine Karte antwortet aber weit schneller (Frame Delay Time bei 106 kBit/s:
// rund 86 us). Fuer die reine Probe wird das Zeitfenster deshalb auf ~2 ms
// verkuerzt und unmittelbar danach - noch vor der Kartenauswahl - wieder auf
// den Ausgangswert gesetzt. Authentifizierung, Lesen und Schreiben laufen
// damit unveraendert mit dem vollen Zeitfenster.
// ---------------------------------------------------------------------------
uint16_t gRfidTimerReload = 0x03E8;         // in initRfid() vom Chip gelesen
constexpr uint16_t kRfidProbeReload = 80;   // 80 * 25 us = 2 ms

void setRfidTimerReload(uint16_t ticks) {
  rfid.PCD_WriteRegister(MFRC522_I2C::TReloadRegH, static_cast<byte>(ticks >> 8));
  rfid.PCD_WriteRegister(MFRC522_I2C::TReloadRegL, static_cast<byte>(ticks & 0xFF));
}

bool cardPresentQuick() {
  if (!rfidHeldCardGone()) return false;
  rfidFieldOn();
  setRfidTimerReload(kRfidProbeReload);
  const bool present = rfid.PICC_IsNewCardPresent();
  setRfidTimerReload(gRfidTimerReload);     // vor der Auswahl zurueckstellen
  if (!present || !rfid.PICC_ReadCardSerial()) {
    rfidFieldOff();
    return false;
  }
  gClassicTryNdefFirst = true;
  return true;
}

// ---------------------------------------------------------------------------
// Bearbeitete Karte festhalten
//
// Eine Karte soll nur einmal ausgefuehrt bzw. beschrieben werden, solange sie
// aufliegt. Das Funkfeld soll aber trotzdem aus sein: Laut M5Stack teilen sich
// beim M5Dial RFID und WLAN die Antenne, und das WLAN ist blockiert, solange
// das RFID-Feld an ist. Nach dem Ausschalten wacht eine liegen gebliebene
// Karte beim naechsten Einschalten frisch auf - deshalb merkt sich die
// Firmware ihre UID. Bei jeder Abfrage geht das Feld kurz an; meldet sich
// dieselbe Karte, passiert nichts und das Feld geht sofort wieder aus. Erst
// wenn sie zweimal in Folge fehlt oder eine andere Karte aufliegt, ist der
// Weg fuer die naechste frei.
// ---------------------------------------------------------------------------
uint8_t gRfidHoldMisses = 0;
String  gRfidHoldUid;
String  cardUidString();

void rfidHoldCard() {
  gRfidHoldUid    = cardUidString();
  rfidRelease();   // HLTA + Crypto aus / HLTA + crypto off
  rfidFieldOff();
  gRfidHold       = true;
  gRfidHoldMisses = 0;
}

bool rfidHeldCardGone() {
  if (!gRfidHold) return true;
  rfidFieldOn();
  setRfidTimerReload(kRfidProbeReload);
  const bool present = rfid.PICC_IsNewCardPresent();
  setRfidTimerReload(gRfidTimerReload);
  const bool same = present && rfid.PICC_ReadCardSerial() && cardUidString() == gRfidHoldUid;
  rfidFieldOff();
  if (same) {
    gRfidHoldMisses = 0;
    return false;
  }
  // Erst nach zwei Fehlanzeigen in Folge gilt die Karte als weg.
  if (!present && ++gRfidHoldMisses < 2) return false;
  gRfidHoldMisses = 0;
  gRfidHold       = false;
  return true;
}

CardKind cardKind() {
  const uint8_t type = rfid.PICC_GetType(rfid.uid.sak);
  if (type == MFRC522_I2C::PICC_TYPE_MIFARE_MINI ||
      type == MFRC522_I2C::PICC_TYPE_MIFARE_1K ||
      type == MFRC522_I2C::PICC_TYPE_MIFARE_4K) {
    return CardKind::Classic;
  }
  // NTAG213/215/216 und Ultralight melden sich alle mit SAK 0x00
  if (type == MFRC522_I2C::PICC_TYPE_MIFARE_UL) return CardKind::Ultralight;
  return CardKind::None;
}

const char* cardKindLabel(CardKind kind) {
  switch (kind) {
    case CardKind::Classic:    return "MIFARE Classic";
    case CardKind::Ultralight: return "NTAG / Ultralight";
    default:                   return "unbekannt";
  }
}

// ---- Ultralight / NTAG: 4 Byte pro Seite --------------------------------
// MIFARE_Read liefert immer 16 Byte, also vier Seiten auf einmal.
bool ulRead16(uint8_t page, uint8_t* out16) {
  uint8_t buffer[18];
  uint8_t size = sizeof(buffer);
  if (rfid.MIFARE_Read(page, buffer, &size) != MFRC522_I2C::STATUS_OK) return false;
  memcpy(out16, buffer, 16);
  return true;
}

bool ulWritePage(uint8_t page, const uint8_t* data4) {
  return rfid.MIFARE_Ultralight_Write(page, const_cast<uint8_t*>(data4), 4) ==
         MFRC522_I2C::STATUS_OK;
}

bool ulWrite16(uint8_t firstPage, const uint8_t* data16) {
  for (uint8_t i = 0; i < 4; ++i) {
    if (!ulWritePage(static_cast<uint8_t>(firstPage + i), data16 + i * 4)) return false;
  }
  return true;
}

String cardUidString() {
  String uid;
  char buf[4];
  for (uint8_t i = 0; i < rfid.uid.size; ++i) {
    snprintf(buf, sizeof(buf), "%02X", rfid.uid.uidByte[i]);
    uid += buf;
  }
  return uid;
}

// GET_VERSION (0x60) - liefert bei NTAG21x acht Bytes mit Hersteller,
// Produkttyp und Speichergroesse. Aeltere Ultralight kennen den Befehl nicht.
bool ulGetVersion(uint8_t* out8) {
  uint8_t cmd[3] = {0x60, 0, 0};
  if (rfid.PCD_CalculateCRC(cmd, 1, &cmd[1]) != MFRC522_I2C::STATUS_OK) return false;

  uint8_t back[10];
  uint8_t backLen = sizeof(back);
  if (rfid.PCD_TransceiveData(cmd, 3, back, &backLen, nullptr, 0, true) !=
      MFRC522_I2C::STATUS_OK) {
    return false;
  }
  if (backLen < 8) return false;
  memcpy(out8, back, 8);
  return true;
}

// Produktname aus dem Storage-Size-Byte der GET_VERSION-Antwort
const char* ntagNameFromStorage(uint8_t storage) {
  switch (storage) {
    case 0x0B: return "NTAG210";
    case 0x0E: return "NTAG212";
    case 0x0F: return "NTAG213";
    case 0x11: return "NTAG215";
    case 0x13: return "NTAG216";
    default:   return "NTAG/UL";
  }
}

uint16_t ntagBytesFromStorage(uint8_t storage) {
  switch (storage) {
    case 0x0B: return 48;
    case 0x0E: return 128;
    case 0x0F: return 144;
    case 0x11: return 504;
    case 0x13: return 888;
    default:   return 0;
  }
}

String hexBytes(const uint8_t* data, size_t len, size_t maxLen = 16) {
  static const char* hex = "0123456789ABCDEF";
  String out;
  const size_t n = std::min(len, maxLen);
  out.reserve(n * 3);
  for (size_t i = 0; i < n; ++i) {
    out += hex[(data[i] >> 4) & 0x0F];
    out += hex[data[i] & 0x0F];
    if (i + 1 < n) out += ' ';
  }
  if (len > n) out += " ...";
  return out;
}

// ---------------------------------------------------------------------------
// Zugriff auf den NDEF-Datenbereich, 16 Byte am Stueck
// ---------------------------------------------------------------------------
bool cardReadChunk(CardKind kind, size_t chunk, uint8_t* out16) {
  if (kind == CardKind::Classic) return rfidReadBlock(classicDataBlock(chunk), out16);
  return ulRead16(static_cast<uint8_t>(kUlDataPage + chunk * 4), out16);
}

bool cardWriteChunk(CardKind kind, size_t chunk, const uint8_t* data16) {
  if (kind == CardKind::Classic) return rfidWriteBlock(classicDataBlock(chunk), data16);
  return ulWrite16(static_cast<uint8_t>(kUlDataPage + chunk * 4), data16);
}

// ---------------------------------------------------------------------------
// NDEF: ein einzelner Text-Record (Well Known, UTF-8, Sprache "en")
//
//   TLV      : 03 <len> ... FE
//   Record   : D1 01 <plen> 54 | 02 'e' 'n' | <text>
//              D1 = MB|ME|SR|TNF=1 (Well Known), 54 = 'T'
//              Statusbyte 02 = UTF-8, Sprachcode zwei Zeichen
// ---------------------------------------------------------------------------
size_t buildNdefText(const String& text, uint8_t* out, size_t cap) {
  const size_t textLen    = text.length();
  const size_t payloadLen = 3 + textLen;          // Status + "en" + Text
  const size_t recordLen  = 4 + payloadLen;       // Header + Typlaenge + Laenge + Typ
  const size_t total      = 2 + recordLen + 1;    // TLV-Kopf + Record + Terminator
  if (payloadLen > 255 || total > cap) return 0;

  size_t i = 0;
  out[i++] = 0x03;                                       // TLV: NDEF-Nachricht
  out[i++] = static_cast<uint8_t>(recordLen);
  out[i++] = 0xD1;                                       // MB|ME|SR|TNF=Well Known
  out[i++] = 0x01;                                       // Typlaenge
  out[i++] = static_cast<uint8_t>(payloadLen);
  out[i++] = 'T';                                        // Typ "Text"
  out[i++] = 0x02;                                       // UTF-8, Sprachcode 2 Zeichen
  out[i++] = 'e';
  out[i++] = 'n';
  for (size_t k = 0; k < textLen; ++k) out[i++] = static_cast<uint8_t>(text[k]);
  out[i++] = 0xFE;                                       // TLV: Ende

  // Auf ein Vielfaches von 16 auffuellen, damit ganze Bloecke geschrieben werden
  while (i % 16 != 0 && i < cap) out[i++] = 0x00;
  return i;
}

// Sucht im Datenstrom den ersten Text-Record und gibt seinen Inhalt zurueck.
bool parseNdefText(const uint8_t* data, size_t len, String* out) {
  size_t i = 0;

  // TLV-Kette abklappern, bis die NDEF-Nachricht kommt
  size_t msgStart = 0;
  size_t msgLen   = 0;
  while (i < len) {
    const uint8_t tag = data[i++];
    if (tag == 0x00) continue;                     // NULL-TLV
    if (tag == 0xFE) return false;                 // Ende ohne Nachricht
    if (i >= len) return false;

    size_t tlvLen = data[i++];
    if (tlvLen == 0xFF) {                          // 3-Byte-Laenge
      if (i + 1 >= len) return false;
      tlvLen = (static_cast<size_t>(data[i]) << 8) | data[i + 1];
      i += 2;
    }
    if (tag == 0x03) { msgStart = i; msgLen = tlvLen; break; }
    i += tlvLen;                                   // anderes TLV ueberspringen
  }
  if (msgLen == 0 || msgStart + msgLen > len) return false;

  // Records der Nachricht durchgehen
  size_t p = msgStart;
  const size_t end = msgStart + msgLen;
  while (p < end) {
    const uint8_t header = data[p++];
    const bool shortRec = (header & 0x10) != 0;
    const bool hasId    = (header & 0x08) != 0;
    const uint8_t tnf   = header & 0x07;
    if (p >= end) return false;

    const uint8_t typeLen = data[p++];
    size_t payloadLen = 0;
    if (shortRec) {
      if (p >= end) return false;
      payloadLen = data[p++];
    } else {
      if (p + 3 >= end) return false;
      payloadLen = (static_cast<size_t>(data[p]) << 24) | (static_cast<size_t>(data[p + 1]) << 16) |
                   (static_cast<size_t>(data[p + 2]) << 8) | data[p + 3];
      p += 4;
    }
    uint8_t idLen = 0;
    if (hasId) {
      if (p >= end) return false;
      idLen = data[p++];
    }

    const size_t typePos    = p;
    const size_t payloadPos = p + typeLen + idLen;

    // Manche Schreiber tragen eine falsche Payload-Laenge ein - der
    // TeensyROM schreibt dort z. B. konstant 0x10, obwohl die TLV-Laenge
    // korrekt ist. Beim letzten Record (ME-Flag) hat deshalb die TLV-Laenge
    // Vorrang, sie ist die verlaesslichere Angabe.
    if ((header & 0x40) != 0 && payloadPos < end) {
      const size_t fromTlv = end - payloadPos;
      if (fromTlv != payloadLen) payloadLen = fromTlv;
    }
    if (payloadPos + payloadLen > len) {
      if (payloadPos >= len) return false;
      payloadLen = len - payloadPos;          // lieber kuerzen als aufgeben
    }

    // Well Known "T" = Text-Record
    if (tnf == 0x01 && typeLen == 1 && data[typePos] == 'T' && payloadLen >= 1) {
      const uint8_t status  = data[payloadPos];
      const uint8_t langLen = status & 0x3F;
      if (payloadLen > static_cast<size_t>(1 + langLen)) {
        const size_t textPos = payloadPos + 1 + langLen;
        const size_t textLen = payloadLen - 1 - langLen;
        String text;
        text.reserve(textLen + 1);
        for (size_t k = 0; k < textLen; ++k) {
          const uint8_t b = data[textPos + k];
          if (b == 0x00 || b == 0xFE) break;   // Fuellbytes / TLV-Ende
          text += static_cast<char>(b);
        }
        *out = text;
        return true;
      }
    }

    p = payloadPos + payloadLen;
    if ((header & 0x40) != 0) break;               // ME: letzter Record
  }
  return false;
}

// ---------------------------------------------------------------------------
// Karteninhalt lesen: erst NDEF, ersatzweise das alte Rohformat "C64UPATH"
// ---------------------------------------------------------------------------
struct CardContent {
  bool   ok       = false;
  bool   isNdef   = false;
  bool   isLegacy = false;
  String text;                 // Rohtext von der Karte (mit Praefix)
  String error;
  uint8_t raw[16]  = {0};      // erste 16 Byte, fuer die Infoanzeige
  uint8_t raw2[16] = {0};      // die naechsten 16 Byte
};

CardContent readCardContent(CardKind kind) {
  CardContent result;
  if (kind == CardKind::None) {
    result.error = "Kartentyp nicht unterstuetzt";
    return result;
  }

  static uint8_t buffer[kNdefBufSize];
  memset(buffer, 0, sizeof(buffer));

  if (!cardReadChunk(kind, 0, buffer)) {
    result.error = (kind == CardKind::Classic) ? "Block 4 nicht lesbar (Schluessel?)"
                                               : "Seite 4 nicht lesbar";
    return result;
  }
  memcpy(result.raw, buffer, 16);
  if (cardReadChunk(kind, 1, buffer + 16)) memcpy(result.raw2, buffer + 16, 16);

  // Altes Rohformat?
  if (memcmp(buffer, kMagic, sizeof(kMagic)) == 0) {
    const uint8_t len = buffer[9];
    if (len == 0 || len > 128) {
      result.error = "Laenge ungueltig";
      return result;
    }
    String path;
    path.reserve(len + 1);
    // Das alte Format lag in den Chunks 1..8 hinter dem Kopf
    static const uint8_t legacyBlocks[] = {5, 6, 8, 9, 10, 12, 13, 14};
    size_t remaining = len;
    for (size_t i = 0; i < 8 && remaining > 0; ++i) {
      uint8_t data[16] = {0};
      const bool ok = (kind == CardKind::Classic)
                          ? rfidReadBlock(legacyBlocks[i], data)
                          : ulRead16(static_cast<uint8_t>(8 + i * 4), data);
      if (!ok) {
        result.error = "Lesefehler (Altformat)";
        return result;
      }
      const size_t take = std::min<size_t>(16, remaining);
      for (size_t k = 0; k < take; ++k) path += static_cast<char>(data[k]);
      remaining -= take;
    }
    result.ok       = true;
    result.isLegacy = true;
    result.text     = path;
    return result;
  }

  // NDEF: Laenge aus dem TLV holen und nur so viel nachladen wie noetig
  size_t needed = sizeof(buffer);
  if (buffer[0] == 0x03) {
    needed = (buffer[1] == 0xFF)
                 ? 4 + ((static_cast<size_t>(buffer[2]) << 8) | buffer[3])
                 : 2 + static_cast<size_t>(buffer[1]) + 1;
    needed = std::min(needed, sizeof(buffer));
  }

  size_t have = 16;
  for (size_t chunk = 1; have < needed; ++chunk) {
    if (!cardReadChunk(kind, chunk, buffer + have)) break;
    have += 16;
    if (have + 16 > sizeof(buffer)) break;
  }

  String text;
  if (parseNdefText(buffer, have, &text)) {
    result.ok     = true;
    result.isNdef = true;
    result.text   = text;
    return result;
  }

  result.error = (buffer[0] == 0x03) ? "NDEF ohne Text-Record" : "kein NDEF-Text";
  return result;
}

// ---------------------------------------------------------------------------
// Karte beschreiben: immer als NDEF-Text-Record
// ---------------------------------------------------------------------------
bool writeCardText(CardKind kind, const String& text, String* errorOut) {
  if (kind == CardKind::None) {
    if (errorOut) *errorOut = "Kartentyp nicht unterstuetzt";
    return false;
  }
  if (text.isEmpty() || text.length() > kMaxTextLen) {
    if (errorOut) *errorOut = "Text zu lang (max " + String(kMaxTextLen) + ")";
    return false;
  }

  static uint8_t buffer[kNdefBufSize];
  const size_t total = buildNdefText(text, buffer, sizeof(buffer));
  if (total == 0) {
    if (errorOut) *errorOut = "NDEF passt nicht";
    return false;
  }

  const size_t chunks = total / 16;
  for (size_t chunk = 0; chunk < chunks; ++chunk) {
    if (!cardWriteChunk(kind, chunk, buffer + chunk * 16)) {
      if (errorOut) {
        *errorOut = (chunk == 0) ? "Karte nicht beschreibbar"
                                 : "Karte zu klein ab Block " + String(chunk);
      }
      return false;
    }
  }

  // Kontrolle: zurueklesen und vergleichen
  const CardContent check = readCardContent(kind);
  if (!check.ok || check.text != text) {
    if (errorOut) *errorOut = check.ok ? "Kontrolle abweichend" : check.error;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Karte auf die SD sichern und von dort wieder zurueckschreiben
//
//  Dateiformat (Textdatei, /NFC-DUMPS/<uid>.nfc):
//      # C64uRemote NFC-Dump
//      type NTAG215
//      uid  04 01 A1 01 C1 47 03
//      sak  00
//      P4   03 27 D1 01            <- Ultralight: 4 Byte je Seite
//      B4   00 11 ... (16 Byte)    <- Classic: 16 Byte je Block
//
//  Beim Zurueckschreiben werden nur die Nutzdaten angefasst:
//    * Ultralight/NTAG ab Seite 4, hoechstens bis zum Ende des Nutzbereichs.
//      Seiten 0-3 (UID, Lock, CC) und die Konfigurationsseiten bleiben tabu -
//      dort liesse sich eine Karte dauerhaft sperren.
//    * Classic nur Datenbloecke, keine Sektor-Trailer und nicht Block 0.
//  Die UID selbst ist fest im Chip, eine echte 1:1-Kopie ist damit nicht
//  moeglich - der Inhalt aber schon, und darauf kommt es hier an.
// ---------------------------------------------------------------------------
constexpr const char* kDumpDir = "/NFC-DUMPS";

// Letzte beschreibbare Nutzseite je NTAG-Typ
uint16_t ntagLastUserPage(uint8_t storage) {
  switch (storage) {
    case 0x0F: return 39;    // NTAG213
    case 0x11: return 129;   // NTAG215
    case 0x13: return 225;   // NTAG216
    default:   return 39;    // im Zweifel der kleinste Bereich
  }
}

bool dumpCardToSd(CardKind kind, String* fileOut, String* errorOut) {
  if (!app.sdReady && !initSd()) {
    if (errorOut) *errorOut = "keine SD-Karte";
    return false;
  }
  if (!SD.exists(kDumpDir) && !SD.mkdir(kDumpDir)) {
    if (errorOut) *errorOut = "Ordner NFC-DUMPS fehlt";
    return false;
  }

  const String uid = cardUidString();
  const String path = String(kDumpDir) + "/" + uid + ".nfc";

  File out = SD.open(path, FILE_WRITE);
  if (!out) {
    if (errorOut) *errorOut = "Datei nicht anlegbar";
    return false;
  }

  uint8_t version[8] = {0};
  const bool haveVersion = (kind == CardKind::Ultralight) && ulGetVersion(version);
  if (kind == CardKind::Ultralight && !haveVersion) reselectCard();

  out.println("# C64uRemote NFC-Dump");
  out.print("type ");
  out.println(kind == CardKind::Classic ? cardKindLabel(kind)
                                        : (haveVersion ? ntagNameFromStorage(version[6])
                                                       : "NTAG/UL"));
  out.print("uid  ");
  out.println(hexBytes(rfid.uid.uidByte, rfid.uid.size, 10).c_str());
  out.print("sak  ");
  out.println(hexBytes(&rfid.uid.sak, 1).c_str());

  size_t written = 0;
  char label[8];

  if (kind == CardKind::Ultralight) {
    const uint16_t lastPage = haveVersion ? ntagLastUserPage(version[6]) : 39;
    for (uint16_t page = 0; page <= lastPage; page += 4) {
      uint8_t data[16] = {0};
      if (!ulRead16(static_cast<uint8_t>(page), data)) break;
      for (uint16_t k = 0; k < 4 && (page + k) <= lastPage; ++k) {
        snprintf(label, sizeof(label), "P%-4u", static_cast<unsigned>(page + k));
        out.print(label);
        out.println(hexBytes(data + k * 4, 4).c_str());
        written++;
      }
    }
  } else {
    // Klonen fremder Karten: pro Sektor mit dem Woerterbuch anmelden und ALLE
    // Bloecke sichern - auch ohne NDEF-Inhalt, rein die Rohdaten.
    const uint8_t type = rfid.PICC_GetType(rfid.uid.sak);
    const uint16_t lastBlock = (type == MFRC522_I2C::PICC_TYPE_MIFARE_4K) ? 255
                             : (type == MFRC522_I2C::PICC_TYPE_MIFARE_MINI) ? 19 : 63;

    uint8_t curTrailer = 0xFF;
    bool    authed     = false;
    uint8_t sectorKey[6] = {0};
    for (uint16_t block = 0; block <= lastBlock; ++block) {
      const uint8_t tr = blockTrailer(block);
      if (tr != curTrailer) {
        curTrailer = tr;
        char keyType = '?';
        authed = classicAuthDict(tr, sectorKey, &keyType);
        if (authed) {
          uint8_t* key = sectorKey;
          out.print("# Sektor ");
          out.print(String(block / 4).c_str());
          out.print("  Key ");
          out.print(String(keyType).c_str());
          out.print(" ");
          out.println(hexBytes(key, 6).c_str());
        } else {
          out.print("# Sektor ");
          out.print(String(block / 4).c_str());
          out.println("  kein Schluessel gefunden");
        }
      }
      if (!authed) continue;

      uint8_t buf[18] = {0};
      uint8_t sz = sizeof(buf);
      if (rfid.MIFARE_Read(static_cast<uint8_t>(block), buf, &sz) != MFRC522_I2C::STATUS_OK) {
        continue;
      }
      // Schluessel A ist nie lesbar (kommt als 00.. zurueck). Damit der Dump
      // wieder brauchbar ist, tragen wir den tatsaechlich gefundenen Schluessel
      // in den Trailer ein.
      if (blockIsTrailer(block)) memcpy(buf, sectorKey, 6);

      snprintf(label, sizeof(label), "B%-4u", static_cast<unsigned>(block));
      out.print(label);
      out.println(hexBytes(buf, 16).c_str());
      written++;
    }
  }

  out.close();

  if (written == 0) {
    SD.remove(path);
    if (errorOut) *errorOut = "nichts lesbar";
    return false;
  }
  if (fileOut) *fileOut = path;
  Serial.printf("Dump geschrieben: %s (%u Eintraege)\n", path.c_str(),
                static_cast<unsigned>(written));
  return true;
}

// Eine Zeile "P12  AA BB CC DD" zerlegen
bool parseDumpLine(const String& line, char* kindOut, uint16_t* indexOut,
                   uint8_t* data, size_t* lenOut) {
  if (line.length() < 4) return false;
  const char tag = line[0];
  if (tag != 'P' && tag != 'B') return false;

  size_t i = 1;
  uint16_t index = 0;
  bool haveDigit = false;
  while (i < line.length() && isdigit(static_cast<unsigned char>(line[i]))) {
    index = static_cast<uint16_t>(index * 10 + (line[i] - '0'));
    haveDigit = true;
    ++i;
  }
  if (!haveDigit) return false;

  size_t len = 0;
  while (i < line.length() && len < 16) {
    while (i < line.length() && line[i] == ' ') ++i;
    if (i + 1 >= line.length()) break;
    const char hi = line[i], lo = line[i + 1];
    if (!isxdigit(static_cast<unsigned char>(hi)) || !isxdigit(static_cast<unsigned char>(lo))) break;
    auto nib = [](char c) -> uint8_t {
      if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
      return static_cast<uint8_t>((c | 0x20) - 'a' + 10);
    };
    data[len++] = static_cast<uint8_t>((nib(hi) << 4) | nib(lo));
    i += 2;
  }
  if (len == 0) return false;

  *kindOut  = tag;
  *indexOut = index;
  *lenOut   = len;
  return true;
}

bool restoreDumpToCard(CardKind kind, const String& file, String* errorOut) {
  if (!app.sdReady && !initSd()) {
    if (errorOut) *errorOut = "keine SD-Karte";
    return false;
  }
  File in = SD.open(file, FILE_READ);
  if (!in) {
    if (errorOut) *errorOut = "Dump nicht lesbar";
    return false;
  }

  uint16_t lastPage = 39;
  if (kind == CardKind::Ultralight) {
    uint8_t version[8] = {0};
    if (ulGetVersion(version)) lastPage = ntagLastUserPage(version[6]);
    else                       reselectCard();
  }

  size_t written = 0, skipped = 0;
  uint8_t destTrailer = 0xFF;
  bool    destAuthed  = false;
  while (in.available()) {
    String line = in.readStringUntil('\n');
    line.trim();
    if (line.isEmpty() || line[0] == '#') continue;

    char tag = 0;
    uint16_t index = 0;
    uint8_t data[16] = {0};
    size_t len = 0;
    if (!parseDumpLine(line, &tag, &index, data, &len)) continue;

    if (kind == CardKind::Ultralight && tag == 'P') {
      if (index < 4 || index > lastPage) { skipped++; continue; }   // Kopf und Konfig tabu
      if (len < 4) continue;
      if (!ulWritePage(static_cast<uint8_t>(index), data)) {
        in.close();
        if (errorOut) *errorOut = "Seite " + String(index) + " nicht schreibbar";
        return false;
      }
      written++;
    } else if (kind == CardKind::Classic && tag == 'B') {
      // Block 0 (Hersteller/UID) ist auf normalen Karten schreibgeschuetzt.
      if (index == 0 || index > 255) { skipped++; continue; }
      if (len < 16) continue;

      const bool trailer = blockIsTrailer(index);

      // Trailer nur schreiben, wenn die Zugriffsbits stimmig sind - ein
      // ungueltiges Muster wuerde den Sektor dauerhaft sperren.
      if (trailer && !validAccessBits(data[6], data[7], data[8])) {
        skipped++;
        continue;
      }

      // Zielsektor per Woerterbuch anmelden (die leere Karte nutzt FFFF..,
      // eine schon beschriebene evtl. einen anderen bekannten Schluessel).
      const uint8_t tr = blockTrailer(index);
      if (tr != destTrailer) {
        destTrailer = tr;
        destAuthed  = classicAuthDict(tr, nullptr, nullptr);
      }
      if (!destAuthed) { skipped++; continue; }

      // Datenbloecke werden vor dem Trailer geschrieben (aufsteigende
      // Reihenfolge in der Datei), daher verlieren wir den Zugriff nicht.
      if (rfid.MIFARE_Write(static_cast<uint8_t>(index), data, 16) != MFRC522_I2C::STATUS_OK) {
        in.close();
        if (errorOut) *errorOut = String(trailer ? "Trailer " : "Block ") + String(index) +
                                  " nicht schreibbar";
        return false;
      }
      written++;
    } else {
      skipped++;
    }
  }
  in.close();

  Serial.printf("Restore: %u geschrieben, %u uebersprungen\n",
                static_cast<unsigned>(written), static_cast<unsigned>(skipped));
  if (written == 0) {
    if (errorOut) *errorOut = "Dump passt nicht zur Karte";
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Umrechnung zwischen dem Kartentext und einem Pfad auf unserer microSD
//
//   Karte:  SD:OneLoad v5/Bubble Bobble.crt
//   intern: /OneLoad v5/Bubble Bobble.crt
//
// Die Praefixe SD:, USB: und TR: stammen vom TeensyROM. Wir koennen nur von
// der eigenen SD laden, versuchen es aber trotzdem mit demselben Pfad - so
// funktioniert eine Karte an beiden Geraeten, solange die Ordner gleich heissen.
// ---------------------------------------------------------------------------
// Alles unterhalb von 0x20 rauswerfen: manche Schreib-Apps haengen ein NUL,
// CR oder LF an den Text, das wuerde jede Endung unbrauchbar machen.
String sanitizeCardText(const String& text) {
  String out;
  out.reserve(text.length() + 1);
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (static_cast<uint8_t>(c) >= 0x20) out += c;
  }
  out.trim();
  return out;
}

// ---------------------------------------------------------------------------
// Geraet selbst ausschalten (Befehlskarte CMD:M5OFF)
//
// M5.Power.powerOff() schaltet am Akku ganz ab. Haengt USB dran, laeuft der
// ESP32 weiter - M5Unified legt ihn dann in den Tiefschlaf, ein Druck auf die
// Einschalt- bzw. Reset-Taste startet neu.
// ---------------------------------------------------------------------------
constexpr uint32_t kDeviceOffBootGuardMs = 8000;

void shutdownDevice() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(kColWarn, TFT_BLACK);
  M5.Display.setTextSize(3);
  M5.Display.drawString("AUS", M5.Display.width() / 2, M5.Display.height() / 2);
  beep(1200, 60);
  delay(90);
  beep(700, 120);
  delay(600);
  if (app.sdReady) SD.end();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);
  M5.Power.powerOff();
}

// ---------------------------------------------------------------------------
// Kommandokarten
//
// Statt eines Dateipfads kann auf einer Karte auch ein Befehl fuer den c64u
// stehen. Format: das Praefix "CMD:" gefolgt vom Schluesselwort, optional mit
// einem Argument hinter einem Gleichheitszeichen.
//
//     CMD:RESET
//     CMD:REBOOT
//     CMD:MENU
//     CMD:POWEROFF=0      sofort ausschalten
//     CMD:POWEROFF=8      nachfragen, 8 s Zeit fuer die Bestaetigung
//     CMD:POWEROFF        nachfragen mit der am Geraet eingestellten Zeit
//     CMD:M5OFF           den CoreS3 selbst ausschalten
//     CMD:KERNAL=JiffyDOS_C64.bin  Kernal wechseln (dauerhaft, Neustart)
//     CMD:CFG=JiffyDos601.cfg      Konfiguration vom c64u laden (dauerhaft, Neustart)
//     CMD:CPU=10          CPU auf 10 MHz stellen
//     CMD:JOY             Joystickports umschalten (Normal <-> Swapped)
//     CMD:JOY=SWAPPED     Ports fest setzen; auch NORMAL, WASD1, WASD2
//     CMD:DIRECT=192.168.4  Direktmodus mit diesem Netz einschalten
//     CMD:DIRECT=OFF      Direktmodus aus, zurueck ins gespeicherte WLAN
//     CMD:DIRECT          Direktmodus umschalten
//
// Gross-/Kleinschreibung und Leerzeichen sind egal. Der Inhalt bleibt ein
// gewoehnlicher NDEF-Textrecord, jede NFC-App kann so eine Karte lesen.
// Dasselbe Format benutzt die M5Dial-Fassung - eine Karte laeuft an beiden.
// ---------------------------------------------------------------------------
constexpr const char* kCardCmdPrefix = "CMD:";

bool parseCardCommand(const String& text, CardCommand* out) {
  String t = text;
  t.trim();
  String head = t.substring(0, 4);
  head.toUpperCase();
  if (head != kCardCmdPrefix) return false;

  String body = t.substring(4);
  body.trim();

  String arg;
  const int eq = body.indexOf('=');
  if (eq >= 0) {
    arg  = body.substring(eq + 1);
    body = body.substring(0, eq);
    arg.trim();
    body.trim();
  }
  body.toUpperCase();

  CardCommand cmd;
  cmd.arg    = arg;
  cmd.hasArg = (eq >= 0);

  if      (body == "RESET")    cmd.cmd = CardCmd::Reset;
  else if (body == "REBOOT")   cmd.cmd = CardCmd::Reboot;
  else if (body == "MENU")     cmd.cmd = CardCmd::UltiMenu;
  else if (body == "POWEROFF") cmd.cmd = CardCmd::PowerOff;
  else if (body == "M5OFF" || body == "DIALOFF") cmd.cmd = CardCmd::DeviceOff;
  else if (body == "CPU")      cmd.cmd = CardCmd::CpuSpeed;
  else if (body == "JOY" || body == "JOYSTICK") cmd.cmd = CardCmd::JoySwap;
  else if (body == "DIRECT" || body == "DIREKT") cmd.cmd = CardCmd::Direct;
  else if (body == "KERNAL" || body == "KERNEL") cmd.cmd = CardCmd::Kernal;
  else if (body == "CFG" || body == "CONFIG") cmd.cmd = CardCmd::Config;
  else return false;

  if (cmd.cmd == CardCmd::CpuSpeed && arg.isEmpty()) return false;
  if (cmd.cmd == CardCmd::Kernal && arg.isEmpty()) return false;
  if (cmd.cmd == CardCmd::Config && arg.isEmpty()) return false;

  *out = cmd;
  return true;
}

// Bestaetigungszeit eines PowerOff-Befehls in Sekunden.
// Ohne Argument gilt die Geraeteeinstellung, 0 bedeutet "ohne Nachfrage".
uint8_t cardPowerOffSeconds(const CardCommand& c) {
  if (!c.hasArg) return app.settings.cardConfirmS;
  const long v = c.arg.toInt();
  if (v <= 0) return 0;
  return static_cast<uint8_t>(std::min<long>(v, 60));
}

String cardCommandText(const CardCommand& c) {
  switch (c.cmd) {
    case CardCmd::Reset:    return "CMD:RESET";
    case CardCmd::Reboot:   return "CMD:REBOOT";
    case CardCmd::UltiMenu: return "CMD:MENU";
    case CardCmd::PowerOff: return "CMD:POWEROFF=" + String(cardPowerOffSeconds(c));
    case CardCmd::DeviceOff: return "CMD:M5OFF";
    case CardCmd::CpuSpeed: return "CMD:CPU=" + c.arg;
    case CardCmd::JoySwap:  return (c.hasArg && !c.arg.isEmpty())
                                   ? ("CMD:JOY=" + joyTokenFromValue(c.arg))
                                   : String("CMD:JOY");
    case CardCmd::Direct:   return c.hasArg ? ("CMD:DIRECT=" + c.arg) : String("CMD:DIRECT");
    case CardCmd::Kernal:   return "CMD:KERNAL=" + c.arg;
    case CardCmd::Config:   return "CMD:CFG=" + c.arg;
    default:                return "";
  }
}

String cardCommandLabel(const CardCommand& c) {
  switch (c.cmd) {
    case CardCmd::Reset:    return "Reset";
    case CardCmd::Reboot:   return "Reboot";
    case CardCmd::UltiMenu: return "Ultimate Menu";
    case CardCmd::PowerOff: {
      const uint8_t sec = cardPowerOffSeconds(c);
      return sec == 0 ? String("PowerOff direkt")
                      : ("PowerOff, " + String(sec) + "s Abfrage");
    }
    case CardCmd::DeviceOff: return "CoreS3 Power Off";
    case CardCmd::CpuSpeed: return "CPU " + c.arg + " MHz";
    case CardCmd::JoySwap:  return (c.hasArg && !c.arg.isEmpty())
                                   ? ("Joystick " + joyLabelFromToken(c.arg))
                                   : String("Joystick tauschen");
    case CardCmd::Kernal:   return "Kernal " + kernalLabel(c.arg);
    case CardCmd::Config:   return "Config " + c.arg;
    case CardCmd::Direct: {
      String a = c.arg;
      a.toUpperCase();
      if (!c.hasArg)   return "Direktmodus an/aus";
      if (a == "OFF")  return "Direktmodus aus";
      return "Direktmodus " + c.arg + ".x";
    }
    default:                return "?";
  }
}

// ---- Auswahlliste zum Beschreiben einer Karte -----------------------------
// Feste Befehle zuerst, danach die Joystickwerte und die CPU-Stufen, die
// der c64u anbietet.
constexpr size_t kCmdFixedCount = 10;

size_t cmdListCount() {
  return kCmdFixedCount + app.joyChoiceCount + app.cpuChoiceCount + app.kernalChoiceCount + gCfgCardCount;
}

CardCommand cmdListAt(size_t index) {
  CardCommand c;
  switch (index) {
    case 0: c.cmd = CardCmd::Reset;    return c;
    case 1: c.cmd = CardCmd::Reboot;   return c;
    case 2: c.cmd = CardCmd::UltiMenu; return c;
    case 3: c.cmd = CardCmd::PowerOff; c.arg = "0"; c.hasArg = true; return c;
    case 4:
      c.cmd    = CardCmd::PowerOff;
      c.arg    = String(app.settings.cardConfirmS);
      c.hasArg = true;
      return c;
    case 5: c.cmd = CardCmd::DeviceOff; return c;
    case 6: c.cmd = CardCmd::JoySwap; return c;   // umschalten, ohne Argument
    // Direktmodus: zuerst das gerade eingestellte Netz, dann das andere der
    // beiden ueblichen, zuletzt "aus".
    case 7:
      c.cmd = CardCmd::Direct; c.arg = gDirectNet; c.hasArg = true;
      return c;
    case 8:
      c.cmd    = CardCmd::Direct;
      c.arg    = (gDirectNet == kDirectNetDef) ? String(kDirectNetAlt) : String(kDirectNetDef);
      c.hasArg = true;
      return c;
    case 9: c.cmd = CardCmd::Direct; c.arg = "OFF"; c.hasArg = true; return c;
    default: break;
  }
  size_t rest = index - kCmdFixedCount;
  if (rest < app.joyChoiceCount) {
    c.cmd    = CardCmd::JoySwap;
    c.arg    = joyTokenFromValue(app.joyOptions[rest]);
    c.hasArg = true;
    return c;
  }
  rest -= app.joyChoiceCount;
  if (rest < app.cpuChoiceCount) {
    c.cmd    = CardCmd::CpuSpeed;
    c.arg    = extractDigits(app.cpuDisplayOptions[rest]);
    c.hasArg = true;
    return c;
  }
  rest -= app.cpuChoiceCount;
  if (rest < app.kernalChoiceCount) {
    c.cmd    = CardCmd::Kernal;
    c.arg    = app.kernalOptions[rest];
    c.hasArg = true;
    return c;
  }
  rest -= app.kernalChoiceCount;
  if (rest < gCfgCardCount) {
    c.cmd    = CardCmd::Config;
    c.arg    = gCfgCardFiles[rest];
    c.hasArg = true;
  }
  return c;
}

// Kuerzel rechts neben dem Listeneintrag.
const char* cmdListTag(size_t index) {
  if (index < kCmdFixedCount) return "";
  size_t rest = index - kCmdFixedCount;
  if (rest < app.joyChoiceCount) return "JOY";
  rest -= app.joyChoiceCount;
  if (rest < app.cpuChoiceCount) return "CPU";
  rest -= app.cpuChoiceCount;
  if (rest < app.kernalChoiceCount) return "KRN";
  return "CFG";
}

String stripSourcePrefix(const String& text, String* sourceOut) {
  String t = sanitizeCardText(text);
  const int colon = t.indexOf(':');
  if (colon > 0 && colon <= 3) {
    String prefix = t.substring(0, colon);
    prefix.toUpperCase();
    if (prefix == "SD" || prefix == "USB" || prefix == "TR") {
      if (sourceOut) *sourceOut = prefix;
      t = t.substring(colon + 1);
    }
  }
  return t;
}

String cardTextToPath(const String& text, String* sourceOut = nullptr) {
  String t = stripSourcePrefix(text, sourceOut);

  // Doppelte Schraegstriche zusammenfassen. Die Schreibweise "SD://Ordner/..."
  // ist verbreitet, uebrig bliebe sonst "//Ordner/..." und SD.open() findet
  // damit nichts.
  String clean;
  clean.reserve(t.length() + 1);
  for (size_t i = 0; i < t.length(); ++i) {
    const char c = t[i];
    if (c == '/' && !clean.isEmpty() && clean[clean.length() - 1] == '/') continue;
    clean += c;
  }
  if (!clean.startsWith("/")) clean = "/" + clean;

  // Abschliessenden Schraegstrich behalten wir nur, wenn danach nichts mehr kommt
  return clean;
}

String pathToCardText(const String& path) {
  String p = path;
  while (p.startsWith("/")) p.remove(0, 1);
  return "SD:" + p;
}

// "?" als Dateiname: eine zufaellige Datei aus dem Verzeichnis auswaehlen
// "?" als Dateiname oder ein reiner Verzeichnispfad -> Zufallsauswahl
bool pathIsRandom(const String& path) {
  return path.endsWith("/?") || path == "?" || path.endsWith("/");
}

// Liegt unter diesem Pfad ein Verzeichnis auf der SD?
bool pathIsDirectory(const String& path) {
  // Ohne diesen Versuch waere eine Verzeichniskarte direkt nach dem
  // Einschalten wertlos: die SD ist dann noch nicht angemeldet, der Pfad
  // gaebe kein Verzeichnis her und landete als Datei ohne Endung im
  // Upload.
  if (!app.sdReady && !initSd()) return false;
  File probe = SD.open(path);
  const bool isDir = probe && probe.isDirectory();
  if (probe) probe.close();
  return isDir;
}

// ---------------------------------------------------------------------------
// Zufallskarte: Verzeichnis statt Datei auswaehlen (app.sdPickMode == 3)
//
// Im Browser steht dafuer eine zusaetzliche Zeile ueber den Ordnern. Sie
// waehlt das gerade geoeffnete Verzeichnis selbst aus - ohne sie kaeme man
// nie an einen Ordner heran, weil ein Tipper darauf hineinwechselt.
// ---------------------------------------------------------------------------
bool sdPickHereRow() { return app.sdPickMode == 3; }

int sdBrowserCount() {
  return static_cast<int>(app.sdCount) + (app.sdPath != "/" ? 1 : 0) +
         (sdPickHereRow() ? 1 : 0);
}

// Zeile -> Bedeutung:  -1 = "..",  -2 = dieses Verzeichnis,  >= 0 = Eintrag
int sdBrowserSlot(int row) {
  if (app.sdPath != "/") { if (row == 0) return -1; row--; }
  if (sdPickHereRow())   { if (row == 0) return -2; row--; }
  return row;
}

// Verzeichnis als Zufallspfad schreiben:  "/Games" -> "/Games/?"
// Das Fragezeichen ist eindeutig und wird beim Auflegen auch dann erkannt,
// wenn die SD noch gar nicht gelesen wurde.
String randomCardPath(const String& dir) {
  String d = dir;
  if (!d.endsWith("/")) d += "/";
  return d + "?";
}

String resolveRandomFile(const String& path) {
  String dir = path;
  if (dir.endsWith("/?"))     dir = dir.substring(0, dir.length() - 2);
  else if (dir.endsWith("/")) dir = dir.substring(0, dir.length() - 1);
  if (dir.isEmpty()) dir = "/";

  // readDirectory() filtert je nach Auswahlmodus. Steht der noch auf "Dump"
  // oder "Ordner" vom letzten Besuch im Browser, bliebe die Liste hier leer
  // und die Zufallskarte faende nichts.
  const uint8_t savedPick = app.sdPickMode;
  app.sdPickMode = 0;
  const bool listed = readDirectory(dir);
  app.sdPickMode = savedPick;
  if (!listed) return "";

  size_t files = 0;
  for (size_t i = 0; i < app.sdCount; ++i) {
    if (!app.sdEntries[i].isDir) files++;
  }
  if (files == 0) return "";

  size_t pick = static_cast<size_t>(random(static_cast<long>(files)));
  for (size_t i = 0; i < app.sdCount; ++i) {
    if (app.sdEntries[i].isDir) continue;
    if (pick == 0) return joinPath(dir, app.sdEntries[i].name);
    --pick;
  }
  return "";
}

// ---------------------------------------------------------------------------
// Alle verfuegbaren Informationen der aufliegenden Karte einsammeln
// ---------------------------------------------------------------------------
void addInfoLine(const String& text) {
  if (app.infoCount < AppState::kMaxInfoLines) app.infoLines[app.infoCount++] = text;
}

void addRawLine(const String& text) {
  if (app.infoCount2 < AppState::kMaxInfoLines) app.infoLines2[app.infoCount2++] = text;
}

// Konfigurationsseite von NTAG21x (dort steht der Passwortschutz)
uint8_t ntagConfigPage(uint8_t storage) {
  switch (storage) {
    case 0x0F: return 0x29;   // NTAG213
    case 0x11: return 0x83;   // NTAG215
    case 0x13: return 0xE3;   // NTAG216
    default:   return 0;
  }
}

// NFC-Zaehler (READ_CNT 0x39) - nur aktiv, wenn im Chip freigeschaltet
bool ulReadCounter(uint32_t* out) {
  uint8_t cmd[4] = {0x39, 0x02, 0, 0};
  if (rfid.PCD_CalculateCRC(cmd, 2, &cmd[2]) != MFRC522_I2C::STATUS_OK) return false;
  uint8_t back[8];
  uint8_t backLen = sizeof(back);
  if (rfid.PCD_TransceiveData(cmd, 4, back, &backLen, nullptr, 0, true) !=
      MFRC522_I2C::STATUS_OK) {
    return false;
  }
  if (backLen < 3) return false;
  *out = static_cast<uint32_t>(back[0]) | (static_cast<uint32_t>(back[1]) << 8) |
         (static_cast<uint32_t>(back[2]) << 16);
  return true;
}

// ---------------------------------------------------------------------------
// Seite 2: Rohdaten und technische Details
// ---------------------------------------------------------------------------
uint8_t gInfoStorage     = 0;      // Storage-Byte aus GET_VERSION
bool    gInfoHaveVersion = false;

void collectCardRaw(CardKind kind, uint8_t storage, bool haveVersion) {
  app.infoCount2 = 0;

  if (kind == CardKind::Ultralight) {
    // Seiten 0..15 in Achterbloecken, das passt jeweils in eine Zeile
    for (uint8_t base = 0; base < 16; base += 4) {
      uint8_t data[16] = {0};
      char label[12];
      if (!ulRead16(base, data)) {
        snprintf(label, sizeof(label), "S %2u-%-2u", base, base + 3);
        addRawLine(String(label) + "   nicht lesbar");
        continue;
      }
      snprintf(label, sizeof(label), "S %2u-%-2u", base, base + 1);
      addRawLine(String(label) + "   " + hexBytes(data, 8));
      snprintf(label, sizeof(label), "S %2u-%-2u", base + 2, base + 3);
      addRawLine(String(label) + "   " + hexBytes(data + 8, 8));
    }

    // Seite 2 = Lock-Bytes, Seite 3 = Capability Container
    uint8_t head[16] = {0};
    if (ulRead16(0, head)) {
      addRawLine("Lock      " + hexBytes(head + 10, 2) +
                 String((head[10] || head[11]) ? "  (gesperrt)" : "  (frei)"));
      const uint8_t* cc = head + 12;
      if (cc[0] == 0xE1) {
        addRawLine("CC        NDEF " + String(cc[1] >> 4) + "." + String(cc[1] & 0x0F) +
                   ", " + String(static_cast<uint16_t>(cc[2]) * 8) + " Byte, " +
                   String(cc[3] == 0x00 ? "les-/schreibbar" : "nur lesbar"));
      } else {
        addRawLine("CC        " + hexBytes(cc, 4) + "  (nicht NDEF-formatiert)");
      }
    }

    // Passwortschutz und Lesezaehler - beides zuletzt, weil ein nicht
    // unterstuetzter Befehl die Karte abmeldet.
    const uint8_t cfgPage = haveVersion ? ntagConfigPage(storage) : 0;
    if (cfgPage != 0) {
      uint8_t cfg[16] = {0};
      if (ulRead16(cfgPage, cfg)) {
        const uint8_t auth0 = cfg[3];
        const uint8_t prot  = (cfg[4] & 0x80) ? 1 : 0;
        addRawLine(String("Schutz    ") +
                   (auth0 >= 0xFF ? String("aus")
                                  : ("ab Seite " + String(auth0) +
                                     (prot ? ", Lesen+Schreiben" : ", nur Schreiben"))));
      }
    }
    uint32_t counter = 0;
    if (ulReadCounter(&counter)) {
      addRawLine("Zaehler   " + String(counter) + " Lesevorgaenge");
    } else {
      addRawLine("Zaehler   im Chip nicht aktiviert");
    }

  } else if (kind == CardKind::Classic) {
    static const uint8_t blocks[] = {0, 4, 5, 6, 8};
    for (size_t i = 0; i < sizeof(blocks); ++i) {
      uint8_t data[16] = {0};
      const String label = "Block " + String(blocks[i]) + (blocks[i] < 10 ? "   " : "  ");
      if (rfidReadBlock(blocks[i], data)) addRawLine(label + hexBytes(data, 16));
      else                                addRawLine(label + "nicht lesbar");
    }
    addRawLine(String("Schluessel") + (gClassicNdefFormatted ? " D3F7D3F7D3F7 (NDEF)"
                                                             : " FFFFFFFFFFFF (Werk)"));
  }
}

void collectCardInfo(CardKind kind) {
  app.infoCount    = 0;
  app.infoCount2   = 0;
  gInfoStorage     = 0;
  gInfoHaveVersion = false;

  // ---- Kennung ----
  addInfoLine("UID       " + hexBytes(rfid.uid.uidByte, rfid.uid.size, 10) +
              "  (" + String(rfid.uid.size) + " Byte)");
  addInfoLine("SAK       0x" + hexBytes(&rfid.uid.sak, 1));

  // ---- Typ, Groesse, Version ----
  uint16_t userBytes = 0;
  if (kind == CardKind::Classic) {
    const uint8_t type = rfid.PICC_GetType(rfid.uid.sak);
    const char* name = "MIFARE Classic";
    if (type == MFRC522_I2C::PICC_TYPE_MIFARE_1K)   { name = "MIFARE Classic 1K";   userBytes = 1024; }
    if (type == MFRC522_I2C::PICC_TYPE_MIFARE_4K)   { name = "MIFARE Classic 4K";   userBytes = 4096; }
    if (type == MFRC522_I2C::PICC_TYPE_MIFARE_MINI) { name = "MIFARE Classic Mini"; userBytes = 320;  }
    addInfoLine(String("Typ       ") + name + ", " + String(userBytes) + " Byte, " +
                String(userBytes / 64) + " Sektoren");
  } else {
    uint8_t version[8] = {0};
    uint8_t cc[16] = {0};
    if (ulRead16(3, cc) && cc[2] != 0) userBytes = static_cast<uint16_t>(cc[2]) * 8;

    // GET_VERSION: schlaegt er fehl, muss die Karte neu ausgewaehlt werden
    if (ulGetVersion(version)) {
      gInfoStorage     = version[6];
      gInfoHaveVersion = true;
      const uint16_t fromVer = ntagBytesFromStorage(version[6]);
      if (fromVer) userBytes = fromVer;
      addInfoLine(String("Typ       ") + ntagNameFromStorage(version[6]) + ", " +
                  String(userBytes) + " Byte");
      addInfoLine(String("Version   ") + (version[1] == 0x04 ? "NXP  " : "") + hexBytes(version, 8));
    } else {
      reselectCard();          // nach dem Fehlversuch wieder ansprechbar machen
      addInfoLine(String("Typ       NTAG / Ultralight (Type 2)") +
                  (userBytes ? (", " + String(userBytes) + " Byte") : String("")));
      addInfoLine("Version   GET_VERSION nicht unterstuetzt");
    }
  }

  // ---- Inhalt ----
  const CardContent content = readCardContent(kind);

  if (kind == CardKind::Classic) {
    addInfoLine(String("Format    ") + (gClassicNdefFormatted ? "NDEF-Schluessel D3F7.."
                                                              : "Werksschluessel FFFF.."));
  }

  if (!content.ok) {
    addInfoLine("Inhalt    " + content.error);
    addInfoLine("Hinweis   Rohdaten auf Seite 2");
    collectCardRaw(kind, gInfoStorage, gInfoHaveVersion);
    return;
  }

  addInfoLine(String("Inhalt    ") +
              (content.isNdef ? "NDEF Text-Record" : "Altformat C64UPATH") + ", " +
              String(content.text.length()) + " Zeichen");
  addInfoLine("Text      " + content.text);

  String source;
  const String path = cardTextToPath(content.text, &source);

  if (pathIsRandom(path) || pathIsDirectory(path)) {
    addInfoLine("Pfad      " + path);
    addInfoLine("Datei     Verzeichnis - startet zufaellige Datei");
    collectCardRaw(kind, gInfoStorage, gInfoHaveVersion);
    return;
  }

  // Verzeichnis und Dateiname getrennt, damit beides vollstaendig lesbar ist
  addInfoLine("Pfad      " + parentPath(path));
  addInfoLine("Datei     " + baseName(path));

  String state = "keine SD-Karte";
  if (app.sdReady) {
    File probe = SD.open(path, FILE_READ);
    if (probe && !probe.isDirectory()) {
      state = "auf SD, " + String(static_cast<uint32_t>(probe.size() / 1024)) + " kB";
    } else {
      state = "NICHT auf SD gefunden";
    }
    if (probe) probe.close();
  }
  const String ext = lowerExt(path);
  addInfoLine("Typ/SD    " + (ext.isEmpty() ? String("ohne Endung") : ext) + ", " + state);

  collectCardRaw(kind, gInfoStorage, gInfoHaveVersion);
}

// ===========================================================================
//  Benutzeroberflaeche
// ===========================================================================
constexpr int kTitleY   = 22;
constexpr int kTitleH   = 20;
constexpr int kListY    = 46;
// Hoehere Zeilen als in der Tastenfassung (dort 24 px): eine Fingerkuppe ist
// rund 8 mm breit, das sind auf diesem Display etwa 40 px. 26 px sind der
// Kompromiss zwischen Trefferquote und Anzahl sichtbarer Eintraege.
constexpr int kRowH     = 26;
constexpr int kListRows = 6;                    // 46 + 6*26 = 202

// ---- Scrollleiste rechts neben der Liste --------------------------------
// Sie erscheint, sobald mehr Eintraege da sind als Zeilen passen, zeigt
// Position und Laenge der Liste an und laesst sich direkt ziehen.
constexpr int kScrollW   = 16;                  // Breite der Trefferflaeche
constexpr int kScrollX   = kScrW - kScrollW;    // linke Kante
constexpr int kScrollTop = kListY;
constexpr int kScrollH   = kListRows * kRowH;
constexpr int kThumbMinH = 28;                  // kleinstmoeglicher Griff
// Rechte Kante der Listenzeilen - sie enden vor der Scrollleiste.
constexpr int kListRight = kScrollX - 2;

// Kleine Font-Schalter, damit im restlichen Code kein Font-Typ auftaucht.
inline void fontSmall() { gDraw->setFont(&fonts::Font0); }
inline void fontText()  { gDraw->setFont(&fonts::Font2); }
inline void fontBig()   { gDraw->setFont(&fonts::Font4); }

// Der Datum-Typ wird bewusst per decltype geholt, damit hier kein
// bibliotheksinterner Typname (textdatum_t) im Code stehen muss.
using DatumT = decltype(middle_center);

// Zeichnet Text und kuerzt ihn, falls er breiter als maxW waere.
void drawClipped(const String& text, int x, int y, int maxW, uint16_t color, DatumT datum) {
  gDraw->setTextColor(color);
  gDraw->setTextDatum(datum);
  String out = text;
  while (out.length() > 1 && gDraw->textWidth(out) > maxW) out.remove(out.length() - 1);
  gDraw->drawString(out, x, y);
}

// ---- Statusleiste -------------------------------------------------------
// ---- Akku ---------------------------------------------------------------
// Ladestand und Ladezustand kommen von M5Unified. Geraete ohne Akku liefern
// einen negativen Wert - dann bleibt die Linie einfach wie bisher.
void refreshBattery(uint32_t now) {
  if (app.batteryPolled && now - app.lastBatteryPollMs < kBattPollMs) return;
  app.batteryPolled     = true;
  app.lastBatteryPollMs = now;
  app.batteryLevel      = M5.Power.getBatteryLevel();
  app.batteryCharging   = (M5.Power.isCharging() == m5::Power_Class::is_charging);
  app.vbusMilliVolt     = M5.Power.getVBUSVoltage();
}

// Unterste Stufe erreicht? Am Ladekabel gilt das nie als Warnung.
bool batteryLow() {
  return app.batteryLevel >= 0 && !app.batteryCharging &&
         app.batteryLevel < kBattBlinkAt;
}

// Dunkle Haelfte der Blinkphase.
bool batteryDark(uint32_t now) {
  return batteryLow() && ((now / kBattBlinkMs) % 2) == 1;
}

// Farbe zum aktuellen Ladestand. Am Ladekabel immer tuerkis.
uint16_t batteryColor() {
  if (app.batteryCharging)             return kColInfo;
  if (app.batteryLevel >= kBattGreen)  return kColOk;
  if (app.batteryLevel >= kBattYellow) return kColWarn;
  return kColErr;
}

// Kurztext fuer die Statusseite.
String batteryText() {
  if (app.batteryLevel < 0) return "kein Akku";
  String text(app.batteryLevel);
  text += "%";
  if (app.batteryCharging) text += " laedt";
  return text;
}

// Der Strich unter der Statusleiste. Ganz leer waere der Balken unsichtbar,
// deshalb bleibt ein kurzer Stummel stehen - sonst sieht man das Blinken nicht.
void drawBatteryLine() {
  const uint32_t now = millis();
  refreshBattery(now);

  gDraw->drawFastHLine(0, kBarH - 1, kScrW, kColLine);
  if (app.batteryLevel < 0) return;
  if (batteryDark(now))     return;

  const uint16_t color = batteryColor();

  int width = (kScrW * app.batteryLevel) / 100;
  if (width < 4) width = 4;
  gDraw->drawFastHLine(0, kBarH - 2, width, color);
  gDraw->drawFastHLine(0, kBarH - 1, width, color);
}

// Zeigt der rechte Rand gerade den Akku statt RFID/SD? Ohne lesbaren
// Ladestand bleibt es bei RFID/SD.
bool batteryPhase(uint32_t now) {
  return app.batteryLevel >= 0 && ((now / kBarSwapMs) % 2) == 1;
}

// Haengt das Geraet am Strom? Der AXP2101 im CoreS3 meldet die
// VBUS-Spannung; der IP5306 im Core kann das nicht (-1), dort zaehlt nur
// "laedt gerade" - bei vollem Akku am Kabel bleibt der Blitz deshalb weg.
bool batteryOnPower() {
  return app.batteryCharging || app.vbusMilliVolt > 4000;
}

// Kleiner Blitz links vom Akkusymbol. Zeile fuer Zeile gezeichnet, damit die
// Form auch bei 5 x 7 Pixeln stimmt: zwei Schraegen mit Querbalken.
void drawChargeBolt() {
  constexpr int boltX = 264, boltY = 6;
  static constexpr int8_t rows[7][2] = {{3,2},{2,2},{1,2},{0,5},{2,2},{1,2},{0,2}};
  const uint16_t color = batteryColor();
  for (int i = 0; i < 7; ++i) {
    gDraw->drawFastHLine(boltX + rows[i][0], boltY + i, rows[i][1], color);
  }
}

// Kleines Akkusymbol mit der Prozentzahl darin, 35 x 12 Pixel - genau der
// Platz, den sonst "RFID" und "SD" belegen. Gefuellt wird es nicht: den
// Fuellstand zeigt schon der Strich unter der Leiste, hier traegt die Farbe
// die Aussage und die Zahl bleibt gut lesbar.
void drawBatterySymbol() {
  constexpr int bodyX = 272, bodyY = 4, bodyW = 32, bodyH = 12;
  const uint16_t color = batteryColor();

  gDraw->drawRect(bodyX, bodyY, bodyW, bodyH, color);
  gDraw->fillRect(bodyX + bodyW, bodyY + 4, 3, 4, color);

  String text(app.batteryLevel);
  text += "%";
  fontSmall();
  drawClipped(text, bodyX + bodyW / 2, kBarH / 2, bodyW - 4, color, middle_center);
}

void drawStatusBar() {
  const bool wifiOk   = netReady();
  const bool targetOk = app.connection.targetReachable;
  const bool authOk   = app.connection.authOk;

  uint16_t stateColor = kColErr;
  const char* stateText = "NO WIFI";
  if (wifiOk && authOk)        { stateColor = kColOk;   stateText = "C64U OK"; }
  else if (wifiOk && targetOk) { stateColor = kColWarn; stateText = "AUTH?";   }
  else if (wifiOk)             { stateColor = kColInfo; stateText = "NO C64U"; }

  gDraw->fillRect(0, 0, kScrW, kBarH, kColPanel);
  drawBatteryLine();

  gDraw->fillCircle(10, kBarH / 2, 5, stateColor);
  fontSmall(); 
  drawClipped(stateText, 20, kBarH / 2, 62, kColText, middle_left);

  // Im Direktmodus steht hier die eigene Adresse des Accesspoints.
  const String host = !wifiOk     ? String("---")
                    : gDirectMode ? WiFi.softAPIP().toString()
                                  : WiFi.localIP().toString();
  fontSmall(); 
  drawClipped(host, 86, kBarH / 2, 84, kColLabel, middle_left);

  fontSmall(); 
  drawClipped(String("CPU ") + app.currentCpuValue, 176, kBarH / 2, 84, kColText, middle_left);

  // Rechts wechseln sich RFID/SD und das Akkusymbol ab. Blinkt der Akku,
  // blinkt das Symbol mit.
  const uint32_t nowMs = millis();
  if (batteryPhase(nowMs)) {
    if (!batteryDark(nowMs)) {
      if (batteryOnPower()) drawChargeBolt();
      drawBatterySymbol();
    }
  } else {
    fontSmall(); 
    drawClipped(app.rfidReady ? "RFID" : "-", 268, kBarH / 2, 26, app.rfidReady ? kColOk : kColLine, middle_left);
    fontSmall(); 
    drawClipped(app.sdReady ? "SD" : "-", 300, kBarH / 2, 20, app.sdReady ? kColOk : kColLine, middle_left);
  }

  app.lastStatusDrawMs = millis();
  app.barDirty = false;
}

void drawTitleBar(const char* title) {
  gDraw->fillRect(0, kTitleY, kScrW, kTitleH, kColBg);
  fontText(); 
  drawClipped(title, kScrW / 2, kTitleY + kTitleH / 2, kScrW - 20, kColLineHi, middle_center);
}

// ---- Fussleiste unten ---------------------------------------------------
// Richtungen fuer die Pfeilsymbole
constexpr int kArrowNone  = -1;
constexpr int kArrowUp    = 0;
constexpr int kArrowDown  = 1;
constexpr int kArrowLeft  = 2;
constexpr int kArrowRight = 3;

void drawArrow(int cx, int cy, int dir, uint16_t color) {
  constexpr int kW = 9;   // halbe Breite quer zur Richtung
  constexpr int kH = 8;   // halbe Laenge in Richtung der Spitze
  switch (dir) {
    case kArrowUp:
      gDraw->fillTriangle(cx, cy - kH, cx - kW, cy + kH, cx + kW, cy + kH, color);
      break;
    case kArrowDown:
      gDraw->fillTriangle(cx, cy + kH, cx - kW, cy - kH, cx + kW, cy - kH, color);
      break;
    case kArrowLeft:
      gDraw->fillTriangle(cx - kH, cy, cx + kH, cy - kW, cx + kH, cy + kW, color);
      break;
    case kArrowRight:
      gDraw->fillTriangle(cx + kH, cy, cx - kH, cy - kW, cx - kH, cy + kW, color);
      break;
    default:
      break;
  }
}

// Die Fussleiste ist beim CoreS3 keine Tastenbeschriftung mehr, sondern
// selbst eine Bedienflaeche:
//
//   [ <- Zurueck ]        Hinweistext         [ ^ ][ v ]
//
// Das Zurueck-Feld liegt immer links, die beiden Blaetterfelder erscheinen
// nur auf Listenseiten. Die Trefferflaechen dazu stehen in hitBack() bzw.
// hitPageUp()/hitPageDown() und muessen mit diesen Massen zusammenpassen.
constexpr int kBackW    = 78;                 // Breite des Zurueck-Feldes
constexpr int kPageW    = 46;                 // Breite je Blaetterfeld
constexpr int kHintBarH = kScrH - kHintY;

bool hitBack(int x, int y) {
  return y >= kHintY && x < kBackW;
}
bool hitPageUp(int x, int y) {
  return y >= kHintY && x >= kScrW - 2 * kPageW && x < kScrW - kPageW;
}
bool hitPageDown(int x, int y) {
  return y >= kHintY && x >= kScrW - kPageW;
}

void drawHintBar(const char* text, bool withBack = true, bool withPaging = false) {
  const int cy = kHintY + kHintBarH / 2;

  gDraw->fillRect(0, kHintY, kScrW, kHintBarH, kColPanel);
  gDraw->drawFastHLine(0, kHintY, kScrW, kColLine);

  int textLeft  = 4;
  int textRight = kScrW - 4;

  if (withBack) {
    gDraw->fillRoundRect(2, kHintY + 3, kBackW - 4, kHintBarH - 6, 5, kColPanelHi);
    gDraw->drawRoundRect(2, kHintY + 3, kBackW - 4, kHintBarH - 6, 5, kColLineHi);
    drawArrow(18, cy, kArrowLeft, TFT_WHITE);
    fontSmall();
    drawClipped("Zurueck", 30, cy, kBackW - 36, TFT_WHITE, middle_left);
    textLeft = kBackW + 6;
  }

  if (withPaging) {
    const int upX   = kScrW - 2 * kPageW;
    const int downX = kScrW - kPageW;
    for (int x0 : {upX, downX}) {
      gDraw->fillRoundRect(x0 + 2, kHintY + 3, kPageW - 4, kHintBarH - 6, 5, kColPanelHi);
      gDraw->drawRoundRect(x0 + 2, kHintY + 3, kPageW - 4, kHintBarH - 6, 5, kColLineHi);
    }
    drawArrow(upX   + kPageW / 2, cy, kArrowUp,   TFT_WHITE);
    drawArrow(downX + kPageW / 2, cy, kArrowDown, TFT_WHITE);
    textRight = upX - 6;
  }

  if (text != nullptr && text[0] != '\0') {
    fontSmall();
    drawClipped(text, (textLeft + textRight) / 2, cy,
                std::max(20, textRight - textLeft), kColLabel, middle_center);
  }
}

// ---- Kommando-Kacheln ---------------------------------------------------
// Kacheln werden pro Zeile zentriert, damit auch eine nicht volle untere
// Zeile mittig unter der oberen sitzt.
void tileRect(int index, int* outX, int* outY) {
  constexpr int kPerRow = 6;
  const int row      = index / kPerRow;
  const int col      = index % kPerRow;
  const int inRow    = std::min(kPerRow, static_cast<int>(kTileCount) - row * kPerRow);
  const int rowWidth = inRow * kTileW + (inRow - 1) * kTileGap;
  const int x0       = (kScrW - rowWidth) / 2;

  *outX = x0 + col * (kTileW + kTileGap);
  *outY = (row == 0) ? kTileY0 : kTileY1;
}

void drawTiles() {
  gDraw->fillRect(0, kTileY0 - 2, kScrW, (kTileY1 + kTileH) - (kTileY0 - 2), kColBg);

  for (int i = 0; i < kTileCount; ++i) {
    int x = 0, y = 0;
    tileRect(i, &x, &y);
    const bool selected = (i == app.tileIndex);

    uint16_t fill   = selected ? kColPanelHi : kColPanel;
    uint16_t border = selected ? kColLineHi  : kColLine;
    uint16_t text   = selected ? TFT_WHITE   : kColText;

    if (i == kTilePowerOff) {
      border = selected ? kColWarn : rgb565(120, 80, 40);
      if (app.pendingPowerOff) fill = rgb565(140, 70, 30);
    }
    const bool wakeTile = (i == kTilePowerOff && wolTileWakes());
    if (wakeTile) border = selected ? kColInfo : rgb565(40, 100, 130);
    if (i == kTileRfidRun && !app.rfidReady) text = kColLine;
    if (i == kTileSdBrowse && !app.sdReady) text = kColLine;
    if (i == kTileSetup && gOtaNotice) { border = kColInfo; text = kColInfo; }

    gDraw->fillRoundRect(x, y, kTileW, kTileH, 6, fill);
    gDraw->drawRoundRect(x, y, kTileW, kTileH, 6, border);
    fontSmall(); 
    drawClipped(wakeTile ? "WECKEN" : kTileLabels[i], x + kTileW / 2, y + kTileH / 2, kTileW - 6, text, middle_center);
  }
}

constexpr int kWolBoxX = (kScrW - 260) / 2;
constexpr int kWolBoxY = 50;
// Rueckfrage "c64u wecken?" im Kasten des Modals. Am CoreS3 loest ein Tipp
// direkt aus - beide Tasten tragen deshalb dauerhaft ihre Farbe (NEIN rot,
// JA gruen), darunter steht, was der Tipp bewirkt.
constexpr int kWolBtnW  = 100;
constexpr int kWolBtnH  = 26;
constexpr int kWolBtnY  = kWolBoxY + 24;
constexpr int kWolBtnNoX  = kScrW / 2 - 8 - kWolBtnW;
constexpr int kWolBtnYesX = kScrW / 2 + 8;

void drawWolAskButton(int x, const char* label, uint16_t color) {
  gDraw->fillRoundRect(x, kWolBtnY, kWolBtnW, kWolBtnH, 6, color);
  gDraw->drawRoundRect(x, kWolBtnY, kWolBtnW, kWolBtnH, 6, TFT_WHITE);
  fontText();
  drawClipped(label, x + kWolBtnW / 2, kWolBtnY + kWolBtnH / 2, kWolBtnW - 8, TFT_BLACK, middle_center);
}

void drawWolAsk() {
  gDraw->fillRoundRect(kWolBoxX, kWolBoxY, 260, 74, 10, rgb565(6, 10, 18));
  gDraw->drawRoundRect(kWolBoxX, kWolBoxY, 260, 74, 10, kWolColWarn);
  fontText();
  drawClipped("c64u nicht gefunden - wecken?", kScrW / 2, kWolBoxY + 12, 260 - 20, kWolColWarn, middle_center);
  drawWolAskButton(kWolBtnNoX,  "NEIN",  kColErr);
  drawWolAskButton(kWolBtnYesX, "JA", kColOk);
  fontSmall();
  drawClipped("Tipp auf JA weckt den c64u", kScrW / 2, kWolBoxY + 63, 260 - 16, kColLabel, middle_center);
}

// Tipper in der Rueckfrage: NEIN oder JA, daneben passiert nichts.
void wolAskTouch(int x, int y, uint32_t now) {
  if (y < kWolBtnY - 8 || y >= kWolBtnY + kWolBtnH + 8) return;
  if (x >= kWolBtnNoX - 8 && x < kScrW / 2)                  wolAskAnswer(now, false);
  else if (x >= kScrW / 2 && x < kWolBtnYesX + kWolBtnW + 8)  wolAskAnswer(now, true);
}

void drawModalOverlay(uint32_t now) {
  if (!modalVisible(now)) return;
  if (gWolAskOpen) { drawWolAsk(); return; }

  const int boxW = 260;
  const int boxH = 74;
  const int x = (kScrW - boxW) / 2;
  // Der Kasten muss ganz im Logoband (20..127) liegen. Ragte er in die
  // Kacheln, bliebe beim Ablaufen des Modals ein Streifen stehen: der
  // Home-Zweig von render() zeichnet nur den Logobereich nach.
  const int y = 50;

  gDraw->fillRoundRect(x, y, boxW, boxH, 10, rgb565(6, 10, 18));
  gDraw->drawRoundRect(x, y, boxW, boxH, 10, app.modalColor);
  gDraw->fillRoundRect(x + 6, y + 6, boxW - 12, 6, 3, app.modalColor);

  fontBig();
  const bool tooWide = gDraw->textWidth(app.modalText) > (boxW - 20);
  if (tooWide) { fontText(); } else { fontBig(); } 
  drawClipped(app.modalText, kScrW / 2, y + 44, boxW - 20, app.modalColor, middle_center);
}

// ---- Listenzeile --------------------------------------------------------
void drawListRow(int row, const String& left, const String& right, bool selected) {
  const int y = kListY + row * kRowH;
  const uint16_t fill   = selected ? kColPanelHi : kColPanel;
  const uint16_t border = selected ? kColLineHi  : kColLine;

  // Die Zeile endet vor der Scrollleiste, damit sich beide nicht ueberlagern.
  gDraw->fillRoundRect(8, y, kListRight - 8, kRowH - 4, 6, fill);
  gDraw->drawRoundRect(8, y, kListRight - 8, kRowH - 4, 6, border);

  fontText();
  drawClipped(left, 18, y + (kRowH - 4) / 2,
              right.isEmpty() ? kListRight - 28 : kListRight - 118,
              selected ? TFT_WHITE : kColText, middle_left);
  if (!right.isEmpty()) {
    fontText();
    drawClipped(right, kListRight - 10, y + (kRowH - 4) / 2, 100,
                selected ? kColOk : kColLabel, middle_right);
  }
}

// ---------------------------------------------------------------------------
// Fensteranfang der Listen
//
// `gListStart` ist die erste sichtbare Zeile und damit die einzige Wahrheit
// darueber, welcher Ausschnitt gerade zu sehen ist.
//
// Bei Tastenbedienung wurde das Fenster aus der Auswahl abgeleitet und immer
// auf sie zentriert. Am Touchscreen geht das nicht: der Benutzer schiebt die
// Liste mit dem Finger, ohne dabei etwas auszuwaehlen - das Fenster wuerde
// sonst sofort wieder zur Auswahl zurueckspringen. `listWindowStart()` begrenzt
// deshalb nur noch auf den gueltigen Bereich; nachgezogen wird die Ansicht
// ausdruecklich ueber `listEnsureVisible()`, wenn sich die Auswahl selbst
// bewegt (Blaetterfelder der Fussleiste).
// ---------------------------------------------------------------------------
int gListStart = 0;

int listWindowStart(int /*selected*/, int count) {
  if (count <= kListRows) {
    gListStart = 0;
    return 0;
  }
  gListStart = std::max(0, std::min(gListStart, count - kListRows));
  return gListStart;
}

void listEnsureVisible(int selected, int count) {
  if (count <= kListRows) { gListStart = 0; return; }
  if (selected < gListStart)              gListStart = selected;
  if (selected >= gListStart + kListRows) gListStart = selected - kListRows + 1;
  gListStart = std::max(0, std::min(gListStart, count - kListRows));
}

// Hoehe des Griffs: proportional zum sichtbaren Anteil, aber nie kleiner als
// kThumbMinH - sonst liesse er sich bei langen Listen nicht mehr treffen.
int scrollThumbHeight(int count) {
  if (count <= kListRows) return kScrollH;
  return std::max(kThumbMinH, (kScrollH * kListRows) / count);
}

void drawScrollbar(int start, int count) {
  if (count <= kListRows) return;             // passt alles, keine Leiste noetig

  const int trackX = kScrollX + 3;
  const int trackW = kScrollW - 6;
  gDraw->fillRoundRect(trackX, kScrollTop, trackW, kScrollH, trackW / 2, kColPanel);
  gDraw->drawRoundRect(trackX, kScrollTop, trackW, kScrollH, trackW / 2, kColLine);

  const int thumbH   = scrollThumbHeight(count);
  const int span     = kScrollH - thumbH;
  const int maxStart = count - kListRows;
  const int thumbY   = kScrollTop + (maxStart > 0 ? (span * start) / maxStart : 0);

  gDraw->fillRoundRect(kScrollX + 1, thumbY, kScrollW - 2, thumbH, 4, kColPanelHi);
  gDraw->drawRoundRect(kScrollX + 1, thumbY, kScrollW - 2, thumbH, 4, kColLineHi);
}

// Trefferflaeche der Scrollleiste. Sie beginnt genau dort, wo die Listenzeilen
// enden - sonst wuerde ein Tipper auf den rechten Rand einer Zeile in der Liste
// herumspringen, statt den Eintrag auszuwaehlen.
bool hitScrollbar(int x, int y) {
  return x >= kListRight && y >= kScrollTop && y < kScrollTop + kScrollH;
}

// Fensteranfang aus einer Beruehrung in der Scrollleiste ableiten. Der Griff
// setzt sich dabei mittig unter den Finger.
void scrollbarSeek(int y, int count) {
  if (count <= kListRows) return;
  const int thumbH   = scrollThumbHeight(count);
  const int span     = std::max(1, kScrollH - thumbH);
  const int maxStart = count - kListRows;
  int rel = y - kScrollTop - thumbH / 2;
  rel = std::max(0, std::min(rel, span));
  gListStart = std::max(0, std::min((rel * maxStart + span / 2) / span, maxStart));
}

// ---- CPU-Menue ----------------------------------------------------------
void drawCpuMenu() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("CPU SPEED");
  fontSmall(); 
  drawClipped(String("aktuell: ") + app.currentCpuValue, kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20, kColOk, top_center);

  const int count    = static_cast<int>(app.cpuChoiceCount);
  const int selected = std::max(0, std::min(app.cpuIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListRow(row, app.cpuDisplayOptions[index],
                app.cpuDisplayOptions[index] == app.currentCpuValue ? "aktiv" : "",
                index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar("Wert antippen", true, true);
}

// ---- Statusseite --------------------------------------------------------
void drawStatusScreen() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar((String("STATUS   v") + kFwVersion).c_str());

  const bool wifiOk = WiFi.status() == WL_CONNECTED;
  auto line = [](int row, const char* label, const String& value, uint16_t color) {
    const int y = kListY + row * 20;
    fontText(); 
    drawClipped(label, 16, y, 120, kColLabel, top_left);
    fontText(); 
    drawClipped(value, kScrW - 16, y, 180, color, top_right);
  };

  if (gDirectMode && !app.portalActive) {
    // Direktmodus: eigener Accesspoint statt WLAN-Verbindung
    line(0, "Direkt", gDirectApUp ? gDirectSsid : String("startet..."),
         gDirectApUp ? kColOk : kColWarn);
    line(1, "IP",     gDirectApUp ? WiFi.softAPIP().toString() : String("---"), kColText);
    line(2, "Geraete", String(static_cast<unsigned>(directStationCount())), kColText);
  } else {
    line(0, "WiFi",   wifiOk ? staSsid() : String("disconnected"), wifiOk ? kColOk : kColWarn);
    line(1, "IP",     wifiOk ? WiFi.localIP().toString() : String("---"), kColText);
    line(2, "RSSI",   wifiOk ? String(staRssi()) + " dBm" : String("---"), kColText);
  }
  line(3, "c64u",   targetHost(), kColText);
  line(4, "Target", app.connection.targetReachable ? "reachable" : "not reached",
       app.connection.targetReachable ? kColOk : kColWarn);
  line(5, "Auth",   app.connection.authOk ? "ok" : "not verified",
       app.connection.authOk ? kColOk : kColWarn);
  line(6, "CPU",    app.currentCpuValue, kColText);

  const String hw = String("SD ") + (app.sdReady ? "ok" : "-") +
                    "   RFID " + (app.rfidReady ? "ok" : "-") +
                    "   Heap " + String(ESP.getFreeHeap() / 1024) + "k" +
                    "   Akku " + batteryText() +
                    "   WoL " + (gC64Mac.isEmpty() ? "-" : "ok");
  fontSmall(); 
  drawClipped(hw, 16, kListY + 7 * 20 - 2, kScrW - 32, kColLabel, top_left);
  fontSmall();
  drawClipped(app.connection.detail, 16, kListY + 7 * 20 + 8, kScrW - 32, kColInfo, top_left);

  drawHintBar("Flaeche antippen = Verbindungstest");
}

// ---- Einstellungen ------------------------------------------------------
String settingsValue(size_t index) {
  switch (index) {
    case kSetNfcWrite:      return app.rfidReady ? "Karte" : "kein RFID";
    case kSetNfcInfo:       return app.rfidReady ? "lesen" : "kein RFID";
    case kSetNfcDump:       return app.rfidReady ? "sichern" : "kein RFID";
    case kSetNfcRestore:    return app.rfidReady ? "schreiben" : "kein RFID";
    case kSetNfcRandom:     return app.rfidReady ? "Ordner" : "kein RFID";
    case kSetNfcCmd:        return app.rfidReady ? "Befehl" : String("kein RFID");
    case kSetCardConfirm:   return cardConfirmLabel(app.settings.cardConfirmS);
    case kSetWifi:          return gDirectMode ? String("Direkt")
                                 : WiFi.status() == WL_CONNECTED
                                       ? staSsid()
                                       : String(gWifiCount == 0 ? "einrichten" : "getrennt");
    case kSetFwUpdate:      return otaSettingValue();
    case kSetAutoUpdate:    return app.settings.autoUpdate ? "On" : "Off";
    case kSetAutoNfc:       return app.rfidReady ? autoNfcLabel(app.settings.autoNfc) : String("kein RFID");
    case kSetPowerOffTime:  return timeStepLabel(app.settings.powerOffConfirmDs);
    case kSetAnimations:    return app.settings.animationsEnabled ? "On" : "Off";
    case kSetEffect:        return effectLabel(app.settings.effectMode);
    case kSetFxDetail:      return fxDetailLabel(app.settings.fxDetail);
    case kSetAnimSpeed:     return animationSpeedLabel(app.settings.animationSpeed);
    case kSetEffectTime:    return effectDurationLabel(app.settings.effectDuration);
    case kSetStaticTime:    return staticDurationLabel(app.settings.staticDuration);
    case kSetBrightness:    return String(app.settings.brightness);
    case kSetLed:           return app.settings.ledEnabled ? "On" : "Off";
    case kSetLedBright:     return app.settings.ledEnabled ? String(app.settings.ledBrightness)
                                                           : String("LED aus");
    case kSetDiskAction:    return diskActionLabel(app.settings.diskAction);
    case kSetDiskDrive:     return uploadDriveLabel(app.settings.uploadDrive);
    case kSetJoystick:      return app.joyValue.isEmpty() ? String("?")
                                                          : joyLabelFromToken(app.joyValue);
    case kSetBeep:          return app.settings.beepEnabled ? "On" : "Off";
    case kSetFactoryReset:  return "Now";
  }
  return "";
}

// ---------------------------------------------------------------------------
// WLAN-Einrichtung
// ---------------------------------------------------------------------------
String wifiMenuValue(size_t index) {
  switch (index) {
    case kWifiDirect:       return gDirectMode ? "an" : "aus";
    case kWifiDirectNet:    return gDirectNet;
    case kWifiDirectNum: {
      const int num = directNumFromSsid(gDirectSsid);
      return num < 0 ? String("frei") : num == 0 ? String("-") : String(num);
    }
    case kWifiScanNow:
      return app.wifiScanCount == 0 ? String("suchen")
                                    : String(static_cast<unsigned>(app.wifiScanCount));
    case kWifiFromSd:       return app.sdReady ? "wifi.txt" : "keine SD";
    case kWifiPortal:       return app.portalActive ? "an" : "aus";
    case kWifiConnectSaved: return String(static_cast<unsigned>(gWifiCount));
    case kWifiToCard:       return gWifiCount == 0 ? "leer" : "schreiben";
    case kWifiToSd:         return !app.sdReady  ? "keine SD"
                                 : gWifiCount == 0 ? "leer"
                                                   : "wifi.txt";
    case kWifiDeleteOne:    return gWifiCount == 0 ? "leer" : "waehlen";
    case kWifiDeleteAll:    return "Reset";
  }
  return "";
}

void drawWifiMenu() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("WLAN");

  fontSmall();
  const bool online = WiFi.status() == WL_CONNECTED;
  if (gDirectMode) {
    drawClipped(String("Direkt: ") + gDirectSsid, kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20,
                gDirectApUp ? kColInfo : kColWarn, top_center);
  } else {
    drawClipped(online ? staSsid() : String(gWifiCount == 0 ? "kein Netz gespeichert"
                                                              : "nicht verbunden"),
                kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20, online ? kColOk : kColWarn,
                top_center);
  }

  const int count    = static_cast<int>(kWifiMenuCount);
  const int selected = std::max(0, std::min(app.wifiMenuIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListRow(row, kWifiMenuItems[index], wifiMenuValue(index), index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar("Eintrag antippen", true, true);
}

void drawWifiScan() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("NETZ WAEHLEN");

  const int count = static_cast<int>(app.wifiScanCount);
  if (count == 0) {
    fontText();
    drawClipped("kein Netz gefunden", kScrW / 2, kListY + 40, kScrW - 20, kColWarn, middle_center);
    drawHintBar("");
    return;
  }

  const int selected = std::max(0, std::min(app.wifiScanIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    String    info  = String(static_cast<int>(gWifiScan[index].rssi)) + " dBm";
    if (wifiProfileIndex(gWifiScan[index].ssid) >= 0) info = "bekannt";
    else if (gWifiScan[index].open)                   info = "offen";
    drawListRow(row, gWifiScan[index].ssid, info, index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar("Eintrag antippen", true, true);
}

void drawWifiSaved() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar(app.wifiSavedDelete ? "NETZ LOESCHEN"
                                   : (app.wifiSavedToCard ? "AUF NFC-KARTE" : "GESPEICHERT"));

  const int count = static_cast<int>(gWifiCount);
  if (count == 0) {
    fontText();
    drawClipped("noch kein Netz gespeichert", kScrW / 2, kListY + 40, kScrW - 20,
                kColWarn, middle_center);
    drawHintBar("");
    return;
  }

  const int selected = std::max(0, std::min(app.wifiSavedIndex, count - 1));
  const int start    = listWindowStart(selected, count);
  const bool online  = WiFi.status() == WL_CONNECTED;

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    const bool active = online && staSsid() == gWifiProfiles[index].ssid;
    drawListRow(row, gWifiProfiles[index].ssid,
                active ? "aktiv" : (gWifiProfiles[index].pass.isEmpty() ? "offen" : ""),
                index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar(app.wifiSavedDelete ? "Antippen = loeschen"
                                  : (app.wifiSavedToCard ? "Antippen = auf Karte"
                                                         : "Antippen = verbinden"),
              true, true);
}

void drawWifiCard() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("WLAN-PASSWORT");

  gDraw->fillRoundRect(24, kListY + 8, kScrW - 48, 108, 10, kColPanel);
  gDraw->drawRoundRect(24, kListY + 8, kScrW - 48, 108, 10, kColInfo);

  fontSmall();
  drawClipped("Netz:", kScrW / 2, kListY + 26, kScrW - 70, kColLabel, middle_center);
  fontText();
  drawClipped(app.wifiPendingSsid.isEmpty() ? String("von der Karte") : app.wifiPendingSsid,
              kScrW / 2, kListY + 46, kScrW - 70, kColOk, middle_center);
  fontSmall();
  drawClipped(app.rfidReady ? "Karte mit Passwort auflegen" : "RFID2 nicht gefunden",
              kScrW / 2, kListY + 72, kScrW - 70, app.rfidReady ? kColText : kColErr,
              middle_center);
  drawClipped("Textkarte: WIFI:S:..;P:..;;", kScrW / 2, kListY + 92, kScrW - 70,
              kColLabel, middle_center);

  drawClipped(app.wifiHint, kScrW / 2, kListY + 130, kScrW - 20, kColInfo, middle_center);
  drawHintBar("");
}

void drawWifiPortal() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("SETUP-PORTAL");

  fontSmall();
  drawClipped("Mit diesem Netz verbinden:", kScrW / 2, kListY + 6, kScrW - 20,
              kColLabel, middle_center);
  fontText();
  drawClipped(kPortalSsid, kScrW / 2, kListY + 26, kScrW - 20, kColOk, middle_center);

  fontSmall();
  drawClipped("Passwort:", kScrW / 2, kListY + 50, kScrW - 20, kColLabel, middle_center);
  fontText();
  drawClipped(kPortalPass, kScrW / 2, kListY + 70, kScrW - 20, kColOk, middle_center);

  fontSmall();
  drawClipped("dann im Browser oeffnen:", kScrW / 2, kListY + 94, kScrW - 20,
              kColLabel, middle_center);
  fontText();
  drawClipped(app.portalActive ? WiFi.softAPIP().toString() : String("---"),
              kScrW / 2, kListY + 114, kScrW - 20, kColInfo, middle_center);

  const uint32_t leftMs = (millis() - app.portalTouchedMs >= kPortalIdleMs)
                              ? 0
                              : (kPortalIdleMs - (millis() - app.portalTouchedMs));
  fontSmall();
  drawClipped(String("endet in ") + String(leftMs / 1000) + "s", kScrW / 2, kListY + 138,
              kScrW - 20, kColLabel, middle_center);
  drawHintBar("Zurueck beendet das Portal");
}

// Direktmodus: alles, was am c64u einzutragen ist, auf einen Blick.
void drawWifiDirect() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("DIREKTMODUS");

  fontSmall();
  drawClipped("Am c64u als WLAN eintragen:", kScrW / 2, kListY + 6, kScrW - 20,
              kColLabel, middle_center);
  fontText();
  drawClipped(gDirectSsid, kScrW / 2, kListY + 26, kScrW - 20, kColOk, middle_center);

  fontSmall();
  drawClipped("Passwort:", kScrW / 2, kListY + 50, kScrW - 20, kColLabel, middle_center);
  fontText();
  drawClipped(gDirectPass, kScrW / 2, kListY + 70, kScrW - 20, kColOk, middle_center);

  fontText();
  drawClipped(String("c64u: ") + targetHost(), kScrW / 2, kListY + 96, kScrW - 20,
              kColInfo, middle_center);

  const size_t stations = directStationCount();
  String   state;
  uint16_t color = kColWarn;
  if (!gDirectApUp)                        state = "Accesspoint startet...";
  else if (app.connection.authOk)          { state = "c64u verbunden"; color = kColOk; }
  else if (app.connection.targetReachable) state = "c64u: Passwort pruefen";
  else if (stations == 0)                  state = "warte auf den c64u";
  else                                     state = String(static_cast<unsigned>(stations)) +
                                                   " Geraet(e), suche c64u";
  fontSmall();
  drawClipped(state, kScrW / 2, kListY + 120, kScrW - 20, color, middle_center);
  drawClipped(String("CoreS3: ") + (gDirectApUp ? WiFi.softAPIP().toString() : String("---")),
              kScrW / 2, kListY + 138, kScrW - 20, kColLabel, middle_center);
  drawHintBar("Aus: WLAN > Direktmodus");
}

void drawSettings() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("SETTINGS");

  const int count    = static_cast<int>(kSettingsCount);
  const int selected = std::max(0, std::min(app.settingsIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListRow(row, kSettingsItems[index], settingsValue(index), index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar("tippen = aendern", true, true);
}

// ---- SD-Browser ---------------------------------------------------------
void drawSdBrowser() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar(app.sdPickMode == 3 ? "ZUFALLS-ORDNER"
               : app.sdPickMode == 1 ? "AUF KARTE SCHREIBEN"
               : app.sdPickMode == 2 ? "DUMP WAEHLEN" : "SD-KARTE");
  fontSmall();
  drawClipped("lang tippen = ..", 8, kTitleY + kTitleH / 2, 90, kColLabel, middle_left);
  fontSmall(); 
  drawClipped(app.sdPath, kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20, kColInfo, top_center);

  const int count = sdBrowserCount();

  if (count == 0) {
    fontText(); 
    drawClipped("keine passenden Dateien", kScrW / 2, kListY + 40, kScrW - 20, kColWarn, middle_center);
  } else {
    const int selected = std::max(0, std::min(app.sdIndex, count - 1));
    const int start    = listWindowStart(selected, count);

    for (int row = 0; row < kListRows && start + row < count; ++row) {
      const int index = start + row;
      String left, right;
      const int slot = sdBrowserSlot(index);
      if (slot == -1) {
        left  = "..";
        right = "up";
      } else if (slot == -2) {
        left  = "[dieser Ordner]";
        right = "Zufall";
      } else {
        const DirEntryInfo& e = app.sdEntries[slot];
        left  = e.name;
        right = e.isDir ? "dir" : lowerExt(e.name);
      }
      drawListRow(row, left, right, index == selected);
    }
    drawScrollbar(start, count);
  }
  drawHintBar(app.sdPickMode ? "tippen = waehlen" : "lang = Ordner hoch", true, true);
}

// ---- Befehl fuer eine Karte auswaehlen ----------------------------------
void drawCmdPick() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("KARTEN-BEFEHL");
  fontSmall();
  drawClipped("wird auf die Karte geschrieben", kScrW / 2, kTitleY + kTitleH + 2,
              kScrW - 20, kColInfo, top_center);

  const int count    = static_cast<int>(cmdListCount());
  const int selected = std::max(0, std::min(app.cmdIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    const CardCommand c = cmdListAt(static_cast<size_t>(index));
    drawListRow(row, cardCommandLabel(c),
                cmdListTag(static_cast<size_t>(index)), index == selected);
  }
  drawScrollbar(start, count);
  drawHintBar("Eintrag antippen", true, true);
}

// ---- RFID-Seiten --------------------------------------------------------
void drawRfidScreen() {
  const bool writeMode = (app.screen == ScreenMode::RfidWrite ||
                          app.screen == ScreenMode::RfidRestore);
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);

  const char* title = "KARTE LESEN & STARTEN";
  if (app.screen == ScreenMode::RfidWrite)   title = "KARTE SCHREIBEN";
  if (app.screen == ScreenMode::RfidDump)    title = "KARTE AUF SD SICHERN";
  if (app.screen == ScreenMode::RfidRestore) title = "DUMP ZURUECKSCHREIBEN";
  drawTitleBar(title);

  const int boxY = kListY + 6;
  gDraw->fillRoundRect(16, boxY, kScrW - 32, 96, 10, kColPanel);
  gDraw->drawRoundRect(16, boxY, kScrW - 32, 96, 10, writeMode ? kColWarn : kColInfo);

  fontText(); 
  drawClipped(app.rfidReady ? "Karte auf den Reader legen" : "RFID2 nicht gefunden", kScrW / 2, boxY + 26, kScrW - 50, app.rfidReady ? kColText : kColErr, middle_center);

  if (app.rfidReady) {
    fontSmall();
    drawClipped("MIFARE Classic  oder  NTAG213/215/216", kScrW / 2, boxY + 42,
                kScrW - 50, kColLabel, middle_center);
  }

  if (writeMode) {
    const bool restore = (app.screen == ScreenMode::RfidRestore);
    const bool command = !restore && !app.pendingCardText.isEmpty();
    fontSmall();
    drawClipped(restore ? "Dump:" : (command ? "Befehl:" : "Pfad:"), kScrW / 2, boxY + 52,
                kScrW - 50, kColLabel, middle_center);
    fontSmall();
    drawClipped(restore ? app.pendingDump : (command ? app.pendingCardText : app.pendingPath),
                kScrW / 2, boxY + 70, kScrW - 50, kColOk, middle_center);
  } else {
    fontSmall(); 
    drawClipped(app.lastCardPath.isEmpty() ? String("noch keine Karte gelesen") : app.lastCardPath, kScrW / 2, boxY + 62, kScrW - 50, kColLabel, middle_center);
  }

  fontText(); 
  drawClipped(app.rfidHint, kScrW / 2, boxY + 112, kScrW - 30, kColInfo, middle_center);

  if (app.cardPowerOffPending) {
    const int32_t left = static_cast<int32_t>(app.cardPowerOffUntilMs - millis());
    drawHintBar((String("POWER OFF? ") + String(std::max<int32_t>(0, left) / 1000 + 1) +
                 "s  Flaeche antippen = JA").c_str());
  } else {
    drawHintBar("");
  }
}

// ---- Karten-Info --------------------------------------------------------
void drawRfidInfoScreen() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);

  const bool page2 = (app.infoPage == 1);
  drawTitleBar(page2 ? "KARTEN-INFO   ROHDATEN" : "KARTEN-INFO");

  const String* lines = page2 ? app.infoLines2 : app.infoLines;
  const size_t  count = page2 ? app.infoCount2 : app.infoCount;

  if (app.infoCount == 0) {
    fontText();
    drawClipped(app.rfidReady ? "Karte auf den Reader legen" : "RFID2 nicht gefunden",
                kScrW / 2, kListY + 40, kScrW - 30,
                app.rfidReady ? kColText : kColErr, middle_center);
    fontSmall();
    drawClipped("MIFARE Classic  oder  NTAG213/215/216", kScrW / 2, kListY + 62,
                kScrW - 30, kColLabel, middle_center);
  } else {
    constexpr int kValueX  = 78;
    constexpr int kRowStep = 13;
    const int valueW = kScrW - kValueX - 8;

    fontSmall();
    // Font0 ist eine Festbreitenschrift - so laesst sich die Zeilenlaenge
    // direkt ausrechnen, ohne jede Teilzeichenkette zu vermessen.
    const int charW   = std::max(1, gDraw->textWidth("W"));
    const size_t perRow = std::max<size_t>(8, static_cast<size_t>(valueW / charW));

    int y = kListY - 4;
    if (count == 0) {
      fontSmall();
      drawClipped("keine Rohdaten vorhanden", kValueX, y, valueW, kColLabel, top_left);
    }
    for (size_t i = 0; i < count && y <= kHintY - 12; ++i) {
      const String& line = lines[i];
      // Die ersten zehn Zeichen sind die Beschriftung, danach der Wert
      fontSmall();
      drawClipped(line.substring(0, 10), 10, y, 66, kColLabel, top_left);

      String value = line.substring(10);
      if (value.isEmpty()) { y += kRowStep; continue; }

      // Lange Werte umbrechen, moeglichst an einem Schraegstrich
      while (!value.isEmpty() && y <= kHintY - 12) {
        size_t cut = std::min(perRow, static_cast<size_t>(value.length()));
        if (cut < static_cast<size_t>(value.length())) {
          const int slash = value.lastIndexOf('/', static_cast<int>(cut) - 1);
          if (slash > static_cast<int>(cut) / 2) cut = static_cast<size_t>(slash) + 1;
        }
        fontSmall();
        drawClipped(value.substring(0, cut), kValueX, y, valueW, kColText, top_left);
        value = value.substring(cut);
        y += kRowStep;
      }
    }
  }

  if (app.infoCount == 0) {
    drawHintBar("");
  } else {
    drawHintBar(page2 ? "Seite 2/2 - antippen blaettert" : "Seite 1/2 - antippen blaettert");
  }
}

// ---- Fortschritt --------------------------------------------------------
void drawBusyScreen() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar(app.busyTitle.c_str());

  const int barX = 24;
  const int barW = kScrW - 48;
  const int barY = kListY + 54;

  fontText(); 
  drawClipped(app.busyDetail, kScrW / 2, kListY + 24, kScrW - 40, kColText, middle_center);

  gDraw->drawRoundRect(barX, barY, barW, 18, 5, kColLine);
  if (app.busyTotal > 0) {
    const int filled = static_cast<int>((static_cast<uint64_t>(barW - 4) * app.busySent) / app.busyTotal);
    gDraw->fillRect(barX + 2, barY + 2, std::max(0, filled), 14, kColOk);
    char buf[48];
    snprintf(buf, sizeof(buf), "%u / %u kB",
             static_cast<unsigned>(app.busySent / 1024), static_cast<unsigned>(app.busyTotal / 1024));
    fontSmall(); 
    drawClipped(buf, kScrW / 2, barY + 34, kScrW - 40, kColLabel, middle_center);
  } else {
    fontSmall(); 
    drawClipped("bitte warten...", kScrW / 2, barY + 34, kScrW - 40, kColLabel, middle_center);
  }
  drawHintBar("UPLOAD LAEUFT", false, false);
}

// ===========================================================================
//  Firmware-Update aus dem Internet (OTA)
// ===========================================================================
// Die Installationsseite (webflash, build-webflash.sh) legt je Geraet und
// Sprache neben die firmware.bin eine ota.json:
//   {"variant":"cores3-de","version":"1.7.0","size":1198928,
//    "sha256":"<64 Hex-Zeichen>","sig":"<Base64>","file":"firmware.bin"}
// "sig" ist eine ECDSA-Signatur (P-256, SHA-256) ueber den Text
// "<variant>|<version>|<sha256>", erstellt mit Martins privatem Schluessel.
// Installiert wird nur, wenn die Signatur zum hier eingebauten oeffentlichen
// Schluessel passt und die heruntergeladene Datei genau diese Pruefsumme hat.
// Damit ist egal, auf welchem Weg die Datei kam. Die HTTPS-Verbindung wird
// deshalb bewusst nicht gegen ein Stammzertifikat geprueft: Let's Encrypt
// wechselt seine Wurzeln, ein fest eingebautes Zertifikat wuerde Updates
// irgendwann unmoeglich machen.
// Geschrieben wird in den zweiten Programmplatz (Partitionen min_spiffs.csv);
// erst nach erfolgreicher Pruefung startet das Geraet von dort. Mit der alten
// Aufteilung (huge_app.csv) gibt es keinen zweiten Platz - dann muss einmal
// per USB bzw. webflash neu installiert werden.
// ===========================================================================
#ifndef C64U_OTA_BASE_URL
#define C64U_OTA_BASE_URL "https://1mhz.de/M5-webflash/firmware/"
#endif
// Zum Testen per Build-Flag ueberschreibbar, z. B. -DC64U_OTA_BASE_URL=\"http://192.168.1.10:8000/\"
constexpr const char* kOtaBaseUrl = C64U_OTA_BASE_URL;
constexpr const char* kOtaVariant = "cores3-de";
static const char kOtaPubKey[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEyoEpN6Mj9S5ja9mmVtad3+FazVpg\n"
    "yfPRmLrmInidqSQ46fVy7jWciQWoxYgKBlzb5vzjH8DdV5oiQ3QAEUdFLg==\n"
    "-----END PUBLIC KEY-----\n";

enum class OtaState : uint8_t { Idle, UpToDate, Available, Error };
struct OtaInfo {
  OtaState state = OtaState::Idle;
  String   version;
  String   sha256;
  String   sig;
  String   file;
  String   detail;
  size_t   size = 0;
};
OtaInfo gOta;

String otaSettingValue() {
  return gOta.state == OtaState::Available ? String("neu ") + gOta.version : String("v") + kFwVersion;
}

// "1.10.0" ist neuer als "1.9.2": Stelle fuer Stelle als Zahl vergleichen.
int compareVersions(const String& a, const String& b) {
  size_t ia = 0, ib = 0;
  for (int part = 0; part < 4; ++part) {
    long va = 0, vb = 0;
    while (ia < a.length() && isdigit(static_cast<unsigned char>(a[ia]))) va = va * 10 + (a[ia++] - '0');
    while (ib < b.length() && isdigit(static_cast<unsigned char>(b[ib]))) vb = vb * 10 + (b[ib++] - '0');
    if (va != vb) return va < vb ? -1 : 1;
    if (ia < a.length()) ++ia;
    if (ib < b.length()) ++ib;
  }
  return 0;
}

String otaHex(const uint8_t* data, size_t len) {
  static const char* hex = "0123456789abcdef";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out += hex[data[i] >> 4];
    out += hex[data[i] & 0x0F];
  }
  return out;
}

// Gibt es einen zweiten Programmplatz, in den ein Update passt?
bool otaSlotAvailable() { return esp_ota_get_next_update_partition(nullptr) != nullptr; }

// Signatur aus der ota.json gegen den eingebauten Schluessel pruefen.
bool otaSignatureOk(const String& message, const String& sigB64) {
  uint8_t sig[96];
  size_t  sigLen = 0;
  if (mbedtls_base64_decode(sig, sizeof(sig), &sigLen,
                            reinterpret_cast<const unsigned char*>(sigB64.c_str()), sigB64.length()) != 0) {
    return false;
  }
  uint8_t hash[32];
  const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mbedtls_md(md, reinterpret_cast<const unsigned char*>(message.c_str()), message.length(), hash) != 0) {
    return false;
  }
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  int rc = mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const unsigned char*>(kOtaPubKey), sizeof(kOtaPubKey));
  if (rc == 0) rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sigLen);
  mbedtls_pk_free(&pk);
  return rc == 0;
}

// https -> verschluesselt, aber ohne Zertifikatspruefung (siehe oben); http nur zum Testen.
bool otaBegin(HTTPClient& http, WiFiClientSecure& tls, WiFiClient& plain, const String& url) {
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (url.startsWith("https://")) {
    tls.setInsecure();
    return http.begin(tls, url);
  }
  return http.begin(plain, url);
}

void otaFail(OtaInfo& o, const String& detail) {
  o.state  = OtaState::Error;
  o.detail = detail;
}
void otaFail(const String& detail) { otaFail(gOta, detail); }

// ota.json holen und pruefen. Ergebnis steht danach in gOta.
void otaFetch(OtaInfo& out) {
  out = OtaInfo();
  if (gDirectMode || WiFi.status() != WL_CONNECTED) { otaFail(out, "nur im Heimnetz"); return; }

  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/ota.json")) {
    otaFail(out, "keine Verbindung");
    return;
  }
  const char* wantHeaders[] = {"Content-Type"};
  http.collectHeaders(wantHeaders, 1);
  const int code = http.GET();
  if (code != 200) {
    http.end();
    otaFail(out, code > 0 ? "HTTP " + String(code) : String("kein Internet"));
    return;
  }
  // Eine ota.json ist klein (unter 1 KB). Webseiten (fehlende Datei) gar nicht erst einlesen.
  const String ctype = http.header("Content-Type");
  if (ctype.indexOf("html") >= 0 || http.getSize() > 4096) {
    http.end();
    otaFail(out, "keine Update-Datei");
    return;
  }
  const String body = http.getString();
  http.end();

  DynamicJsonDocument doc(1024);
  // Fehlt die Datei, leitet der Webserver auf eine HTML-Seite um (HTTP 200).
  if (body.startsWith("<") || body.indexOf("<html") >= 0) { otaFail(out, "keine Update-Datei"); return; }
  if (deserializeJson(doc, body) != DeserializationError::Ok) { otaFail(out, "ota.json defekt"); return; }
  const String variant = doc["variant"] | "";
  out.version = String(doc["version"] | "");
  out.sha256  = String(doc["sha256"] | "");
  out.sig     = String(doc["sig"] | "");
  out.file    = String(doc["file"] | "firmware.bin");
  out.size    = doc["size"] | 0;
  out.sha256.toLowerCase();

  if (variant != kOtaVariant) { otaFail(out, "falsches Geraet"); return; }
  if (out.version.isEmpty() || out.size == 0 || out.sha256.length() != 64 || out.sig.isEmpty() ||
      out.file.indexOf('/') >= 0) {
    otaFail(out, "ota.json unvollstaendig");
    return;
  }
  if (!otaSignatureOk(variant + "|" + out.version + "|" + out.sha256, out.sig)) {
    otaFail(out, "Signatur ungueltig");
    return;
  }
  out.state = compareVersions(out.version, kFwVersion) > 0 ? OtaState::Available : OtaState::UpToDate;
}

volatile bool gOtaAutoRunning = false;
volatile bool gOtaAutoDone    = false;
OtaInfo       gOtaAutoResult;
bool          gOtaAutoTried   = false;   // ohne Uhrzeit: einmal pro Einschalten
uint32_t      gOtaAutoRetryMs = 0;

void otaCheck() {
  // Laeuft gerade die Suche im Hintergrund, auf deren Ende warten (nie zwei TLS-Verbindungen).
  while (gOtaAutoRunning) delay(20);
  otaFetch(gOta);
}

// Automatische Suche: hoechstens einmal am Tag, nur im Heimnetz, nur auf dem
// Startbild, in einer eigenen Task (der TLS-Aufbau dauert 1-3 s und soll die
// Anzeige nicht anhalten). Es wird nur gemeldet, nie selbst installiert.
// Der Tag steht in NVS (c64uremote/ota_day, JJJJMMTT); ohne gueltige Uhrzeit
// wird einmal pro Einschalten gesucht.
void otaAutoTask(void*) {
  OtaInfo result;
  otaFetch(result);
  gOtaAutoResult  = result;
  __sync_synchronize();
  gOtaAutoDone    = true;
  gOtaAutoRunning = false;
  vTaskDelete(nullptr);
}

uint32_t otaToday() {
  struct tm t;
  if (!getLocalTime(&t, 0) || t.tm_year < 124) return 0;
  return static_cast<uint32_t>((t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday);
}

void otaAutoService(uint32_t now) {
  static bool ntpStarted = false;
  if (gOtaAutoDone) {
    gOtaAutoDone = false;
    const OtaInfo result = gOtaAutoResult;
    Serial.printf("[OTA] auto: state=%d v=%s %s screen=%d\n", static_cast<int>(result.state),
                  result.version.c_str(), result.detail.c_str(), static_cast<int>(app.screen));
    if (result.state == OtaState::UpToDate || result.state == OtaState::Available) {
      const uint32_t today = otaToday();
      if (today != 0) {
        prefs.begin("c64uremote", false);
        prefs.putUInt("ota_day", today);
        prefs.end();
      }
      if (result.state == OtaState::Available && app.screen != ScreenMode::FwUpdate) {
        gOta              = result;
        gOtaNotice        = true;
        gOtaNoticeVersion = result.version;
        app.screenDirty   = true;
        if (app.screen == ScreenMode::Home) setModal("UPDATE v" + result.version, kColInfo, now, 6000);
      }
    } else {
      gOtaAutoRetryMs = now + 3600000UL;   // kein Internet o. ae.: in einer Stunde nochmal
      gOtaAutoTried   = false;
    }
    return;
  }
  if (!app.settings.autoUpdate || gOtaAutoRunning || gDirectMode || !netReady()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!ntpStarted) {
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
    ntpStarted = true;
  }
  if (now < 45000UL) return;                                   // erst einmal in Ruhe starten
  if (gOtaAutoRetryMs != 0 && static_cast<int32_t>(now - gOtaAutoRetryMs) < 0) return;
  if (app.screen != ScreenMode::Home || now - app.lastInteractionMs < 5000) return;
  if (gOta.state == OtaState::Available) return;              // schon gefunden
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 45000) return;

  const uint32_t today = otaToday();
  if (today != 0) {
    prefs.begin("c64uremote", true);
    const uint32_t last = prefs.getUInt("ota_day", 0);
    prefs.end();
#ifndef C64U_OTA_BASE_URL
    if (last == today) return;     // Testserver-Build: jedes Einschalten pruefen
#else
    (void)last;
    if (gOtaAutoTried) return;
#endif
  } else {
    if (now < 180000UL || gOtaAutoTried) return;               // 3 min auf NTP warten
  }
  gOtaAutoTried   = true;
  gOtaAutoRetryMs = 0;
  gOtaAutoRunning = true;
  Serial.printf("[OTA] auto: suche (heap %u)\n", static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  if (xTaskCreate(otaAutoTask, "otaAuto", 12288, nullptr, 1, nullptr) != pdPASS) gOtaAutoRunning = false;
}

// Laedt die Firmware in den freien Programmplatz. Leer = alles gut.
String otaDownload() {
  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/" + gOta.file)) return "keine Verbindung";
  const int code = http.GET();
  if (code != 200) {
    http.end();
    return code > 0 ? "HTTP " + String(code) : String("Download fehlgeschlagen");
  }
  const int len = http.getSize();
  if (len > 0 && static_cast<size_t>(len) != gOta.size) { http.end(); return "Groesse passt nicht"; }
  if (!Update.begin(gOta.size, U_FLASH)) { http.end(); return "kein Platz fuer Update"; }

  mbedtls_md_context_t md;
  mbedtls_md_init(&md);
  mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
  mbedtls_md_starts(&md);

  WiFiClient* stream = http.getStreamPtr();
  static uint8_t buf[2048];
  size_t   done     = 0;
  uint32_t lastData = millis();
  uint32_t lastDraw = 0;
  String   err;
  while (done < gOta.size) {
    const size_t avail = stream->available();
    if (avail == 0) {
      if (!http.connected())                { err = "Verbindung abgebrochen";   break; }
      if (millis() - lastData > 15000)      { err = "Zeitueberschreitung"; break; }
      delay(2);
      continue;
    }
    const size_t want = std::min(sizeof(buf), std::min(avail, gOta.size - done));
    const int n = stream->readBytes(buf, want);
    if (n <= 0) continue;
    lastData = millis();
    mbedtls_md_update(&md, buf, n);
    if (Update.write(buf, n) != static_cast<size_t>(n)) { err = "Schreibfehler"; break; }
    done += n;
    if (millis() - lastDraw > 250) {
      publishProgress(done, gOta.size);
      lastDraw = millis();
    }
  }
  http.end();

  uint8_t hash[32];
  mbedtls_md_finish(&md, hash);
  mbedtls_md_free(&md);
  if (err.isEmpty() && done != gOta.size)                err = "Download unvollstaendig";
  if (err.isEmpty() && otaHex(hash, 32) != gOta.sha256)  err = "Pruefsumme falsch";
  if (!err.isEmpty()) {
    Update.abort();
    return err;
  }
  if (!Update.end(true)) return "Update fehlgeschlagen";   // setzt den neuen Startplatz
  return "";
}

// Nach dem Bestaetigen: herunterladen, pruefen, umschalten, neu starten.
void otaInstall(uint32_t now) {
  if (gOta.state != OtaState::Available) return;
  if (!otaSlotAvailable()) {
    otaFail("erst per USB neu installieren");
    beep(500, 160);
    return;
  }
  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = "Firmware-Update";
  app.busyDetail   = "v" + gOta.version;
  app.busySent     = 0;
  app.busyTotal    = gOta.size;
  drawBusyScreen();

  const String err = otaDownload();
  if (err.isEmpty()) {
    beep(2600, 80);
    app.busyDetail = "fertig - Neustart";
    publishProgress(gOta.size, gOta.size);
    delay(1500);
    ESP.restart();
  }
  app.screen = app.returnScreen;
  otaFail(err);
  beep(500, 160);
  setModal(err, kColErr, millis(), 3000);
}

// ---- Kernal, Konfiguration, Firmware-Update ------------------------------
void drawKernalMenu() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("KERNAL");
  fontSmall();
  drawClipped(String("aktiv: ") + kernalLabel(app.currentKernal), kScrW / 2, kTitleY + kTitleH + 2,
              kScrW - 20, kColOk, top_center);
  const int count = static_cast<int>(app.kernalChoiceCount);
  if (count == 0) {
    fontText();
    drawClipped("keine Kernal-Liste", kScrW / 2, kListY + 40, kScrW - 20, kColErr, middle_center);
  } else {
    const int selected = std::max(0, std::min(app.kernalIndex, count - 1));
    const int start    = listWindowStart(selected, count);
    for (int row = 0; row < kListRows && start + row < count; ++row) {
      const int index = start + row;
      drawListRow(row, kernalLabel(app.kernalOptions[index]),
                  app.kernalOptions[index] == app.currentKernal ? "aktiv" : "", index == selected);
    }
    drawScrollbar(start, count);
  }
  drawHintBar("Kernal antippen", true, true);
}

void drawConfigMenu() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("CONFIG");
  fontSmall();
  drawClipped("auf dem c64u", kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20, kColInfo, top_center);
  drawListRow(0, "Speichern", "", gCfgMenuIndex == 0);
  drawListRow(1, "Laden", "", gCfgMenuIndex == 1);
  drawHintBar("Eintrag antippen", true, false);
}

void drawCfgAsk() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar(gCfgAsk == CfgAskKind::SaveWhere ? "SPEICHERN"
               : gCfgAsk == CfgAskKind::LoadWhere ? "LADEN" : "BACKUP");
  fontText();
  if (gCfgAsk == CfgAskKind::Backup) {
    drawClipped("aktuelle Config vorher sichern?", kScrW / 2, kListY + 10, kScrW - 20, kColWarn, middle_center);
    fontSmall();
    drawClipped("als aktuell-Datum.cfg", kScrW / 2, kListY + 30, kScrW - 20, kColLabel, middle_center);
  } else {
    drawClipped(gCfgAsk == CfgAskKind::SaveWhere ? "in /Flash/config speichern?" : "aus /Flash/config laden?",
                kScrW / 2, kListY + 10, kScrW - 20, kColWarn, middle_center);
  }
  drawListRow(2, "Ja", "", gCfgAskIndex == 0);
  drawListRow(3, gCfgAsk == CfgAskKind::Backup ? "Nein" : "Nein, Verzeichnis waehlen", "", gCfgAskIndex == 1);
  drawHintBar("Ja oder Nein antippen", true, false);
}

void drawCfgBrowse() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar(gCfgMode == CfgBrowse::Save ? "ZIEL WAEHLEN" : "CONFIG WAEHLEN");
  fontSmall();
  drawClipped(gCfgPath, kScrW / 2, kTitleY + kTitleH + 2, kScrW - 20, kColInfo, top_center);
  const int count = static_cast<int>(gCfgCount);
  if (count == 0) {
    fontText();
    drawClipped("(leer)", kScrW / 2, kListY + 40, kScrW - 20, kColLabel, middle_center);
  } else {
    const int selected = std::max(0, std::min(gCfgIndex, count - 1));
    const int start    = listWindowStart(selected, count);
    for (int row = 0; row < kListRows && start + row < count; ++row) {
      const CfgEntry& e = gCfgEntries[start + row];
      const char* tag = e.kind == CfgEntryKind::Dir ? "DIR" : e.kind == CfgEntryKind::File ? "CFG" : "";
      drawListRow(row, e.name, tag, start + row == selected);
    }
    drawScrollbar(start, count);
  }
  drawHintBar("Eintrag antippen", true, true);
}

void drawFwUpdate() {
  gDraw->fillRect(0, kTitleY, kScrW, kHintY - kTitleY, kColBg);
  drawTitleBar("FIRMWARE");
  fontText();
  drawClipped(String("installiert: v") + kFwVersion, kScrW / 2, kListY + 12, kScrW - 20, kColText, middle_center);

  String   line1;
  String   line2;
  uint16_t color = kColInfo;
  switch (gOta.state) {
    case OtaState::Idle:      line1 = "suche Update ..."; break;
    case OtaState::UpToDate:  line1 = "aktuell"; line2 = "keine neuere Version"; color = kColOk; break;
    case OtaState::Available:
      line1 = "v" + gOta.version + " verfuegbar";
      line2 = String(static_cast<unsigned>(gOta.size / 1024)) + " kB";
      color = kColWarn;
      break;
    case OtaState::Error:     line1 = "Fehler"; line2 = gOta.detail; color = kColErr; break;
  }
  fontBig();
  drawClipped(line1, kScrW / 2, kListY + 50, kScrW - 20, color, middle_center);
  fontText();
  drawClipped(line2, kScrW / 2, kListY + 82, kScrW - 20, kColLabel, middle_center);
  if (!otaSlotAvailable()) drawClipped("Update erst nach USB-Installation", kScrW / 2, kListY + 106, kScrW - 20, kColWarn, middle_center);
  drawHintBar(gOta.state == OtaState::Available ? "Antippen = installieren" : "Antippen = neu suchen", true, false);
}

// ---- Gesamtausgabe ------------------------------------------------------
void drawFullScreenFor(ScreenMode screen) {
  switch (screen) {
    case ScreenMode::Home:
      gDraw->fillRect(0, kTileY0 - 2, kScrW, kScrH - (kTileY0 - 2), kColBg);
      drawTiles();
      drawHintBar("Kachel antippen", false, false);
      app.home.dirty = true;
      break;
    case ScreenMode::CpuMenu:   drawCpuMenu();    break;
    case ScreenMode::KernalMenu: drawKernalMenu(); break;
    case ScreenMode::ConfigMenu: drawConfigMenu(); break;
    case ScreenMode::CfgAsk:    drawCfgAsk();     break;
    case ScreenMode::CfgBrowse: drawCfgBrowse();  break;
    case ScreenMode::FwUpdate:  drawFwUpdate();   break;
    case ScreenMode::Status:    drawStatusScreen();break;
    case ScreenMode::Settings:  drawSettings();   break;
    case ScreenMode::SdBrowser: drawSdBrowser();  break;
    case ScreenMode::CmdPick:   drawCmdPick();    break;
    case ScreenMode::RfidRun:
    case ScreenMode::RfidWrite:
    case ScreenMode::RfidDump:
    case ScreenMode::RfidRestore: drawRfidScreen(); break;
    case ScreenMode::RfidInfo:  drawRfidInfoScreen(); break;
    case ScreenMode::WifiMenu:  drawWifiMenu();   break;
    case ScreenMode::WifiScan:  drawWifiScan();   break;
    case ScreenMode::WifiSaved: drawWifiSaved();  break;
    case ScreenMode::WifiCard:  drawWifiCard();   break;
    case ScreenMode::WifiPortal:drawWifiPortal(); break;
    case ScreenMode::WifiDirect:drawWifiDirect(); break;
    case ScreenMode::Busy:      drawBusyScreen(); break;
  }
}

// Der Offscreen-Puffer behaelt seinen Inhalt zwischen zwei Bildern. Die
// Teilaktualisierungen (nur Statusleiste, nur Kacheln, nur Effektbereich)
// funktionieren damit genau wie beim direkten Zeichnen - am Ende wird das
// fertige Bild in einem Rutsch ins Display geschoben.
void pushFrame() {
  if (gUseCanvas) canvas.pushSprite(0, 0);
}

void render(uint32_t now) {
  const bool modalNow = modalVisible(now);

  // Ein pushSprite() kostet 150 kB ueber denselben SPI-Bus, an dem auch die
  // SD-Karte haengt. Das Bild wird deshalb nur geschoben, wenn in diesem
  // Durchlauf ueberhaupt etwas gezeichnet wurde - die Dirty-Logik bleibt
  // damit auch mit Offscreen-Puffer wirksam.
  bool drawn = false;

  // Blinkt der Akkubalken, muss die Leiste oefter neu gezeichnet werden.
  const uint32_t barIntervalMs = batteryLow() ? kBattBlinkMs : kStatusRefreshMs;
  if (app.barDirty || now - app.lastStatusDrawMs >= barIntervalMs) {
    drawStatusBar();
    drawn = true;
  }

  if (app.screen == ScreenMode::Home) {
    const HomeMode mode = currentHomeMode();
    const bool animated = (mode != HomeMode::Static);

    if (app.screenDirty) {
      gDraw->fillRect(0, kTileY0 - 2, kScrW, kScrH - (kTileY0 - 2), kColBg);
      drawTiles();
      drawHintBar("Kachel antippen", false, false);
      app.screenDirty = false;
      app.home.dirty  = true;
      drawn = true;
    }

    if (animated) {
      drawHomeVisual(now);
      if (modalNow) drawModalOverlay(now);
      drawn = true;
    } else if (app.home.dirty || modalNow != app.modalVisibleLast) {
      drawHomeVisual(now);
      if (modalNow) drawModalOverlay(now);
      app.home.dirty = false;
      drawn = true;
    }
  } else {
    if (app.screenDirty) {
      drawFullScreenFor(app.screen);
      app.screenDirty = false;
      drawn = true;
    }
    if (modalNow) {
      drawModalOverlay(now);
      drawn = true;
    } else if (app.modalVisibleLast) {
      app.screenDirty = true;      // Overlay wieder wegputzen
    }
  }
  app.modalVisibleLast = modalNow;
  if (drawn) pushFrame();
}

void setScreen(ScreenMode next, uint32_t now) {
  if (app.screen == next) return;
  // Sobald der Benutzer selbst navigiert, gilt die Leseseite nicht mehr als
  // automatisch geoeffnet.
  if (next != ScreenMode::RfidRun) app.autoRfidActive = false;
  app.screen      = next;
  gListStart      = 0;          // neue Liste faengt wieder oben an
  app.screenDirty = true;
  app.home.dirty  = true;
  app.barDirty    = true;
  if (next == ScreenMode::Home) resetHomeAnimation(now);
  gDraw->fillRect(0, kTitleY, kScrW, kScrH - kTitleY, kColBg);
}

// ===========================================================================
//  WLAN-Einrichtung: Aktionen des Untermenues
// ===========================================================================
void wifiConnectProfile(size_t index, uint32_t now) {
  if (index >= gWifiCount) return;
  gWifiTry              = index;
  app.lastWiFiAttemptMs = 0;
  setDirectMode(false, now, false);           // gezielt ins WLAN: Direktmodus endet
  if (app.portalActive) stopPortal(now);      // beendet und verbindet selbst
  else                  beginWiFi(now);
  setModal("VERBINDE...", kColInfo, now, 1800);
  setScreen(ScreenMode::WifiMenu, now);
}

// Der Suchlauf blockiert einige Sekunden. Damit der Core nicht eingefroren
// wirkt, wird der Hinweis vorher noch einmal ausgegeben.
void wifiStartScan(uint32_t now) {
  setModal("SUCHE NETZE", kColInfo, now, 8000);
  render(now);
  wifiRunScan();
  app.modalText = "";

  if (app.wifiScanCount == 0) {
    setModal("NICHTS GEFUNDEN", kColWarn, now, 1800);
    beep(500, 120);
    app.screenDirty = true;
    return;
  }
  beep(2400, 30);
  setScreen(ScreenMode::WifiScan, now);
}

void wifiChooseNetwork(int index, uint32_t now) {
  if (index < 0 || index >= static_cast<int>(app.wifiScanCount)) return;
  const WifiScanEntry entry = gWifiScan[index];

  // Bereits gespeichert? Dann reicht ein Verbindungsversuch.
  const int known = wifiProfileIndex(entry.ssid);
  if (known >= 0) {
    wifiConnectProfile(static_cast<size_t>(known), now);
    return;
  }

  // Offenes Netz braucht kein Passwort.
  if (entry.open) {
    wifiAddProfile(entry.ssid, "");
    app.lastWiFiAttemptMs = 0;
    setDirectMode(false, now, false);
    beginWiFi(now);
    setModal("GESPEICHERT", kColOk, now, 1600);
    setScreen(ScreenMode::WifiMenu, now);
    return;
  }

  app.wifiPendingSsid = entry.ssid;
  app.wifiHint = app.rfidReady ? "Karte auflegen..." : "kein RFID2 - Portal nutzen";
  setScreen(ScreenMode::WifiCard, now);
}

void wifiMenuSelect(uint32_t now) {
  const int index = std::max(0, std::min(app.wifiMenuIndex, static_cast<int>(kWifiMenuCount) - 1));
  beep(2200, 25);

  switch (index) {
    case kWifiDirect:
      // Umschalter: an zeigt gleich die Zugangsdaten fuer den c64u, aus
      // kehrt ins gespeicherte WLAN zurueck.
      if (!gDirectMode) {
        if (app.portalActive) stopPortal(now);
        setDirectMode(true, now);
        setModal("DIREKTMODUS AN", kColOk, now, 1600);
        setScreen(ScreenMode::WifiDirect, now);
      } else {
        setDirectMode(false, now);
        setModal("DIREKTMODUS AUS", kColWarn, now, 1800);
      }
      break;

    case kWifiDirectNet:
      // Zwischen den beiden ueblichen Bereichen wechseln. Ein anderer Bereich
      // laesst sich ueber direct_net in /wifi.txt setzen.
      setDirectNet(gDirectNet == kDirectNetDef ? String(kDirectNetAlt) : String(kDirectNetDef), now);
      setModal(String("NETZ ") + gDirectNet + ".x", kColInfo, now, 1800);
      break;

    case kWifiDirectNum: {
      // 0 (ohne Nummer), 1 ... 9, dann wieder 0
      const int num = directNumFromSsid(gDirectSsid);
      setDirectNum(num < 0 ? 1 : (num + 1) % 10, now);
      setModal(gDirectSsid, kColInfo, now, 1800);
      break;
    }

    case kWifiScanNow:
      wifiStartScan(now);
      break;

    case kWifiFromSd: {
      String error;
      const bool   wasDirect = gDirectMode;
      const size_t added     = loadWifiFromSd(&error);
      if (added > 0 || error.isEmpty()) {
        // Die Datei kann den Direktmodus ein- oder ausgeschaltet haben.
        if (wasDirect && !gDirectMode) { stopDirectAp(); WiFi.mode(WIFI_STA); WiFi.setAutoReconnect(true); }
        resetDirectState();
        app.lastWiFiAttemptMs = 0;
        gWifiTry = 0;
        beginWiFi(now);
        setModal(added > 0 ? String(static_cast<unsigned>(added)) + " NETZ(E) GELADEN"
                           : String("DIREKTMODUS GELADEN"), kColOk, now, 2000);
      } else {
        beep(500, 120);
        setModal(error.isEmpty() ? String("SD-FEHLER") : error, kColErr, now, 2400);
      }
      break;
    }

    case kWifiPortal:
      // Vor dem Portal einmal suchen, damit die Weboberflaeche eine Netzliste
      // anbieten kann.
      setModal("PORTAL STARTET", kColInfo, now, 8000);
      render(now);
      wifiRunScan();
      app.modalText = "";
      startPortal(now);
      setScreen(ScreenMode::WifiPortal, now);
      break;

    case kWifiConnectSaved:
      app.wifiSavedDelete = false;
      app.wifiSavedToCard = false;
      app.wifiSavedIndex  = 0;
      setScreen(ScreenMode::WifiSaved, now);
      break;

    case kWifiToCard:
      // Ein gespeichertes Netz (z.B. gerade ueber das Portal eingegeben) auf
      // eine NFC-Karte schreiben - damit laesst sich ein weiteres Geraet ohne
      // Tipperei einrichten.
      if (gWifiCount == 0) { setModal("NICHTS GESPEICHERT", kColWarn, now, 1600); break; }
      if (!app.rfidReady)  { setModal("KEIN RFID2", kColErr, now, 1800); break; }
      app.wifiSavedDelete = false;
      app.wifiSavedToCard = true;
      app.wifiSavedIndex  = 0;
      setScreen(ScreenMode::WifiSaved, now);
      break;

    case kWifiToSd: {
      // Alle gespeicherten Netze als /wifi.txt auf die SD-Karte schreiben -
      // das Gegenstueck zu "Von SD laden" und damit ein einfacher Weg, die
      // Zugangsdaten auf ein zweites Geraet zu bringen.
      if (gWifiCount == 0) { setModal("NICHTS GESPEICHERT", kColWarn, now, 1600); break; }
      String error;
      const size_t written = saveWifiToSd(&error);
      if (written > 0) {
        setModal(String(static_cast<unsigned>(written)) + " NETZ(E) AUF SD", kColOk, now, 2000);
      } else {
        beep(500, 120);
        setModal(error.isEmpty() ? String("SD-FEHLER") : error, kColErr, now, 2400);
      }
      break;
    }

    case kWifiDeleteOne:
      if (gWifiCount == 0) { setModal("NICHTS GESPEICHERT", kColWarn, now, 1600); break; }
      app.wifiSavedDelete = true;
      app.wifiSavedToCard = false;
      app.wifiSavedIndex  = 0;
      setScreen(ScreenMode::WifiSaved, now);
      break;

    case kWifiDeleteAll:
      wifiClearProfiles();
      WiFi.disconnect(false, true);
      setModal("ALLE GELOESCHT", kColWarn, now, 1800);
      break;
  }
  app.screenDirty = true;
}

void wifiSavedSelect(uint32_t now) {
  const int count = static_cast<int>(gWifiCount);
  if (count == 0) { setScreen(ScreenMode::WifiMenu, now); return; }

  const int index = std::max(0, std::min(app.wifiSavedIndex, count - 1));
  beep(2200, 25);

  if (app.wifiSavedDelete) {
    const String ssid = gWifiProfiles[index].ssid;
    wifiRemoveProfile(static_cast<size_t>(index));
    app.wifiSavedIndex = std::max(0, index - 1);
    setModal("GELOESCHT: " + ssid, kColWarn, now, 1400);
    if (gWifiCount == 0) setScreen(ScreenMode::WifiMenu, now);
    app.screenDirty = true;
    return;
  }

  if (app.wifiSavedToCard) {
    const WifiProfile& profile = gWifiProfiles[index];
    app.pendingCardText = wifiCardText(profile.ssid, profile.pass);
    app.pendingPath     = "";
    app.rfidHint        = profile.ssid;
    app.wifiSavedToCard = false;
    setScreen(ScreenMode::RfidWrite, now);
    return;
  }

  wifiConnectProfile(static_cast<size_t>(index), now);
}

// ===========================================================================
//  Aktionen der Einstellungen
// ===========================================================================
void activateSetting(uint32_t now) {
  // Der WLAN-Punkt ist eine Aktion, braucht aber keinen Kartenleser und wird
  // deshalb vorab behandelt.
  if (app.settingsIndex == kSetWifi) {
    beep(2200, 25);
    app.wifiMenuIndex   = 0;
    app.wifiSavedDelete = false;
    app.wifiSavedToCard = false;
    setScreen(ScreenMode::WifiMenu, now);
    return;
  }

  // Die uebrigen Aktionen am Listenanfang brauchen alle den Kartenleser.
  // Firmware-Update aus dem Internet: eigene Seite, sucht sofort.
  if (app.settingsIndex == kSetFwUpdate) {
    beep(2200, 25);
    gOtaNotice = false;
    gOta = OtaInfo();
    setScreen(ScreenMode::FwUpdate, now);
    render(now);
    otaCheck();
    app.screenDirty = true;
    return;
  }

  if (app.settingsIndex <= kSetLastAction) {
    if (!app.rfidReady) {
      setModal("KEIN RFID2", kColErr, now, 1800);
      return;
    }
    beep(2200, 25);
    switch (app.settingsIndex) {
      case kSetNfcWrite:
        app.pendingCardText = "";        // NFC-Write
        openSdBrowser(1, now);
        break;
      case kSetNfcInfo:
        app.infoCount = 0;               // NFC-Info
        app.infoPage  = 0;
        app.infoUid   = "";
        app.rfidHint  = "warte auf Karte";
        setScreen(ScreenMode::RfidInfo, now);
        break;
      case kSetNfcDump:
        app.rfidHint = "Karte auflegen zum Sichern";
        setScreen(ScreenMode::RfidDump, now);
        break;
      case kSetNfcRestore:
        app.pendingCardText = "";
        openSdBrowser(2, now);           // NFC-Restore: Dump waehlen
        break;
      case kSetNfcCmd:                   // NFC-Cmd: Befehl waehlen
        // Die CPU-Stufen kommen vom c64u - einmal nachladen, damit die Liste
        // die tatsaechlich moeglichen Werte anbietet.
        if (!app.cpuPathKnown) refreshCpuValue();
        if (!app.joyPathKnown) resolveJoyPath();
        // Kernal-ROMs und .cfg-Dateien vom c64u fuer die Kartenliste
        if (netReady()) { refreshKernalChoices(); cfgRefreshCardFiles(); }
        app.cmdIndex = 0;
        setScreen(ScreenMode::CmdPick, now);
        break;
      case kSetNfcRandom:
        // NFC-Zufall: Verzeichnis waehlen
        app.pendingCardText = "";
        openSdBrowser(3, now);
        break;
      default:
        break;
    }
    return;
  }

  switch (app.settingsIndex) {
    case kSetAutoNfc: {
      uint8_t next = static_cast<uint8_t>(app.settings.autoNfc) + 1;
      if (next > static_cast<uint8_t>(AutoNfcMode::Fast)) next = 0;
      app.settings.autoNfc = static_cast<AutoNfcMode>(next);
      break;
    }
    case kSetCardConfirm: app.settings.cardConfirmS = nextCardConfirm(app.settings.cardConfirmS); break;
    case kSetPowerOffTime: app.settings.powerOffConfirmDs = nextTimeStep(app.settings.powerOffConfirmDs); break;
    case kSetAnimations:
      app.settings.animationsEnabled = !app.settings.animationsEnabled;
      break;
    case kSetEffect: {
      uint8_t next = static_cast<uint8_t>(app.settings.effectMode) + 1;
      if (next > static_cast<uint8_t>(DisplayEffectMode::Raster)) next = 0;
      app.settings.effectMode = static_cast<DisplayEffectMode>(next);
      break;
    }
    case kSetFxDetail:
      app.settings.fxDetail = (app.settings.fxDetail == FxDetailMode::Half) ? FxDetailMode::Full
                                                                           : FxDetailMode::Half;
      break;
    case kSetAnimSpeed: {
      uint8_t next = static_cast<uint8_t>(app.settings.animationSpeed) + 1;
      if (next > static_cast<uint8_t>(AnimationSpeedMode::Fast)) next = 0;
      app.settings.animationSpeed = static_cast<AnimationSpeedMode>(next);
      break;
    }
    case kSetEffectTime: {
      uint8_t next = static_cast<uint8_t>(app.settings.effectDuration) + 1;
      if (next > static_cast<uint8_t>(EffectDurationMode::Long)) next = 0;
      app.settings.effectDuration = static_cast<EffectDurationMode>(next);
      break;
    }
    case kSetStaticTime: {
      uint8_t next = static_cast<uint8_t>(app.settings.staticDuration) + 1;
      if (next > static_cast<uint8_t>(StaticDurationMode::Long)) next = 0;
      app.settings.staticDuration = static_cast<StaticDurationMode>(next);
      break;
    }
    case kSetBrightness:
      app.settings.brightness = nextBrightnessValue(app.settings.brightness);
      applyBrightness();
      break;
    case kSetLed:
      app.settings.ledEnabled = !app.settings.ledEnabled;
      // Umschalten sofort sichtbar machen, ohne auf den Takt zu warten.
      app.ledNextMs  = 0;
      for (uint32_t& c : app.ledLastRgb) c = 0xFFFFFFFFu;
      break;
    case kSetLedBright:
      app.settings.ledBrightness = nextLedBrightness(app.settings.ledBrightness);
      app.ledNextMs  = 0;
      break;
    case kSetDiskAction: {
      uint8_t next = static_cast<uint8_t>(app.settings.diskAction) + 1;
      if (next > static_cast<uint8_t>(DiskActionMode::MountRun)) next = 0;
      app.settings.diskAction = static_cast<DiskActionMode>(next);
      break;
    }
    case kSetDiskDrive: {
      uint8_t next = static_cast<uint8_t>(app.settings.uploadDrive) + 1;
      if (next > static_cast<uint8_t>(UploadDriveMode::DriveB)) next = 0;
      app.settings.uploadDrive = static_cast<UploadDriveMode>(next);
      break;
    }
    case kSetJoystick:
      cycleJoystickValue(now);
      break;
    case kSetBeep:
      app.settings.beepEnabled = !app.settings.beepEnabled;
      break;
    case kSetAutoUpdate:
      app.settings.autoUpdate = !app.settings.autoUpdate;
      break;
    case kSetFactoryReset:
      loadDefaultSettings();
      applyBrightness();
      break;
  }
  saveSettings();
  resetHomeAnimation(now);
  beep(2200, 25);
  app.screenDirty = true;
}

// ===========================================================================
//  Kacheln ausloesen
// ===========================================================================
void openSdBrowser(uint8_t forCard, uint32_t now) {
  app.sdPickMode = forCard;
  if (!app.sdReady && !initSd()) {
    setModal("KEINE SD-KARTE", kColErr, now, 2000);
    return;
  }
  // Dumps liegen immer im eigenen Ordner - direkt dort starten
  if (forCard == 2) app.sdPath = kDumpDir;
  if (!readDirectory(app.sdPath)) {
    app.sdPath = "/";
    if (!readDirectory("/")) {
      setModal("SD NICHT LESBAR", kColErr, now, 2000);
      return;
    }
  }
  setScreen(ScreenMode::SdBrowser, now);
}

void activateTile(uint32_t now) {
  beep(1900, 18);        // Tastendruck sofort bestaetigen, das Ergebnis kommt danach
  switch (app.tileIndex) {
    case kTileReset:     performReset(now);      break;
    case kTileReboot:    performHardReset(now);  break;
    case kTileUltiMenu:  performMenuButton(now); break;
    case kTilePowerOff:
      if (wolTileWakes()) { wolAskOpenNow(now); break; }
      requestPowerOff(now);          // Kachel fragt immer nach
      app.screenDirty = true;
      break;

    case kTileCpu:
      clearPendingPowerOff();
      refreshCpuValue();
      app.cpuIndex = cpuIndexFromValue(app.currentCpuValue);
      setScreen(ScreenMode::CpuMenu, now);
      break;

    case kTileKernal:
      clearPendingPowerOff();
      if (!requireNetwork(now)) break;
      if (!refreshKernalChoices()) { setModal("KEINE KERNAL-LISTE", kColErr, now, 2000); break; }
      app.kernalIndex = std::max(0, kernalIndexFromName(app.currentKernal));
      setScreen(ScreenMode::KernalMenu, now);
      break;

    case kTileConfig:
      clearPendingPowerOff();
      if (!requireNetwork(now)) break;
      gCfgMenuIndex = 0;
      setScreen(ScreenMode::ConfigMenu, now);
      break;

    case kTileJoySwap:
      toggleJoystickSwap(now);
      break;

    case kTileRfidRun:
      clearPendingPowerOff();
      if (!app.rfidReady) { setModal("KEIN RFID2", kColErr, now, 1800); break; }
      app.rfidHint     = "warte auf Karte";
      // Von Hand geoeffnet: das Zurueck-Feld fuehrt zum Hauptbildschirm.
      app.autoRfidFrom = ScreenMode::Home;
      setScreen(ScreenMode::RfidRun, now);
      break;

    case kTileSdBrowse:
      clearPendingPowerOff();
      openSdBrowser(0, now);
      break;

    case kTileStatus:
      clearPendingPowerOff();
      refreshConnectionStatus(now, true);
      setScreen(ScreenMode::Status, now);
      break;

    case kTileSetup:
      clearPendingPowerOff();
      app.settingsIndex = 0;
      setScreen(ScreenMode::Settings, now);
      break;
  }
}

// ===========================================================================
//  SD-Browser Auswahl
// ===========================================================================
void sdBrowserSelect(uint32_t now) {
  const int count = sdBrowserCount();
  if (count == 0) return;

  const int index = std::max(0, std::min(app.sdIndex, count - 1));
  const int slot  = sdBrowserSlot(index);

  if (slot == -1) {
    const String up = parentPath(app.sdPath);
    readDirectory(up);
    gListStart      = 0;          // neues Verzeichnis faengt oben an
    app.screenDirty = true;
    return;
  }

  // Zufallskarte: das gerade geoeffnete Verzeichnis selbst nehmen
  if (slot == -2) {
    const String randomPath = randomCardPath(app.sdPath);
    if (pathToCardText(randomPath).length() > kMaxTextLen) {
      setModal("PFAD ZU LANG", kColErr, now, 2200);
      return;
    }
    app.pendingCardText = "";
    app.pendingPath     = randomPath;
    app.rfidHint        = "Karte auflegen";
    setScreen(ScreenMode::RfidWrite, now);
    return;
  }

  const DirEntryInfo& entry = app.sdEntries[slot];
  const String full = joinPath(app.sdPath, entry.name);

  if (entry.isDir) {
    readDirectory(full);
    gListStart      = 0;
    app.screenDirty = true;
    return;
  }

  if (app.sdPickMode == 2) {
    app.pendingDump = full;
    app.rfidHint    = "Karte auflegen zum Zurueckschreiben";
    setScreen(ScreenMode::RfidRestore, now);
    return;
  }

  if (app.sdPickMode == 1) {
    const String cardText = pathToCardText(full);
    if (cardText.length() > kMaxTextLen) {
      setModal("PFAD ZU LANG", kColErr, now, 2200);
      return;
    }
    app.pendingPath = full;
    app.rfidHint    = "Karte auflegen zum Schreiben";
    setScreen(ScreenMode::RfidWrite, now);
  } else {
    startFileOnC64(full, now);
  }
}

// ===========================================================================
//  RFID-Polling
// ===========================================================================
// ---------------------------------------------------------------------------
// Kartenbefehl ausfuehren
//
// PowerOff mit Bestaetigung laeuft ueber cardPowerOffPending: die Karte wird
// weggenommen und innerhalb des Zeitfensters erneut aufgelegt. Ein Druck auf
// B bestaetigt ebenfalls, ein Abbruch geschieht durch Abwarten.
// ---------------------------------------------------------------------------
void runCardCommand(const CardCommand& cmd, const String& uid, uint32_t now) {
  app.rfidHint    = cardCommandLabel(cmd);
  app.screenDirty = true;

  switch (cmd.cmd) {
    case CardCmd::Reset:
      beep(2600, 50);
      performReset(now);
      return;

    case CardCmd::Reboot:
      beep(2400, 50);
      performHardReset(now);
      return;

    case CardCmd::UltiMenu:
      beep(2200, 50);
      performMenuButton(now);
      return;

    case CardCmd::DeviceOff:
      // Eine Karte, die beim Einschalten noch aufliegt, wuerde das Geraet
      // sofort wieder abschalten - deshalb in den ersten Sekunden ignorieren.
      if (millis() < kDeviceOffBootGuardMs) {
        setModal("KARTE ABNEHMEN", kColWarn, now, 1500);
        return;
      }
      rfidRelease();
      shutdownDevice();
      return;

    case CardCmd::PowerOff: {
      const uint8_t sec = cardPowerOffSeconds(cmd);

      // Zweites Auflegen derselben Karte innerhalb des Fensters bestaetigt.
      if (app.cardPowerOffPending && uid == app.cardPowerOffUid &&
          static_cast<int32_t>(now - app.cardPowerOffUntilMs) < 0) {
        app.cardPowerOffPending = false;
        beep(1800, 60);
        performPowerOff(now);
        return;
      }

      if (sec == 0) {                       // "CMD:POWEROFF=0" - ohne Nachfrage
        beep(1800, 60);
        performPowerOff(now);
        return;
      }

      app.cardPowerOffPending = true;
      app.cardPowerOffUid     = uid;
      app.cardPowerOffUntilMs = now + sec * 1000u;
      beep(900, 60);
      app.rfidHint = "Karte nochmal auflegen";
      setModal("POWER OFF? KARTE NOCHMAL!", kColWarn, now, sec * 1000u);
      return;
    }

    case CardCmd::JoySwap:
      beep(2400, 40);
      if (cmd.hasArg && !cmd.arg.isEmpty()) applyJoystickValue(cmd.arg, now);
      else                                  toggleJoystickSwap(now);
      return;

    case CardCmd::Kernal: {
      // Liste frisch holen - der Kernal kann auch am c64u gewechselt worden sein.
      if (!requireNetwork(now)) return;
      if (!refreshKernalChoices()) {
        beep(500, 140);
        setModal("KEINE KERNAL-LISTE", kColErr, now, 2000);
        return;
      }
      const int index = kernalIndexFromName(cmd.arg);
      if (index < 0) {
        beep(500, 140);
        setModal("KERNAL FEHLT: " + kernalLabel(cmd.arg), kColErr, now, 2600);
        return;
      }
      beep(2400, 40);
      setKernal(index, now);
      return;
    }

    case CardCmd::Config: {
      // Ohne Pfad liegt die Datei in /Flash/config, ohne Endung ist .cfg gemeint.
      String path = cmd.arg;
      if (path.indexOf('.') < 0) path += ".cfg";
      if (!path.startsWith("/")) path = cfgJoin(kCfgDefaultDir, path);
      beep(2400, 40);
      cfgLoadNow(path, false, now);
      return;
    }

    case CardCmd::Direct: {
      // Wiederholt gelesene Karten (Karte bleibt liegen) duerfen nichts
      // umwerfen: "an mit Netz X" und "aus" sind deshalb ohne Wirkung, wenn
      // der Zustand schon stimmt. Nur die Karte ohne Argument schaltet um.
      String a = cmd.arg;
      a.trim();
      String upper = a;
      upper.toUpperCase();
      const bool wantOff = cmd.hasArg && upper == "OFF";
      const bool toggle  = !cmd.hasArg || a.isEmpty();
      if (!toggle && !wantOff && !directNetValid(a)) {
      beep(500, 140);
        setModal("KARTE UNGUELTIG", kColErr, now, 2000);
        return;
      }
      if (wantOff || (toggle && gDirectMode)) {
        if (!gDirectMode) { setModal("DIREKTMODUS IST AUS", kColInfo, now, 1600); return; }
      beep(2600, 50);
        setDirectMode(false, now);
        setModal("DIREKTMODUS AUS", kColWarn, now, 1800);
        return;
      }
      if (!toggle) {
        if (gDirectMode && gDirectNet == a) {
          setModal("DIREKTMODUS LAEUFT", kColOk, now, 1600);
          return;
        }
        setDirectNet(a, now);           // startet einen laufenden AP gleich neu
      }
      if (app.portalActive) stopPortal(now);
      beep(2600, 50);
      setDirectMode(true, now);
      setModal("DIREKT " + gDirectNet + ".x", kColOk, now, 2000);
      return;
    }

    case CardCmd::CpuSpeed: {
      if (!app.cpuPathKnown) refreshCpuValue();
      const int index = cpuIndexFromValue(cmd.arg);
      beep(2400, 40);
      setCpuSpeed(index, now);
      return;
    }

    default:
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      setModal("BEFEHL UNBEKANNT", kColErr, now, 2000);
      return;
  }
}

// Verarbeitet eine bereits ausgewaehlte Karte passend zum aktuellen Bildschirm.
void processCard(uint32_t now) {
  const CardKind kind = cardKind();
  if (kind == CardKind::None) {
    rfidRelease();
    app.rfidHint = "Kartentyp nicht unterstuetzt";
    app.screenDirty = true;
    beep(500, 120);
    ledFlash(ledRgb(255, 0, 0));
    return;
  }

  const String uid = cardUidString();

  if (app.screen == ScreenMode::RfidInfo) {
    // Einmal einlesen und stehen lassen. Sonst wuerde die Anzeige bei jedem
    // Poll neu aufgebaut und beim Wegnehmen der Karte mit halben Daten
    // ueberschrieben. Eine andere Karte loest natuerlich ein neues Einlesen aus.
    if (app.infoCount > 0 && uid == app.infoUid) {
      rfidRelease();
      return;
    }
    collectCardInfo(kind);
    app.infoUid = uid;
    rfidRelease();
    beep(2400, 40);
    app.screenDirty = true;
    return;
  }

  if (app.screen == ScreenMode::RfidDump) {
    String error, file;
    const bool ok = dumpCardToSd(kind, &file, &error);
    rfidRelease();
    beep(ok ? 2800 : 500, ok ? 60 : 160);
    ledFlash(ok ? ledRgb(0, 255, 80) : ledRgb(255, 0, 0));
    app.rfidHint    = ok ? ("gesichert: " + baseName(file)) : error;
    app.screenDirty = true;
    setModal(ok ? "AUF SD GESICHERT" : "SICHERN FEHLGESCHLAGEN",
             ok ? kColOk : kColErr, now, 2200);
    return;
  }

  if (app.screen == ScreenMode::RfidRestore) {
    String error;
    const bool ok = restoreDumpToCard(kind, app.pendingDump, &error);
    rfidRelease();
    beep(ok ? 2800 : 500, ok ? 60 : 160);
    ledFlash(ok ? ledRgb(0, 255, 80) : ledRgb(255, 0, 0));
    app.rfidHint    = ok ? (String(cardKindLabel(kind)) + "  " + uid) : error;
    app.screenDirty = true;
    setModal(ok ? "KARTE BESCHRIEBEN" : "SCHREIBFEHLER",
             ok ? kColOk : kColErr, now, 2200);
    return;
  }

  if (app.screen == ScreenMode::RfidWrite) {
    String error;
    // Befehlskarten bringen ihren Text fertig mit, sonst wird der Dateipfad
    // in das Kartenformat uebersetzt.
    const String text = app.pendingCardText.isEmpty() ? pathToCardText(app.pendingPath)
                                                      : app.pendingCardText;
    const bool ok = writeCardText(kind, text, &error);
    rfidRelease();
    beep(ok ? 2800 : 500, ok ? 60 : 160);
    ledFlash(ok ? ledRgb(0, 255, 80) : ledRgb(255, 0, 0));
    app.rfidHint = ok ? (String(cardKindLabel(kind)) + "  " + uid) : error;
    app.screenDirty = true;
    if (ok) setModal("KARTE OK", kColOk, now, 1800);
    else    setModal("SCHREIBFEHLER", kColErr, now, 2200);
    return;
  }

  // ---- Lesen und starten ----
  const CardContent content = readCardContent(kind);
  rfidRelease();

  if (!content.ok) {
    beep(500, 140);
    ledFlash(ledRgb(255, 0, 0));
    app.rfidHint = content.error;
    app.wifiHint = content.error;
    app.screenDirty = true;
    setModal("KARTE LEER?", kColWarn, now, 2000);
    return;
  }

  // ---- WLAN-Passwortkarte auf der Einrichtungsseite ----
  if (app.screen == ScreenMode::WifiCard) {
    String ssid = app.wifiPendingSsid;
    String pass = trimCopy(content.text);
    // Karten im WLAN-Schema bringen die SSID selbst mit. Alles andere gilt
    // als reines Passwort fuer das vorher gewaehlte Netz.
    parseWifiText(content.text, &ssid, &pass);

    if (ssid.isEmpty()) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.wifiHint = "Karte ohne SSID";
      app.screenDirty = true;
      setModal("KEIN NETZ", kColErr, now, 2000);
      return;
    }
    // Programm- oder Befehlskarten sind hier mit Sicherheit ein Versehen.
    CardCommand strayCommand;
    if (!textLooksLikeWifi(content.text) &&
        (pass.startsWith("/") || parseCardCommand(content.text, &strayCommand))) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.wifiHint = "das ist keine WLAN-Karte";
      app.screenDirty = true;
      setModal("FALSCHE KARTE", kColErr, now, 2200);
      return;
    }
    if (!wifiAddProfile(ssid, pass)) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.wifiHint = "SSID oder Passwort zu lang";
      app.screenDirty = true;
      setModal("KARTE UNGUELTIG", kColErr, now, 2200);
      return;
    }

    beep(2800, 60);
    app.wifiPendingSsid   = "";
    app.wifiHint          = ssid;
    app.lastWiFiAttemptMs = 0;
    gWifiTry              = 0;
    setDirectMode(false, now, false);     // neues Netz gewaehlt: Direktmodus endet
    beginWiFi(now);
    setModal("WLAN GESPEICHERT", kColOk, now, 2000);
    setScreen(ScreenMode::WifiMenu, now);
    return;
  }

  // ---- WLAN-Karte ausserhalb der Einrichtung ----
  //
  // Die Karte ist kein Dateipfad. Statt nur darauf hinzuweisen, wird das Netz
  // gleich uebernommen und eine Verbindung aufgebaut: Karte auflegen genuegt,
  // der Umweg ueber Setup > WLAN entfaellt.
  if (textLooksLikeWifi(content.text)) {
    String ssid;
    String pass;
    if (!parseWifiText(content.text, &ssid, &pass) || ssid.isEmpty()) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.rfidHint = "WLAN-Karte ohne SSID";
      app.screenDirty = true;
      setModal("KEIN NETZ", kColErr, now, 2200);
      return;
    }

    // Karte mit dem eigenen Direktnetz: dieses Geraet ist selbst der
    // Accesspoint, da gibt es nichts zu verbinden.
    if (gDirectMode && ssid == gDirectSsid) {
      beep(2400, 40);
      app.rfidHint = ssid;
      setModal("DIREKTMODUS LAEUFT", kColOk, now, 1800);
      return;
    }

    // Laeuft die Verbindung bereits, ist nichts zu tun. Das faengt auch den
    // Fall ab, dass die Karte liegen bleibt und die Hintergrundabfrage sie
    // immer wieder erkennt.
    if (WiFi.status() == WL_CONNECTED && staSsid() == ssid) {
      beep(2400, 40);
      app.rfidHint = ssid;
      app.screenDirty = true;
      setModal("SCHON VERBUNDEN", kColOk, now, 1800);
      return;
    }

    if (!wifiAddProfile(ssid, pass)) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.rfidHint = "SSID oder Passwort zu lang";
      app.screenDirty = true;
      setModal("KARTE UNGUELTIG", kColErr, now, 2200);
      return;
    }

    // wifiAddProfile sortiert das Netz nach vorne; von dort aus wird gezielt
    // dieses eine Netz versucht und nicht die ganze Liste durchgegangen.
    const int index = wifiProfileIndex(ssid);
    gWifiTry              = index >= 0 ? static_cast<size_t>(index) : 0;
    app.lastWiFiAttemptMs = 0;
    beep(2600, 50);

    app.rfidHint    = ssid;
    app.screenDirty = true;
    setModal("VERBINDE...", kColInfo, now, kWifiCardConnectMs + 1500);
    render(now);

    setDirectMode(false, now, false);         // WLAN-Karte: Direktmodus endet
    if (app.portalActive) stopPortal(now);    // beendet den AP und verbindet selbst
    else                  beginWiFi(now);

    // Kurz auf das Ergebnis warten, damit die Rueckmeldung etwas taugt. Laenger
    // als kWifiCardConnectMs wird nicht gewartet - der Rest laeuft ueber die
    // regelmaessigen Versuche in serviceWiFi weiter.
    const uint32_t deadline = millis() + kWifiCardConnectMs;
    while (millis() < deadline && WiFi.status() != WL_CONNECTED) delay(100);

    const bool connected = WiFi.status() == WL_CONNECTED;
    app.modalText = "";
    beep(connected ? 2800 : 500, connected ? 60 : 140);
    app.rfidHint = connected ? (ssid + "  " + WiFi.localIP().toString())
                             : (ssid + " nicht erreichbar");
    app.screenDirty = true;
    setModal(connected ? "WLAN AKTIV" : "NETZ NICHT DA",
             connected ? kColOk : kColWarn, millis(), 2400);
    return;
  }

  Serial.printf("Karte gelesen (%s): '%s'\n",
                content.isNdef ? "NDEF-Text" : "Altformat", content.text.c_str());

  // ---- Befehlskarte? Dann ist weder SD noch Datei noetig ----
  CardCommand command;
  if (parseCardCommand(content.text, &command)) {
    runCardCommand(command, uid, now);
    return;
  }
  {
    // Karte traegt zwar das Praefix, aber kein bekanntes Schluesselwort -
    // dann ist es sicher kein Dateipfad.
    String head = content.text.substring(0, 4);
    head.toUpperCase();
    if (head == kCardCmdPrefix) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.rfidHint = content.text;
      setModal("BEFEHL UNBEKANNT", kColErr, now, 2200);
      return;
    }
  }
  if (app.cardPowerOffPending) app.cardPowerOffPending = false;   // andere Karte bricht ab

  String path = cardTextToPath(content.text);

  // "?" als Dateiname oder ein Verzeichnis: zufaellige Datei daraus starten
  if (pathIsRandom(path) || pathIsDirectory(path)) {
    const String picked = resolveRandomFile(path);
    if (picked.isEmpty()) {
      beep(500, 140);
      ledFlash(ledRgb(255, 0, 0));
      app.rfidHint = "Verzeichnis leer: " + path;
      app.screenDirty = true;
      setModal("NICHTS GEFUNDEN", kColWarn, now, 2200);
      return;
    }
    path = picked;
  }

  app.lastCardPath = path;
  app.rfidHint     = path;
  app.screenDirty  = true;
  beep(2600, 50);
  ledFlash(ledRgb(0, 255, 80));
  startFileOnC64(path, millis());
}

// ---------------------------------------------------------------------------
// RFID-Ablauf
//
// Zwei Betriebsarten:
//
//   1. Auf den RFID-Seiten wird alle 250 ms voll abgefragt - dort wartet der
//      Benutzer ohnehin auf die Karte.
//   2. Auf dem Hauptbildschirm laeuft je nach Einstellung "Auto-NFC" eine
//      schnelle Probe im Hintergrund. Wird dabei eine Karte erkannt, wechselt
//      die Anzeige selbsttaetig in den Lesemodus und das hinterlegte Programm
//      startet - die Kachel RFID muss man dafuer nicht mehr anwaehlen.
//
// Die Probe kostet dank des verkuerzten Zeitfensters (siehe cardPresentQuick)
// nur wenige Millisekunden. Bei 0,7 s Abstand liegt die Grundlast damit unter
// einem Prozent, ein Ruckeln der Effekte ist nicht sichtbar.
// ---------------------------------------------------------------------------
bool onRfidScreen() {
  return app.screen == ScreenMode::RfidRun   || app.screen == ScreenMode::RfidWrite ||
         app.screen == ScreenMode::RfidInfo  || app.screen == ScreenMode::RfidDump  ||
         app.screen == ScreenMode::RfidRestore || app.screen == ScreenMode::WifiCard;
}

// Seiten, auf denen die Hintergrundabfrage laufen darf.
//
// Frueher war das nur der Hauptbildschirm - im SD-Browser wurde eine
// aufgelegte Karte schlicht nicht bemerkt. Erlaubt sind jetzt alle Seiten, auf
// denen man nur schaut oder blaettert. Ausgenommen bleiben die Seiten, auf
// denen gerade MIT Karten gearbeitet wird: dort waere ein Programmstart genau
// das Gegenteil dessen, was der Benutzer gerade tut.
bool autoNfcScreen() {
  switch (app.screen) {
    case ScreenMode::Home:
    case ScreenMode::Status:
    case ScreenMode::CpuMenu:
      return true;
    case ScreenMode::SdBrowser:
      // Nur beim normalen Blaettern. Wird gerade eine Datei fuer eine Karte
      // ausgesucht (NFC-Write) oder ein Dump zum Zurueckschreiben gewaehlt,
      // darf eine aufgelegte Karte nichts starten.
      return app.sdPickMode == 0;
    default:
      return false;
  }
}

void serviceRfid(uint32_t now) {
  if (!app.rfidReady) return;

  // ---- 1. Regulaere Abfrage auf den RFID-Seiten ----
  if (onRfidScreen()) {
    if (now - app.lastRfidPollMs < kRfidPollMs) return;
    app.lastRfidPollMs = now;
    if (!cardPresent()) return;
    processCard(now);
    rfidHoldCard();
    return;
  }

  // ---- 2. Hintergrundabfrage ----
  if (app.settings.autoNfc == AutoNfcMode::Off) return;
  if (!autoNfcScreen()) return;
  if (now - app.lastRfidPollMs < autoNfcIntervalMs(app.settings.autoNfc)) return;
  app.lastRfidPollMs = now;

  if (!cardPresentQuick()) return;

  // Karte liegt auf: in den Lesemodus wechseln, Bild sofort zeigen und
  // dieselbe Verarbeitung anstossen wie auf der RFID-Seite.
  beep(2200, 30);
  app.rfidHint        = "Karte erkannt";
  app.autoRfidActive    = true;
  app.autoRfidFrom      = app.screen;
  app.autoRfidSdPath    = app.sdPath;
  app.autoRfidSdIndex   = app.sdIndex;
  app.autoRfidListStart = gListStart;
  setScreen(ScreenMode::RfidRun, now);
  render(millis());
  processCard(millis());
  rfidHoldCard();

  // Danach bleibt die Leseseite noch eine Weile stehen, damit gleich die
  // naechste Karte aufgelegt werden kann.
  app.autoRfidUntilMs = millis() + kAutoRfidHoldMs;
}

// ===========================================================================
//  Listen: Zaehlung, Auswahl, Bewegung
//
//  Die drei Helfer buendeln, was jede Listenseite gemeinsam hat. Sie stehen
//  vor moveSelection(), weil sie dort gebraucht werden.
// ===========================================================================

// Seiten mit einer scrollbaren Liste. Nur dort sind Wischen und Scrollleiste
// sinnvoll.
bool listScreen(ScreenMode screen) {
  switch (screen) {
    case ScreenMode::CpuMenu:
    case ScreenMode::KernalMenu:
    case ScreenMode::ConfigMenu:
    case ScreenMode::CfgBrowse:
    case ScreenMode::Settings:
    case ScreenMode::SdBrowser:
    case ScreenMode::CmdPick:
    case ScreenMode::WifiMenu:
    case ScreenMode::WifiScan:
    case ScreenMode::WifiSaved:
      return true;
    default:
      return false;
  }
}

// Anzahl der Eintraege der Liste auf dem aktuellen Bildschirm
int listCount() {
  switch (app.screen) {
    case ScreenMode::CpuMenu:   return static_cast<int>(app.cpuChoiceCount);
    case ScreenMode::KernalMenu: return static_cast<int>(app.kernalChoiceCount);
    case ScreenMode::ConfigMenu: return 2;
    case ScreenMode::CfgBrowse: return static_cast<int>(gCfgCount);
    case ScreenMode::Settings:  return static_cast<int>(kSettingsCount);
    case ScreenMode::SdBrowser: return sdBrowserCount();
    case ScreenMode::CmdPick:   return static_cast<int>(cmdListCount());
    case ScreenMode::WifiMenu:  return static_cast<int>(kWifiMenuCount);
    case ScreenMode::WifiScan:  return static_cast<int>(app.wifiScanCount);
    case ScreenMode::WifiSaved: return static_cast<int>(gWifiCount);
    default:                    return 0;
  }
}

// Zeiger auf den Auswahlindex der Liste des aktuellen Bildschirms
int* listIndex() {
  switch (app.screen) {
    case ScreenMode::CpuMenu:   return &app.cpuIndex;
    case ScreenMode::KernalMenu: return &app.kernalIndex;
    case ScreenMode::ConfigMenu: return &gCfgMenuIndex;
    case ScreenMode::CfgBrowse: return &gCfgIndex;
    case ScreenMode::Settings:  return &app.settingsIndex;
    case ScreenMode::SdBrowser: return &app.sdIndex;
    case ScreenMode::CmdPick:   return &app.cmdIndex;
    case ScreenMode::WifiMenu:  return &app.wifiMenuIndex;
    case ScreenMode::WifiScan:  return &app.wifiScanIndex;
    case ScreenMode::WifiSaved: return &app.wifiSavedIndex;
    default:                    return nullptr;
  }
}

// Auswahl um `delta` Eintraege bewegen. Wird von den Blaetterfeldern der
// Fussleiste benutzt; die Ansicht zieht dabei ausdruecklich nach.
void moveSelection(int delta) {
  if (app.screen == ScreenMode::RfidInfo) {
    if (app.infoCount > 0) {
      app.infoPage    = app.infoPage ? 0 : 1;   // zwischen den Seiten wechseln
      app.screenDirty = true;
    }
    return;
  }

  const int count  = listCount();
  int*      target = listIndex();
  if (count <= 0 || target == nullptr) return;

  *target = ((*target + delta) % count + count) % count;
  listEnsureVisible(*target, count);
  app.screenDirty = true;
}

void handleSelect(uint32_t now) {
  switch (app.screen) {
    case ScreenMode::Home:      activateTile(now);          break;
    case ScreenMode::CpuMenu:   setCpuSpeed(app.cpuIndex, now); app.screenDirty = true; break;
    case ScreenMode::KernalMenu: setKernal(app.kernalIndex, now); app.screenDirty = true; break;
    case ScreenMode::ConfigMenu: cfgMenuSelect(now);   app.screenDirty = true; break;
    case ScreenMode::CfgAsk:    cfgAskSelect(now);     app.screenDirty = true; break;
    case ScreenMode::CfgBrowse: cfgBrowseSelect(now);  app.screenDirty = true; break;
    case ScreenMode::FwUpdate:
      if (gOta.state == OtaState::Available) {
        otaInstall(now);
      } else {
        gOta = OtaInfo();
        app.screenDirty = true;
        render(now);
        otaCheck();
      }
      app.screenDirty = true;
      break;
    case ScreenMode::Settings:  activateSetting(now);       break;
    case ScreenMode::SdBrowser: sdBrowserSelect(now);       break;
    case ScreenMode::Status:    runConnectionTest(now); app.screenDirty = true; break;
    case ScreenMode::CmdPick: {
      const int count = static_cast<int>(cmdListCount());
      if (count <= 0) break;
      const int index = std::max(0, std::min(app.cmdIndex, count - 1));
      const CardCommand c = cmdListAt(static_cast<size_t>(index));
      app.pendingCardText = cardCommandText(c);
      app.pendingPath     = "";
      app.rfidHint        = "Karte auflegen";
      setScreen(ScreenMode::RfidWrite, now);
      break;
    }
    case ScreenMode::RfidRun:
      // Laeuft eine PowerOff-Rueckfrage von der Karte, bestaetigt B sie.
      if (app.cardPowerOffPending &&
          static_cast<int32_t>(now - app.cardPowerOffUntilMs) < 0) {
        app.cardPowerOffPending = false;
        beep(1800, 60);
        performPowerOff(now);
        break;
      }
      setScreen(ScreenMode::Home, now);
      break;
    case ScreenMode::RfidWrite:
    case ScreenMode::RfidDump:
    case ScreenMode::RfidRestore:
    case ScreenMode::RfidInfo:  setScreen(ScreenMode::Home, now); break;

    case ScreenMode::WifiMenu:
      wifiMenuSelect(now);
      break;
    case ScreenMode::WifiScan:
      if (app.wifiScanCount == 0) setScreen(ScreenMode::WifiMenu, now);
      else                        wifiChooseNetwork(app.wifiScanIndex, now);
      break;
    case ScreenMode::WifiSaved:
      wifiSavedSelect(now);
      break;
    case ScreenMode::WifiCard:
      app.wifiPendingSsid = "";
      setScreen(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiPortal:
      stopPortal(now);
      setScreen(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiDirect:
      setScreen(ScreenMode::WifiMenu, now);
      break;

    case ScreenMode::Busy:      break;
  }
}

// Zurueck an den Ort, von dem aus die Hintergrundabfrage die Leseseite
// geoeffnet hat.
//
// Zwei Dinge muessen dabei von Hand wiederhergestellt werden:
//   * setScreen() setzt gListStart auf 0 - die Blaetterposition waere sonst
//     nach jeder Karte weg.
//   * Eine Verzeichnis- oder Zufallskarte laesst resolveRandomFile() ein
//     anderes Verzeichnis einlesen. app.sdPath und die Dateiliste zeigen dann
//     woanders hin, und der Benutzer kaeme in einem fremden Ordner heraus.
void restoreAutoRfidScreen(uint32_t now) {
  const ScreenMode back = app.autoRfidFrom;
  setScreen(back, now);

  if (back == ScreenMode::SdBrowser) {
    if (!app.autoRfidSdPath.isEmpty() && app.sdPath != app.autoRfidSdPath) {
      readDirectory(app.autoRfidSdPath);
    }
    app.sdIndex = app.autoRfidSdIndex;
  }
  gListStart = app.autoRfidListStart;
}

void handleBack(uint32_t now) {
  clearPendingPowerOff();
  switch (app.screen) {
    case ScreenMode::Home:
      break;
    case ScreenMode::CfgAsk:
    case ScreenMode::CfgBrowse:
      setScreen(ScreenMode::ConfigMenu, now);
      break;
    case ScreenMode::FwUpdate:
      setScreen(ScreenMode::Settings, now);
      break;
    case ScreenMode::SdBrowser:
      if (app.sdPath != "/") {
        readDirectory(parentPath(app.sdPath));
        gListStart      = 0;
        app.screenDirty = true;
      } else {
        setScreen(ScreenMode::Home, now);
      }
      break;
    case ScreenMode::CmdPick:
    case ScreenMode::WifiMenu:
      setScreen(ScreenMode::Settings, now);
      break;
    case ScreenMode::WifiScan:
    case ScreenMode::WifiSaved:
    case ScreenMode::WifiCard:
      app.wifiPendingSsid = "";
      app.wifiSavedToCard = false;
      setScreen(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiPortal:
      stopPortal(now);
      setScreen(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiDirect:
      setScreen(ScreenMode::WifiMenu, now);     // Direktmodus laeuft weiter
      break;
    case ScreenMode::RfidRun:
      // Wurde die Leseseite von der Hintergrundabfrage geoeffnet, fuehrt
      // Zurueck an denselben Ort wie das Ablaufen der Anzeigezeit.
      restoreAutoRfidScreen(now);
      break;
    default:
      setScreen(ScreenMode::Home, now);
      break;
  }
}

// ===========================================================================
//  Touch-Bedienung
//
//  Der CoreS3 hat keine Tasten A/B/C mehr, nur POWER und RESET an der Seite.
//  Bedient wird deshalb ausschliesslich ueber den kapazitiven Touchscreen:
//
//    * Kachel oder Listenzeile antippen  -> auswaehlen bzw. ausfuehren
//    * senkrecht wischen                 -> Liste folgt dem Finger 1:1
//    * Scrollleiste rechts ziehen        -> schnell durch lange Listen
//    * Zurueck-Feld unten links          -> eine Ebene zurueck
//    * Blaetterfelder unten rechts       -> eine Zeile hoch bzw. runter
//    * langes Tippen im SD-Browser       -> ein Verzeichnis zurueck
//
//  Ein Tipper zaehlt nur, wenn der Finger zwischen Aufsetzen und Abheben
//  nicht weiter als kTapSlopPx gewandert ist - sonst war es ein Schieben.
// ===========================================================================

// Bildschirmzeile (0..kListRows-1) unter dem Finger, sonst -1
int listRowFromTouch(int y) {
  if (y < kListY || y >= kListY + kListRows * kRowH) return -1;
  return (y - kListY) / kRowH;
}

// Kachel unter dem Finger, sonst -1
int tileFromTouch(int x, int y) {
  for (int i = 0; i < kTileCount; ++i) {
    int tx = 0, ty = 0;
    tileRect(i, &tx, &ty);
    if (x >= tx && x < tx + kTileW && y >= ty && y < ty + kTileH) return i;
  }
  return -1;
}

// Tipper auf eine Listenzeile: erst die Auswahl setzen, dann ausfuehren.
// Anders als beim M5Dial genuegt ein einziger Tipper - auf einem Touchscreen
// ist das die erwartete Reaktion.
void tapListRow(int row, uint32_t now) {
  const int count = listCount();
  int* target = listIndex();
  if (count <= 0 || target == nullptr) return;

  const int selected = std::max(0, std::min(*target, count - 1));
  const int start    = listWindowStart(selected, count);
  const int index    = start + row;
  if (index >= count) return;

  *target = index;
  beep(2000, 20);
  handleSelect(now);
}

void handleTap(int x, int y, bool longTap, uint32_t now) {
  // ---- Fussleiste ---------------------------------------------------------
  if (y >= kHintY) {
    if (hitBack(x, y) && app.screen != ScreenMode::Home && app.screen != ScreenMode::Busy) {
      beep(1800, 20);
      handleBack(now);
      return;
    }
    if (listScreen(app.screen)) {
      if (hitPageUp(x, y))   { beep(1800, 20); moveSelection(-1); return; }
      if (hitPageDown(x, y)) { beep(1800, 20); moveSelection(+1); return; }
    }
    // Alles andere in der Leiste faellt durch in die Auswertung der Seite.
  }

  switch (app.screen) {
    case ScreenMode::Home: {
      // Rueckfrage "c64u wecken?": nur NEIN und JA zaehlen.
      if (gWolAskOpen) {
        wolAskTouch(x, y, now);
        return;
      }
      const int tile = tileFromTouch(x, y);
      if (tile < 0) {
        // Tipper neben die Kacheln bricht eine laufende PowerOff-Abfrage ab.
        // Nicht selbst zeichnen: der Offscreen-Puffer wird nur geschoben, wenn
        // render() in diesem Durchlauf etwas gezeichnet hat. Das Dirty-Flag
        // sorgt dafuer, dass die Kachel sofort im naechsten Bild sauber ist.
        if (app.pendingPowerOff) {
          clearPendingPowerOff();
          app.screenDirty = true;
        }
        return;
      }
      // Die POWER-Kachel wird durch einen zweiten Tipper bestaetigt. Ein
      // Tipper auf eine ANDERE Kachel bricht die Abfrage ab.
      if (app.tileIndex != tile) clearPendingPowerOff();
      app.tileIndex   = tile;
      app.screenDirty = true;      // Auswahl umranden, bevor die Aktion laeuft
      activateTile(now);
      break;
    }

    case ScreenMode::CpuMenu:
    case ScreenMode::KernalMenu:
    case ScreenMode::ConfigMenu:
    case ScreenMode::CfgBrowse:
    case ScreenMode::Settings:
    case ScreenMode::CmdPick:
    case ScreenMode::WifiMenu:
    case ScreenMode::WifiScan:
    case ScreenMode::WifiSaved: {
      const int row = listRowFromTouch(y);
      if (row >= 0) tapListRow(row, now);
      break;
    }

    case ScreenMode::CfgAsk: {
      // Zeile 2 = Ja, Zeile 3 = Nein
      const int row = listRowFromTouch(y);
      if (row != 2 && row != 3) break;
      gCfgAskIndex = row - 2;
      beep(2000, 20);
      handleSelect(now);
      break;
    }

    case ScreenMode::FwUpdate:
      beep(2000, 20);
      handleSelect(now);
      break;

    case ScreenMode::SdBrowser: {
      // Langes Tippen ersetzt hier das frueher lange "A" der Core-Fassung:
      // es fuehrt ein Verzeichnis nach oben.
      if (longTap) { beep(1800, 20); handleBack(now); break; }
      const int row = listRowFromTouch(y);
      if (row >= 0) tapListRow(row, now);
      break;
    }

    case ScreenMode::Status:
      // Ein Tipper auf die Flaeche loest einen Verbindungstest aus.
      beep(2000, 20);
      handleSelect(now);
      break;

    case ScreenMode::RfidInfo:
      // Antippen blaettert zwischen den beiden Infoseiten hin und her.
      if (app.infoCount > 0) { beep(1800, 20); moveSelection(+1); }
      break;

    case ScreenMode::RfidRun:
      // Laeuft eine PowerOff-Rueckfrage von der Karte, bestaetigt ein Tipper
      // sie.
      beep(2000, 20);
      handleSelect(now);
      break;

    case ScreenMode::RfidWrite:
    case ScreenMode::RfidDump:
    case ScreenMode::RfidRestore:
    case ScreenMode::WifiCard:
      beep(2000, 20);
      handleSelect(now);
      break;

    case ScreenMode::WifiPortal:
      // Kein Abbruch per Tipper: ein versehentlicher Kontakt haette sonst den
      // Accesspoint mitten in der Eingabe beendet. Beendet wird nur ueber das
      // Zurueck-Feld. Der Kontakt haelt aber die Leerlaufuhr an.
      app.portalTouchedMs = now;
      break;

    case ScreenMode::WifiDirect:
      // Tippen fuehrt nur zurueck ins WLAN-Menue. Ausgeschaltet wird dort
      // ueber "Direktmodus" - ein versehentlicher Kontakt soll den c64u
      // nicht aus dem Netz werfen.
      beep(2000, 20);
      handleBack(now);
      break;

    case ScreenMode::Busy:
      break;
  }
}

void handleTouch(uint32_t now) {
  static bool     down       = false;
  static int      startX     = 0;
  static int      startY     = 0;
  static int      startList  = 0;   // Fensteranfang beim Aufsetzen
  static uint32_t startMs    = 0;
  // Bildschirm beim Aufsetzen. Wechselt er, waehrend der Finger liegt (die
  // Hintergrundabfrage oeffnet die Leseseite, ein Upload endet), darf das
  // Abheben nicht als Tipper auf der neuen Seite ankommen.
  static ScreenMode startScreen = ScreenMode::Home;
  static bool     dragging   = false;   // Liste wird gerade geschoben
  static bool     scrollDrag = false;   // Griff der Scrollleiste wird gezogen

  if (app.screen == ScreenMode::Busy) { down = false; return; }

  const auto& touch = M5.Touch.getDetail();
  const bool  pressed = touch.isPressed();
  const int   x = touch.x;
  const int   y = touch.y;

  // ---- Finger aufgesetzt --------------------------------------------------
  if (pressed && !down) {
    down       = true;
    dragging   = false;
    scrollDrag = false;
    startX     = x;
    startY     = y;
    startList  = gListStart;
    startMs    = now;
    startScreen = app.screen;
    app.lastInteractionMs = now;
    // Greift der Benutzer selbst ein, faellt die automatisch geoeffnete
    // Leseseite nicht mehr von allein zum Hauptbildschirm zurueck.
    app.autoRfidActive = false;

    // Aufsetzen auf der Scrollleiste springt sofort an die Stelle und geht
    // danach ins Ziehen ueber.
    if (listScreen(app.screen) && hitScrollbar(x, y)) {
      const int count = listCount();
      if (count > kListRows) {
        scrollDrag = true;
        scrollbarSeek(y, count);
        beep(1600, 10);
        app.screenDirty = true;
      }
    }
    return;
  }

  // ---- Finger liegt auf ---------------------------------------------------
  if (pressed && down) {
    if (scrollDrag) {
      scrollbarSeek(y, listCount());
      app.screenDirty = true;
      return;
    }
    if (!listScreen(app.screen)) return;

    // Die Liste folgt dem Finger. Sobald sie das tut, ist klar, dass kein
    // Tipper gemeint war - genau daran hat es vorher gefehlt: es wurde erst ab
    // einer festen Wischstrecke reagiert, und ein langsamer Wisch landete
    // stattdessen als Auswahl.
    //
    // Zwei Feinheiten:
    //   * Passt die Liste ganz auf den Bildschirm, gibt es nichts zu schieben.
    //     Dann darf ein Wackeln den Tipper auch nicht verschlucken.
    //   * Als Schieben gilt die Bewegung genau dann, wenn sich die Liste
    //     tatsaechlich bewegt hat. Eine feste Schwelle in Pixeln waere hier
    //     falsch: laege sie unter einer Zeilenhoehe, gaebe es dazwischen eine
    //     Totzone, in der sich weder etwas bewegt noch ein Tipper ankommt.
    //     Die Zeilenzahl wird dafuer gerundet, es geht also schon bei einer
    //     halben Zeilenhoehe (13 px) los.
    const int count = listCount();
    if (count <= kListRows) return;

    const int dy   = y - startY;
    const int rows = (dy + (dy >= 0 ? kRowH / 2 : -(kRowH / 2))) / kRowH;
    if (rows != 0) dragging = true;         // einmal geschoben bleibt geschoben

    if (dragging) {
      const int maxStart = count - kListRows;
      // Nach unten wischen zeigt weiter oben liegende Eintraege.
      int want = startList - rows;
      want = std::max(0, std::min(want, maxStart));
      if (want != gListStart) {
        gListStart = want;
        app.screenDirty = true;
      }
    }
    return;
  }

  // ---- Finger abgehoben ---------------------------------------------------
  if (!pressed && down) {
    down = false;
    if (scrollDrag) { scrollDrag = false; return; }
    if (dragging) return;                                 // war ein Schieben
    if (app.screen != startScreen) return;                // Seite hat gewechselt
    if (std::abs(x - startX) > kTapSlopPx) return;        // seitlich gerutscht
    if (std::abs(y - startY) > kTapSlopPx) return;
    handleTap(startX, startY, (now - startMs) >= kLongTapMs, now);
  }
}

// ===========================================================================
//  Hardware-Erkennung
// ===========================================================================
bool i2cDevicePresent(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

bool initRfid() {
  if (!i2cDevicePresent(kRfidAddr)) return false;
  rfid.PCD_Init();
  delay(20);
  for (uint8_t i = 0; i < 6; ++i) rfidKey.keyByte[i] = 0xFF;

  // Das von PCD_Init() gesetzte Zeitfenster merken, damit die schnelle Probe
  // es hinterher exakt wiederherstellen kann.
  const uint16_t reload =
      static_cast<uint16_t>(rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegH) << 8) |
      rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegL);
  if (reload > kRfidProbeReload) gRfidTimerReload = reload;
  Serial.printf("RFID Zeitfenster = %u x 25 us\n", static_cast<unsigned>(gRfidTimerReload));
  rfidFieldOff();   // Feld erst bei Bedarf einschalten (siehe rfidFieldOn)
  return true;
}

}  // namespace

// ===========================================================================
//  setup()
// ===========================================================================
void setup() {
  auto cfg = M5.config();
  cfg.clear_display  = true;
  cfg.internal_spk   = true;
  cfg.internal_mic   = false;
  M5.begin(cfg);

  Serial.begin(115200);

  M5.Display.setRotation(1);              // 320 x 240
  M5.Display.setSwapBytes(true);
  M5.Display.setTextWrap(false);
  M5.Display.fillScreen(kColBg);

  // ---- Offscreen-Puffer im PSRAM ----
  // 320 x 240 x 16 bit = 150 kB. Klappt das nicht, wird direkt gezeichnet.
  canvas.setPsram(true);
  canvas.setColorDepth(16);
  gUseCanvas = canvas.createSprite(kScrW, kScrH);
  gDraw      = gUseCanvas ? static_cast<lgfx::LovyanGFX*>(&canvas)
                          : static_cast<lgfx::LovyanGFX*>(&M5.Display);
  if (!gUseCanvas) {
    Serial.println("Kein Speicher fuer den Offscreen-Puffer - zeichne direkt.");
  }
  gDraw->setSwapBytes(true);
  gDraw->setTextWrap(false);
  gDraw->fillScreen(kColBg);

  M5.Speaker.setVolume(64);

  randomSeed(micros());   // fuer die Zufallsauswahl per "?" auf der Karte
  buildLogoMaps();
  setFallbackCpuChoices();
  loadSettings();
  applyBrightness();

  // ---- Port B: Statuslampe ----
  // begin() setzt den Pin auf Ausgang und schiebt einmal Schwarz hinaus.
  // Haengt nichts dran, passiert schlicht nichts. Sind es weniger als drei
  // LEDs, bekommen die vorhandenen einfach die ersten Farben.
  gLed.begin();
  gLed.setBrightness(app.settings.ledBrightness);
  gLed.clear();
  gLed.show();

  // ---- Port A: I2C fuer das RFID2 ----
  Wire.begin(kI2cSdaPin, kI2cSclPin, 100000UL);
  app.rfidReady = initRfid();

  // ---- microSD ----
  // Die Karte haengt am selben SPI-Bus wie das Display. Die Pins muessen
  // deshalb ausdruecklich gesetzt werden, sonst sucht SD.begin() auf der
  // Vorgabebelegung des ESP32-S3.
  SPI.begin(kSdSckPin, kSdMisoPin, kSdMosiPin, kSdCsPin);
  app.sdReady = initSd();

  // Netzkonfiguration aus dem NVS; build_env.h liefert nur die Startwerte.
  loadNetConfig();

  // Steht noch nichts im NVS, darf /wifi.txt von der SD-Karte einspringen.
  if (gWifiCount == 0 && app.sdReady) {
    String error;
    const size_t added = loadWifiFromSd(&error);
    if (added > 0) Serial.printf("wifi.txt: %u Netz(e) uebernommen\n", static_cast<unsigned>(added));
    else           Serial.printf("wifi.txt: %s\n", error.c_str());
  }

  // ---- Startbildschirm ----
  drawStatusBar();
  drawFullScreenFor(ScreenMode::Home);
  drawStaticLogo();
  pushFrame();

  app.configReady = configReady();

  // Sind mehrere Netze gespeichert, einmal suchen und mit dem staerksten
  // bekannten Netz starten.
  wifiPickBestProfile();
  beginWiFi(millis());
  refreshConnectionStatus(millis(), true);
  resetHomeAnimation(millis());

  if (gDirectMode) {
    setModal("DIREKTMODUS", kColInfo, millis(), 2000);
  } else if (!hasWiFiConfig()) {
    setModal("SETUP > WLAN", kColWarn, millis(), 2600);
  } else if (!hasTargetConfig()) {
    setModal("c64u-ADRESSE FEHLT", kColWarn, millis(), 2600);
  } else if (!app.rfidReady) {
    setModal("RFID2 nicht gefunden", kColWarn, millis(), 1800);
  } else if (!app.sdReady) {
    setModal("Keine SD-Karte", kColWarn, millis(), 1800);
  }

  Serial.printf("C64uRemote CoreS3 v%s (%s)  RFID:%d  SD:%d  Canvas:%d  Heap:%u  PSRAM frei:%u\n",
                kFwVersion, kFwDate,
                app.rfidReady ? 1 : 0, app.sdReady ? 1 : 0, gUseCanvas ? 1 : 0,
                static_cast<unsigned>(ESP.getFreeHeap()),
                static_cast<unsigned>(ESP.getFreePsram()));
}

// ===========================================================================
//  loop()
// ===========================================================================
void loop() {
  static uint32_t nextFrameMs = 0;

  M5.update();
  const uint32_t now = millis();

  servicePortal(now);
  serviceWiFi(now);
  refreshConnectionStatus(now);
  wolService(now);
  otaAutoService(now);

  // Die Portalseite zeigt eine ablaufende Restzeit - einmal pro Sekunde neu
  // zeichnen reicht dafuer aus.
  // Die Direktmodus-Seite zeigt den Verbindungsstand und wird ebenso aufgefrischt.
  if ((app.screen == ScreenMode::WifiPortal || app.screen == ScreenMode::WifiDirect) &&
      now - app.lastStatusDrawMs >= kStatusRefreshMs) {
    app.screenDirty = true;
  }

  // PowerOff-Bestaetigung verfaellt nach dem Zeitfenster
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs > powerOffConfirmMs())) {
    app.pendingPowerOff = false;
    if (app.screen == ScreenMode::Home) app.screenDirty = true;
  }
  // Dasselbe fuer eine Rueckfrage, die von einer PowerOff-Karte stammt
  if (app.cardPowerOffPending &&
      static_cast<int32_t>(now - app.cardPowerOffUntilMs) >= 0) {
    app.cardPowerOffPending = false;
    app.rfidHint    = "Abfrage abgelaufen";
    app.screenDirty = true;
  }

  handleTouch(now);
  serviceRfid(now);
  serviceLed(now);

  // Eine von der Hintergrundabfrage geoeffnete Leseseite verschwindet nach
  // kAutoRfidHoldMs wieder - und zwar dorthin, wo sie herkam.
  if (app.autoRfidActive && app.screen == ScreenMode::RfidRun &&
      static_cast<int32_t>(now - app.autoRfidUntilMs) >= 0) {
    app.autoRfidActive = false;
    restoreAutoRfidScreen(now);
  }

  if (app.screen == ScreenMode::Home) updateHomeDemo(now);

  // CPU-Wert einmalig nachladen, sobald das WLAN steht
  if (netReady() && app.connection.targetReachable && app.currentCpuValue == "Unknown" &&
      app.screen == ScreenMode::Home) {
    refreshCpuValue();
  }

  if (nextFrameMs == 0 || static_cast<int32_t>(now - nextFrameMs) >= 0) {
    render(now);
    nextFrameMs = millis() + kFrameMs;
  }

  delay(2);
}
