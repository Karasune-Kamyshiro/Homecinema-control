#!/usr/bin/env python3
"""
heimkino.py - alle Heimkino-Helfer der Steam Machine in einer Datei
=====================================================================

Die Fernbedienung haengt am Heimkino-ESP (Weboberflaeche http://heimkino.local).
Der ESP schickt Steam-Aktionen ueber USB, dieses Skript fuehrt sie aus.

Alles Einstellbare steht direkt unten im Block EINSTELLUNGEN.

Es gibt nur noch zwei systemd-Dienste (legt 'einrichten' an):
  heimkino.service          laeuft dauernd: Aktionen vom ESP, Controller-Kombis,
                            WLED-Anzeige
  heimkino-schlaf.service   beim Ruhezustand: vorher TV aus, Bluetooth beruhigen,
                            Weck-Einstellungen setzen - danach TV wieder an

Befehle:
  sudo python3 heimkino.py einrichten    einmalig: Dienste anlegen, alte
                                         Dienste/Hooks abschalten (mit Rueckfrage)
  python3 heimkino.py pruefen            zeigt, ob alles passt
  python3 heimkino.py tv an|aus|aus-auto|status|koppeln
  python3 heimkino.py avr <Befehl>       z.B. 'avr SI?' (Eingang abfragen), 'avr MVUP'
  python3 heimkino.py aktion <Name>      eine Aktion aus AKTIONEN zum Testen ausfuehren
  python3 heimkino.py download [roh]     Steam-Download-Status anzeigen ('roh': Rohdaten)
  python3 heimkino.py wled               nur die LED-Anzeige im Vordergrund (Test)
  python3 heimkino.py bt-test <MAC>      Wartezeit fuer BT_RUHIG ermitteln
  (intern, von systemd:  dienst  |  schlaf pre|post)

Nach Aenderungen an den Einstellungen:   sudo systemctl restart heimkino
(der Ruhezustand-Teil liest die Datei jedes Mal neu, braucht keinen Neustart)
Log ansehen:   journalctl -b -u heimkino -u heimkino-schlaf
"""

# =============================================================================
# ============================== EINSTELLUNGEN ================================
# =============================================================================

# --- Allgemein ---------------------------------------------------------------
STEAM_USER = "deck"                  # Steam laeuft als dieser Benutzer
STEAM_HOME = "/home/deck"
DEBUG = True                         # True = jede Taste usw. im Log

# --- Ruhezustand: was passiert davor / danach? -------------------------------
TV_AUS_BEIM_SUSPEND = True           # TV aus - ausser das Switch-Dock laeuft
TV_AN_NACH_RESUME = True             # TV an und Denon auf AVR_EINGANG_STEAM
BT_WECKEN = True                     # Bluetooth-Adapter darf den PC wecken
MEM_SLEEP = "deep"                   # "deep", "s2idle" oder None (nicht anfassen)

# --- Netzwerk ----------------------------------------------------------------
GATEWAY = "192.168.178.1"            # Router, Test "Netzwerk ist da"

# --- Samsung-TV (Tizen, ab ca. 2016) -----------------------------------------
TV_IP = "192.168.178.119"
TV_MAC = "04:CB:01:E0:1B:B8"         # MAC des GENUTZTEN Interfaces (LAN/WLAN!)
TV_TOKEN_DATEI = STEAM_HOME + "/.config/samsung-tv-token"   # entsteht bei 'tv koppeln'

# --- Nintendo Switch 2 (Dock) ------------------------------------------------
SWITCH_IP = "192.168.178.114"        # antwortet das Dock, bleibt der TV beim
                                     # Suspend an. None = nie pruefen

# --- Denon-Receiver (Telnet, Port 23) ----------------------------------------
AVR_IP = "192.168.178.75"
AVR_EINGANG_SWITCH = "SIAUX1"        # beim Suspend, wenn die Switch laeuft
AVR_EINGANG_STEAM = "SIGAME"         # nachdem der TV eingeschaltet wurde (Denon meldet "SIGAME1")
# Eingang ermitteln: am Receiver umschalten, dann 'heimkino.py avr SI?'
# Bisher bekannt: SISAT/CBL  SIMPLAY  SIBD  SIGAME  SIAUX1  SIAUX2
# None = Eingang nicht umschalten

# --- Bluetooth ---------------------------------------------------------------
# Adapter, der den PC wecken darf: "hci0" oder die USB-ID "xxxx:xxxx" aus lsusb
BT_ADAPTER = "hci0"

# Geraete, die vor dem Suspend "beruhigt" werden: kurz sperren, bis sie das
# Neuverbinden aufgeben - sonst wecken sie den PC gleich wieder auf.
# (MAC, Wartezeit in s, Name). Wartezeit mit 'heimkino.py bt-test <MAC>' ermitteln.
# Nicht verbundene Geraete werden uebersprungen - mehrere MACs fuer dasselbe
# Geraet (je nach Modus) duerfen also alle rein.
BT_RUHIG = [
    ("98:B6:EC:D6:C4:4F", 10, "Controller (Modus 1)"),
    ("98:B6:EA:D6:C4:4F", 10, "Controller (Modus 2)"),
]
BT_RUHIG_EXTRA = 5                   # pro weiterem Versuch so viel laenger warten
BT_RUHIG_VERSUCHE = 3
BT_RUHIG_PRUEFZEIT = 3               # nach dem Entsperren so lange auf Neuverbinden achten

# --- Aktionen ----------------------------------------------------------------
# Name : (Art, Werte...). Die Namen benutzen der ESP (Weboberflaeche, Art
# "Steam-Aktion") und CONTROLLER_KOMBIS.
# Arten:
#   ("starten", "<gameid>")          Steam-/Nicht-Steam-Spiel starten oder hinwechseln
#   ("steam_seite", "<route>")       Seite in Steam oeffnen (z.B. /library/tab/Installed)
#   ("app_wechsel", +1 | -1)         naechste / vorherige laufende App
#   ("tasten", "KEY_..", "KEY_..")   Tastenkombination senden
#   ("power_menue",)                 Steams Ein/Aus-Menue
#   ("ruhezustand",)                 PC sofort schlafen legen
#   ("denon", "<Befehl>")            Telnet-Befehl an den Denon, z.B. "MVUP"
#   ("denon_stumm",)                 Denon stumm/laut umschalten
#   ("dienst_neustart", "<unit>")    'systemctl --user restart' fuer STEAM_USER
#   ("befehl", "/pfad", "arg", ...)  beliebiges Programm starten
#   ("tv_an",) ("tv_aus",)           TV an / aus (aus = ohne Switch-Pruefung)
#   ("tv_aus_auto",)                 TV aus, ausser die Switch laeuft
#   ("tv_aus_und_schlafen",)         TV + Denon aus, PC in den Ruhezustand - antwortet
#                                    das Switch-Dock und sind TV und Denon an, nur der PC
#
# Neue Namen auch in der ESP-Weboberflaeche unter Einstellungen -> Steam-Aktionen
# eintragen, damit sie dort in der Auswahl auftauchen.
AKTIONEN = {
    "vacuumtube":   ("starten", "12273934857372958720"),
    "jellyfin":     ("starten", "13454243616079740928"),
    "vacuumstream": ("starten", "15054202518198288384"),
    "denon_stumm":  ("denon_stumm",),
    "installiert":  ("steam_seite", "/library/tab/Installed"),
    "tunnel_sink":  ("dienst_neustart", "tunnel-sink.service"),
    "home":         ("tasten", "KEY_LEFTCTRL", "KEY_TAB"),
    "sprache":      ("tasten", "KEY_LEFTCTRL", "KEY_LEFTSHIFT", "KEY_TAB"),
    "app_vor":      ("app_wechsel", +1),
    "app_zurueck":  ("app_wechsel", -1),
    "sammlung":     ("steam_seite", "/library/collection/uc-706yRV9yk8fZ"),
    "tidal":        ("starten", "11556007614735187968"),
    "power_menue":  ("power_menue",),
    "tv_an":        ("tv_an",),
    "tv_aus":       ("tv_aus",),
    "aus_und_schlafen": ("tv_aus_und_schlafen",),
    "schlafen":     ("ruhezustand",),     # "Alles aus" am ESP: der ESP schaltet TV/Denon
    # Beispiele:
    # "schlafen":     ("ruhezustand",),
    # "lauter":       ("denon", "MVUP"),
    # "skript":       ("befehl", "/home/deck/bin/irgendwas.sh", "arg"),
}

# --- Controller: Modifier halten + Taste -> Aktion ---------------------------
CONTROLLER_NAME = "Pro Controller"   # Teilname reicht
CONTROLLER_MODIFIER = "BTN_MODE"     # Guide-Taste (Alternativen: BTN_START, BTN_SELECT)
CONTROLLER_KOMBIS = {
    "BTN_WEST": "tv_aus",
    "BTN_EAST": "tv_an",
}
CONTROLLER_ENTPRELLEN = 1.5          # Sekunden

# --- Heimkino-ESP (Fernbedienung, Weboberflaeche http://heimkino.local) ------
# Der ESP schickt Steam-Aktionen als "@AKTION name" ueber seine USB-Schnittstelle
# und meldet, ob die Fernbedienung verbunden ist (Farbe der Power-LED).
# Tastenbelegung, langer Druck, Wecken, Maus-Tempo: alles im ESP.
ESP_AKTIV = True
ESP_USB_ID = ("303a", "4011")        # Hersteller-/Produktnummer des ESP
# Der ESP schaltet TV und Denon selbst, wenn der PC schlaeft / aufwacht (ab Firmware 2.5,
# Weboberflaeche -> Einstellungen -> Ein- und Ausschalten). Dann macht es dieses Skript
# beim Ruhezustand nicht mehr (TV_AUS_BEIM_SUSPEND / TV_AN_NACH_RESUME gelten nicht).
ESP_SCHALTET_TV = True

# --- WLED-Anzeige (Steam-Downloads, CPU/GPU, Speicher) -----------------------
WLED_AKTIV = True
WLED_IP = "192.168.178.115"
WLED_POLL_INTERVAL = 2               # Sekunden zwischen den Pruefungen
WLED_SEGMENT_COUNT = 9
WLED_LEDS_PRO_SEGMENT = 1
WLED_SEGMENT_BRIGHTNESS = 15         # 0-255
WLED_DEBUG = False                   # True = alle 2 s Messwerte im Log

# Segment-IDs von "zuerst leuchtend" (Power-LED-Position) bis "zuletzt"
WLED_SEGMENT_ORDER = [8, 7, 6, 5, 4, 3, 2, 1, 0]

WLED_COLOR_POWER = (255, 0, 38)      # Rot   = PC an, kein Download
WLED_COLOR_PROGRESS = (0, 120, 255)  # Blau  = Download laeuft
WLED_COLOR_PAUSED = (200, 0, 255)    # Lila  = Download pausiert
WLED_COLOR_DONE = (0, 200, 0)        # Gruen = Download gerade fertig
# Power-LED in anderer Farbe, solange die Fernbedienung am ESP verbunden ist
WLED_COLOR_POWER_FB = (0, 60, 255)   # Blau = PC an und Fernbedienung verbunden
# Ruhezustand ausgeloest (z.B. Power lange gedrueckt): Power-LED atmet, bis der
# PC schlaeft. Danach geht die Leiste aus (False = Power-LED bleibt normal an).
WLED_SCHLAF_PULSE_SPEED = 200        # Atem-Tempo (0-255)
WLED_SCHLAF_BRIGHTNESS = 60
WLED_AUS_BEIM_SUSPEND = True
WLED_COLOR_DISK = (0, 180, 200)      # Cyan  = freier Speicher (Segmente 3-5)
WLED_COLOR_DISK_USED = (150, 0, 150) # Lila  = belegter Speicher

# Idle-Zusatzanzeigen: Segmente 0-2 GPU (Rot) + CPU (Blau), 3-5 freier Speicher
WLED_IDLE_EXTRAS = True
WLED_CPU_SAMPLE_SECONDS = 0.3
WLED_CPU_GPU_SEGMENT_ORDER = [2, 1, 0]
WLED_DISK_SEGMENT_ORDER = [3, 4, 5]
WLED_GPU_INTENSITY = 180
WLED_CPU_INTENSITY = 180
WLED_BOTH_IDLE_THRESHOLD_PERCENT = 10   # darunter (CPU UND GPU) bleibt alles aus

# Mini-Fortschritt auf 3 Segmenten, wenn waehrend eines Spiels geladen wird
WLED_COLOR_MINI_STEP1 = (0, 180, 200)   # Cyan
WLED_COLOR_MINI_STEP2 = (0, 80, 200)    # Blau
WLED_COLOR_MINI_STEP3 = (150, 0, 150)   # Lila
WLED_GAME_DOWNLOAD_SEGMENT_ORDER = [8, 7, 6]
WLED_MINI_PULSE_SPEED = 120             # bis 10 % pulsiert das erste Segment
WLED_PULSE_SEGMENT_BRIGHTNESS = 50

# Steam-Bibliotheken fuer die Speicheranzeige. Leer = automatisch aus
# libraryfolders.vdf, sonst z.B. ["/mnt/spiele/SteamLibrary/steamapps"]
WLED_STEAMAPPS_DIRS = []

# AppIDs, die NICHT als "Spiel laeuft" zaehlen (YouTube-App o.ae.).
# ID finden: App starten, WLED_DEBUG = True, 'heimkino.py wled' laufen lassen.
WLED_KEINE_SPIELE = [
    # 1234567890,   # YouTube
]
# Apps aus den "starten"-Aktionen (VacuumTube, Jellyfin, Tidal, ...) zaehlen
# automatisch auch nicht als Spiel
WLED_STARTER_SIND_KEINE_SPIELE = True

# --- Steam-Oberflaeche (CEF-Fernwartung) -------------------------------------
# Voraussetzung: touch ~/.steam/steam/.cef-enable-remote-debugging, Steam neu starten
STEAM_CEF = "http://127.0.0.1:8080"
# Laeuft eine App schon, wird zu ihr gewechselt statt neu gestartet.
# 1-4 = Variante des Wechsels, 0 = immer neu starten
SWITCH_METHOD = 1

# --- Technik (selten anzufassen) ---------------------------------------------
NEUSUCHE_SEKUNDEN = 2                # so oft nach dem Controller suchen
TASTEN_ABSTAND = 0.03                # Pause zwischen den Tasten einer Kombination
TASTEN_HALTEN = 0.15                 # so lange wird die Kombination gehalten

# =============================================================================
# Ab hier Programmcode - normalerweise nichts mehr anzupassen
# =============================================================================

import base64
import glob
import json
import os
import pwd
import re
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import urllib.parse
import urllib.request

SKRIPT = os.path.realpath(__file__)
HWDB_DATEI = "/etc/udev/hwdb.d/90-heimkino.hwdb"
UDEV_REGEL = "/etc/udev/rules.d/99-heimkino-bluetooth.rules"
UNIT_DIR = "/etc/systemd/system"
DIENST = "heimkino.service"
SCHLAF_DIENST = "heimkino-schlaf.service"
PCI_RE = re.compile(r"^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-9a-f]$")


# --- Kleinkram ----------------------------------------------------------------

def log(*args):
    print(*args, flush=True)


def debug(*args):
    if DEBUG:
        print(*args, flush=True)


def ist_root():
    return os.geteuid() == 0


def im_hintergrund(func, *args, **kwargs):
    """Startet func in einem Thread; Fehler landen im Log statt im Nirwana."""
    def lauf():
        try:
            func(*args, **kwargs)
        except Exception as e:
            log(f"Fehler in {getattr(func, '__name__', func)}: {e!r}")
    t = threading.Thread(target=lauf, daemon=True)
    t.start()
    return t


def dauerlauf(func, *args):
    """Wie im_hintergrund, startet func aber nach einem Absturz neu."""
    def lauf():
        while True:
            try:
                func(*args)
            except Exception as e:
                log(f"{func.__name__} abgestuerzt ({e!r}) - Neustart in 10 s")
            time.sleep(10)
    threading.Thread(target=lauf, daemon=True).start()


def ping(ip):
    return subprocess.run(["ping", "-c1", "-W1", ip], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def warte_auf_ping(ip, sekunden=15):
    ende = time.monotonic() + sekunden
    while time.monotonic() < ende:
        if ping(ip):
            return True
        time.sleep(1)
    return False


def sysfs_lesen(pfad):
    try:
        with open(pfad) as f:
            return f.read().strip()
    except OSError:
        return None


def sysfs_schreiben(pfad, wert):
    try:
        with open(pfad, "w") as f:
            f.write(wert)
        return True
    except OSError as e:
        debug(f"  {pfad} <- {wert} fehlgeschlagen: {e.strerror or e}")
        return False


def benutzer_systemctl(*args):
    """'systemctl --user ...' fuer STEAM_USER - auch aus einem root-Dienst heraus."""
    if ist_root():
        uid = pwd.getpwnam(STEAM_USER).pw_uid
        prefix = ["runuser", "-u", STEAM_USER, "--"]
    else:
        uid = os.geteuid()
        prefix = []
    rt = f"/run/user/{uid}"
    cmd = prefix + ["env", f"XDG_RUNTIME_DIR={rt}",
                    f"DBUS_SESSION_BUS_ADDRESS=unix:path={rt}/bus",
                    "systemctl", "--user", *args]
    debug(f"  -> {' '.join(cmd)}")
    return subprocess.run(cmd, capture_output=True, text=True, timeout=30)


# --- WebSocket (fuer Steam-CEF und Samsung-TV, nur Standardbibliothek) --------

class WebSocket:
    def __init__(self, url, timeout=5, verbinden_timeout=5):
        u = urllib.parse.urlparse(url)
        sicher = u.scheme == "wss"
        port = u.port or (443 if sicher else 80)
        s = socket.create_connection((u.hostname, port), timeout=verbinden_timeout)
        if sicher:
            ctx = ssl.create_default_context()
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE      # TV hat ein selbstsigniertes Zertifikat
            s = ctx.wrap_socket(s, server_hostname=u.hostname)
        s.settimeout(timeout)
        self.s, self.buf = s, b""
        pfad = (u.path or "/") + (f"?{u.query}" if u.query else "")
        key = base64.b64encode(os.urandom(16)).decode()
        self.s.sendall((f"GET {pfad} HTTP/1.1\r\nHost: {u.hostname}:{port}\r\n"
                        "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                        f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        while b"\r\n\r\n" not in self.buf:
            self._fill()
        kopf, self.buf = self.buf.split(b"\r\n\r\n", 1)
        status = kopf.split(b"\r\n")[0]
        if b" 101 " not in status:
            self.close()
            raise RuntimeError("WebSocket-Handshake fehlgeschlagen: "
                               + status.decode(errors="replace"))

    def settimeout(self, t):
        self.s.settimeout(t)

    def _fill(self):
        c = self.s.recv(65536)
        if not c:
            raise RuntimeError("Verbindung geschlossen")
        self.buf += c

    def _take(self, n):
        while len(self.buf) < n:
            self._fill()
        d, self.buf = self.buf[:n], self.buf[n:]
        return d

    def recv(self):
        daten = b""
        while True:
            b0, b1 = self._take(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self._take(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self._take(8))[0]
            maske = self._take(4) if b1 & 0x80 else None
            teil = self._take(n)
            if maske:
                teil = bytes(b ^ maske[i % 4] for i, b in enumerate(teil))
            opcode = b0 & 0x0F
            if opcode == 8:
                raise RuntimeError("Verbindung von der Gegenseite geschlossen")
            if opcode in (9, 10):                 # Ping/Pong
                continue
            daten += teil
            if b0 & 0x80:
                return daten.decode(errors="replace")

    def send(self, text):
        daten = text.encode()
        kopf = bytearray([0x81])
        n = len(daten)
        if n < 126:
            kopf.append(0x80 | n)
        elif n < 65536:
            kopf.append(0x80 | 126)
            kopf += struct.pack(">H", n)
        else:
            kopf.append(0x80 | 127)
            kopf += struct.pack(">Q", n)
        maske = os.urandom(4)
        self.s.sendall(bytes(kopf) + maske + bytes(b ^ maske[i % 4] for i, b in enumerate(daten)))

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


# --- Steam-Oberflaeche ---------------------------------------------------------

def steam_evaluate(ausdruck, warten=False, timeout=5):
    """Fuehrt JavaScript in Steams zentralem Kontext (SharedJSContext) aus."""
    with urllib.request.urlopen(STEAM_CEF + "/json", timeout=3) as r:
        ziele = json.load(r)
    ziel = next((t for t in ziele if t.get("title") == "SharedJSContext"
                 and t.get("webSocketDebuggerUrl")), None)
    if ziel is None:
        raise RuntimeError("SharedJSContext nicht gefunden")
    ws = WebSocket(ziel["webSocketDebuggerUrl"], timeout=timeout)
    try:
        ws.send(json.dumps({"id": 1, "method": "Runtime.evaluate",
                            "params": {"expression": ausdruck, "returnByValue": True,
                                       "awaitPromise": warten}}))
        while True:
            msg = json.loads(ws.recv())
            if msg.get("id") == 1:
                res = msg.get("result", {})
                if "exceptionDetails" in res:
                    d = res["exceptionDetails"]
                    text = d.get("exception", {}).get("description") or d.get("text")
                    raise RuntimeError(f"JavaScript-Fehler: {text}")
                return res.get("result", {}).get("value")
    finally:
        ws.close()


STEAM_FEHLER = (OSError, RuntimeError, ValueError)

_NAV_JS = r"""
((path) => {
  const cands = [
    ["GamepadUI-Hauptfenster", () => SteamUIStore.WindowStore.GamepadUIMainWindowInstance.m_history],
    ["fokussiertes Fenster",   () => SteamUIStore.GetFocusedWindowInstance().m_history],
  ];
  for (const [name, get] of cands) {
    try {
      const h = get();
      if (h && typeof h.push === "function") { h.push(path); return "ok via " + name; }
    } catch (e) {}
  }
  return "keine Navigation gefunden";
})(__PATH__)
"""

_SWITCH_JS = r"""
((gid, method) => {
  const apps = SteamUIStore.RunningApps || [];
  const appid32 = String(BigInt(gid) >> 32n);
  const app = apps.find(a => String(a.m_gameid) === gid || String(a.appid) === appid32);
  if (!app) return "not_running";
  const methods = {
    1: () => { SteamUIStore.SetRunningApp(app.appid); SteamUIStore.NavigateToRunningApp(); },
    2: () => SteamClient.Apps.RaiseWindowForGame(String(app.m_gameid)),
    3: () => SteamClient.Apps.RaiseWindowForGame(app.appid),
    4: () => { SteamUIStore.SetRunningApp(app); SteamUIStore.NavigateToRunningApp(); },
  };
  if (!methods[method]) return "unbekannte Variante " + method;
  methods[method]();
  return "switched: " + app.display_name;
})(__GID__, __METHOD__)
"""

_CYCLE_JS = r"""
((dir) => {
  const apps = [...(SteamUIStore.RunningApps || [])];
  if (!apps.length) return "keine laufenden Apps";
  // feste Reihenfolge, sonst springt man nur zwischen den letzten zwei hin und her
  apps.sort((a, b) => String(a.display_name).localeCompare(String(b.display_name)));
  const cur = SteamUIStore.MainRunningApp;
  let route = "";
  try { route = SteamUIStore.WindowStore.GamepadUIMainWindowInstance.m_history.location.pathname; } catch (e) {}
  const i = cur ? apps.findIndex(a => a.appid === cur.appid) : -1;
  let target;
  if (i < 0) target = apps[0];
  else if (route !== "/apprunning") target = apps[i];   // aus dem Steam-Menue: erst zurueck zur App
  else target = apps[(i + dir + apps.length) % apps.length];
  SteamUIStore.SetRunningApp(target.appid);
  SteamUIStore.NavigateToRunningApp();
  return target.display_name + " (" + (apps.indexOf(target) + 1) + "/" + apps.length + ")";
})(__DIR__)
"""


def steam_navigate(pfad):
    try:
        ergebnis = steam_evaluate(_NAV_JS.replace("__PATH__", json.dumps(pfad)))
    except STEAM_FEHLER as e:
        log(f"Steam-Fernwartung nicht erreichbar ({e}) - CEF-Fernwartung an?")
        return
    log(f"Navigiere zu {pfad}: {ergebnis}")


def steam_app_wechsel(richtung):
    try:
        ergebnis = steam_evaluate(_CYCLE_JS.replace("__DIR__", str(int(richtung))))
    except STEAM_FEHLER as e:
        log(f"App-Wechsel nicht moeglich ({e}) - CEF-Fernwartung an?")
        return
    log(f"App-Wechsel: {ergebnis}")


def steam_call(js, bezeichnung):
    try:
        steam_evaluate(f"(() => {{ {js}; return 'ok'; }})()")
    except STEAM_FEHLER as e:
        log(f"{bezeichnung} nicht moeglich ({e}) - CEF-Fernwartung an?")
        return
    log(f"{bezeichnung} ausgeloest")


_letzter_start = 0.0


def steam_url_oeffnen(url):
    """Uebergibt einen steam://-Link an den laufenden Steam-Client."""
    global _letzter_start
    jetzt = time.monotonic()
    if jetzt - _letzter_start < 3:          # Doppelstarts vermeiden
        return
    _letzter_start = jetzt
    cmd = ["steam", "-ifrunning", url]
    if ist_root():
        cmd = ["runuser", "-u", STEAM_USER, "--"] + cmd
    log(f"Starte {url}")
    try:
        subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError as e:
        log(f"Start fehlgeschlagen: {e}")


def steam_spiel_starten(game_id):
    """Wechselt zu einer laufenden App, startet sie sonst."""
    if SWITCH_METHOD:
        js = (_SWITCH_JS.replace("__GID__", json.dumps(str(game_id)))
                        .replace("__METHOD__", str(int(SWITCH_METHOD))))
        try:
            ergebnis = steam_evaluate(js)
        except STEAM_FEHLER as e:
            log(f"Wechsel nicht moeglich ({e})")
            if isinstance(e, OSError):      # Fernwartung aus -> einfach starten
                steam_url_oeffnen(f"steam://rungameid/{game_id}")
            return                          # sonst lieber nichts doppelt starten
        if ergebnis != "not_running":
            log(f"Wechsel zu laufender App: {ergebnis}")
            return
    steam_url_oeffnen(f"steam://rungameid/{game_id}")


# --- Samsung-TV ----------------------------------------------------------------

# Merker zwischen den Prozessen (Dienst <-> Ruhezustand-Hook), je eine Datei mit Zeitstempel:
#   tv-aus         wir haben KEY_POWER zum Ausschalten gesendet (TV meldet danach noch kurz "on")
#   tv-an          wir haben versucht einzuschalten (TV faehrt evtl. gerade hoch)
#   aus-erzwungen  "TV aus + Ruhezustand" wurde angefordert -> tv_an bricht ab,
#                  der Hook schaltet den TV sicher aus und laesst die Switch aussen vor
#   nur-pc         "TV aus + Ruhezustand", aber die Switch laeuft -> Hook laesst TV/Denon an

def _stempel_dateien(name):
    dateien = [f"/run/heimkino/{name}"]
    if os.environ.get("XDG_RUNTIME_DIR"):
        dateien.append(f"{os.environ['XDG_RUNTIME_DIR']}/heimkino-{name}")
    return dateien


def stempel_setzen(name):
    for pfad in _stempel_dateien(name):
        try:
            os.makedirs(os.path.dirname(pfad), exist_ok=True)
            with open(pfad, "w") as f:
                f.write(str(time.time()))
            return
        except OSError:
            continue


def stempel_zeit(name):
    zeiten = [0.0]
    for pfad in _stempel_dateien(name):
        try:
            zeiten.append(float(open(pfad).read().strip()))
        except (OSError, ValueError):
            pass
    return max(zeiten)


def stempel_alter(name):
    """Sekunden seit dem Merker (sehr gross, wenn es ihn nicht gibt)."""
    return time.time() - stempel_zeit(name)


def tv_status():
    """'on', 'standby' oder 'off' (= nicht erreichbar)."""
    try:
        with urllib.request.urlopen(f"http://{TV_IP}:8001/api/v2/", timeout=3) as r:
            d = json.load(r)
        return d.get("device", {}).get("PowerState", "on")
    except Exception:
        return "off"


def tv_warten(soll, sekunden, nicht=False):
    """Wartet bis zu 'sekunden', bis der Status soll ist (bzw. nicht mehr ist)."""
    ende = time.monotonic() + sekunden
    while time.monotonic() < ende:
        st = tv_status()
        if (st != soll) if nicht else (st == soll):
            return True
        time.sleep(1)
    return False


def _tv_verbinden(timeout):
    name = urllib.parse.quote(base64.b64encode(socket.gethostname().encode()).decode())
    token = ""
    try:
        token = open(TV_TOKEN_DATEI).read().strip()
    except OSError:
        pass
    url = f"wss://{TV_IP}:8002/api/v2/channels/samsung.remote.control?name={name}"
    if token:
        url += f"&token={token}"
    ws = WebSocket(url, timeout=timeout)
    try:
        msg = json.loads(ws.recv())
        if msg.get("event") != "ms.channel.connect":
            raise RuntimeError(f"TV hat Verbindung abgelehnt ({msg.get('event')})")
        neu = msg.get("data", {}).get("token")
        if neu and neu != token:
            os.makedirs(os.path.dirname(TV_TOKEN_DATEI), exist_ok=True)
            with open(TV_TOKEN_DATEI, "w") as f:
                f.write(neu)
            if ist_root():
                pw = pwd.getpwnam(STEAM_USER)
                os.chown(TV_TOKEN_DATEI, pw.pw_uid, pw.pw_gid)
            log(f"Neuer TV-Token gespeichert in {TV_TOKEN_DATEI}")
    except Exception:
        ws.close()
        raise
    return ws


def tv_taste(taste, timeout=10):
    ws = _tv_verbinden(timeout)
    try:
        ws.send(json.dumps({"method": "ms.remote.control", "params": {
            "Cmd": "Click", "DataOfCmd": taste, "Option": "false",
            "TypeOfRemote": "SendRemoteKey"}}))
        time.sleep(1.5)          # offen halten, bis der TV den Befehl verarbeitet hat
    finally:
        ws.close()


def tv_koppeln():
    log(f"Bitte am TV die Verbindungsanfrage von '{socket.gethostname()}' zulassen ...")
    _tv_verbinden(60).close()
    log("Kopplung ok.")


def tv_wol():
    mac = re.sub(r"[^0-9A-Fa-f]", "", TV_MAC)
    paket = bytes.fromhex("FF" * 6 + mac * 16)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        for _ in range(2):
            s.sendto(paket, ("255.255.255.255", 9))
            time.sleep(0.5)


def netzwerk_wecken():
    """NetworkManager legt das Netz bei PrepareForSleep schlafen -> wieder wecken."""
    subprocess.run(["busctl", "call", "org.freedesktop.NetworkManager",
                    "/org/freedesktop/NetworkManager", "org.freedesktop.NetworkManager",
                    "Sleep", "b", "false"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def netz_bereit(beim_suspend=False):
    """Wartet aufs Netzwerk; beim Suspend notfalls NetworkManager ein zweites Mal wecken."""
    if warte_auf_ping(GATEWAY, 15):
        return True
    if beim_suspend:
        log("Netzwerk nach 15 s nicht da - wecke NetworkManager nochmal")
        netzwerk_wecken()
        if warte_auf_ping(GATEWAY, 20):
            return True
    log(f"WARNUNG: kein Netzwerk (Router {GATEWAY} antwortet nicht) - TV kann nicht "
        "geschaltet werden")
    return False


def tv_status_sicher():
    """Wie tv_status, aber 'off' nur, wenn der TV wirklich nicht antwortet:
    ist er per Ping erreichbar, wird die Schnittstelle noch ein paar Mal gefragt."""
    st = tv_status()
    if st != "off":
        return st
    if not ping(TV_IP):
        return "off"
    for _ in range(4):                        # TV ist im Netz, Schnittstelle hakt kurz
        time.sleep(1)
        st = tv_status()
        if st != "off":
            return st
    log("TV antwortet auf Ping, aber nicht auf die Statusabfrage - nehme 'aus' an")
    return "off"


def eingang_ist(gemeldet, eingestellt):
    """Denon-Eingang vergleichen. Der Denon meldet teils mit Nummer ('SIGAME1'),
    geschaltet wird ohne ('SIGAME') - deshalb reicht es, wenn er so anfaengt."""
    return bool(gemeldet and eingestellt) and gemeldet.upper().startswith(eingestellt.upper())


def switch_laeuft():
    """Wird die Switch gerade benutzt? Am verlaesslichsten ist der Denon-Eingang -
    die Switch bleibt auch im Standby oft im Netz, ein Ping allein taeuscht dann.
    Liefert (ja/nein, Begruendung fuers Log)."""
    an, eingang = avr_zustand()
    if an is True and eingang:
        return eingang_ist(eingang, AVR_EINGANG_SWITCH), f"Denon an, Eingang {eingang}"
    for _ in range(3):
        if ping(SWITCH_IP):
            return True, f"Denon {'Standby' if an is False else 'unbekannt'}, Switch-Dock antwortet"
        time.sleep(1)
    return False, "Switch-Dock antwortet nicht"


def _tv_power():
    """KEY_POWER senden, bei einem Verbindungsfehler einmal wiederholen."""
    for versuch in (1, 2):
        try:
            tv_taste("KEY_POWER")
            stempel_setzen("tv-aus")
            return True
        except Exception as e:
            log(f"TV-Befehl fehlgeschlagen (Versuch {versuch}/2): {e}")
            time.sleep(2)
    return False


def tv_aus(switch_pruefen=False, beim_suspend=False):
    if beim_suspend:
        netzwerk_wecken()
    if not netz_bereit(beim_suspend):
        return
    if switch_pruefen and SWITCH_IP:
        aktiv, grund = switch_laeuft()
        if aktiv:
            log(f"Switch wird benutzt ({grund}) - TV bleibt an")
            avr_eingang(AVR_EINGANG_SWITCH)
            return
        log(f"Switch wird nicht benutzt ({grund})")
    st = tv_status_sicher()
    if (st != "on" and stempel_alter("tv-an") < 30
            and stempel_zeit("tv-an") > stempel_zeit("tv-aus")):
        # wir haben ihn gerade eingeschaltet und er faehrt noch hoch -> abwarten,
        # sonst heisst es "schon aus" und kurz danach ist er doch an
        log(f"TV faehrt gerade hoch (Status {st}) - warte, bis er an ist")
        if tv_warten("on", 12):
            st = "on"
    if st == "on" and stempel_alter("tv-aus") < 15:
        # gerade erst ausgeschaltet, meldet aber noch "on" -> nicht zurueckschalten
        if tv_warten("on", 10, nicht=True):
            log("TV ist aus")
            return
        st = tv_status_sicher()
    if st != "on":                     # KEY_POWER ist ein Umschalter!
        log(f"TV ist bereits aus (Status {st})")
        return
    denon_vorher, _ = avr_zustand()
    log("Schalte TV ab")
    if not _tv_power():
        return
    if _aus_bestaetigt(denon_vorher, 20):
        return
    # Die Statusseite des TVs meldet manchmal noch lange "on", obwohl er schon aus
    # ist - ein zweites KEY_POWER wuerde ihn dann wieder EINschalten. Deshalb nur
    # nachsenden, wenn der Denon an war und noch an ist (er folgt dem TV per CEC).
    if denon_vorher is True and avr_zustand()[0] is True:
        log("TV und Denon nach 20 s noch an - Befehl kam wohl nicht an, sende KEY_POWER nochmal")
        if _tv_power() and _aus_bestaetigt(True, 15):
            return
        log(f"WARNUNG: TV laesst sich nicht ausschalten (Status {tv_status()})")
    else:
        log("TV meldet nach 20 s noch 'on' - ohne Bestaetigung vom Denon nicht nachsenden "
            "(koennte ihn wieder einschalten)")


def _aus_bestaetigt(denon_vorher, sekunden):
    """Wartet, bis der TV 'aus' meldet - oder der Denon (vorher an) per CEC in den
    Standby gegangen ist. Das passiert meist nach ~3 s und ist verlaesslicher als
    die Statusseite des TVs."""
    ende = time.monotonic() + sekunden
    while time.monotonic() < ende:
        if tv_status() != "on":
            log("TV ist aus")
            return True
        if denon_vorher is True and avr_zustand()[0] is False:
            log("Denon ist per CEC in den Standby gegangen - TV ist aus "
                "(Statusseite meldet noch 'on')")
            stempel_setzen("tv-aus")
            return True
        time.sleep(1)
    return False


def tv_an():
    beginn = time.time()

    def abbrechen():
        # waehrenddessen "TV aus + Ruhezustand" gedrueckt? Dann nicht weiter einschalten
        if stempel_zeit("aus-erzwungen") > beginn:
            log("TV einschalten abgebrochen - Ausschalten wurde angefordert")
            return True
        return False

    warte_auf_ping(GATEWAY)
    # Zuerst immer Wake-on-LAN: das schaltet nur EIN, nie aus, und weckt den TV auch
    # kurz nach dem Ausschalten, wenn er auf KEY_POWER noch nicht reagiert.
    # KEY_POWER (ein Umschalter!) nur als Rueckfall, wenn er wirklich im Standby ist.
    for versuch in range(1, 11):
        if abbrechen():
            return False
        st = tv_status()
        if st == "on":
            if stempel_alter("tv-aus") < 15:
                log(f"Versuch {versuch}/10: TV wurde gerade ausgeschaltet - warte")
                time.sleep(3)
                continue
            log("TV ist an")           # war schon an -> Denon-Eingang nicht anfassen
            return True
        stempel_setzen("tv-an")
        if st == "standby" and versuch % 3 == 0:
            log(f"Versuch {versuch}/10: TV im Standby - sende KEY_POWER")
            try:
                tv_taste("KEY_POWER", timeout=4)
            except Exception as e:
                log(f"  TV-Befehl fehlgeschlagen: {e}")
        else:
            log(f"Versuch {versuch}/10: TV {'im Standby' if st == 'standby' else 'nicht erreichbar'}"
                " - sende Wake-on-LAN")
            tv_wol()
        if tv_warten("on", 3):
            log("TV ist an")
            if abbrechen():
                return False
            avr_eingang(AVR_EINGANG_STEAM)
            return True
    log(f"TV ist nach 10 Versuchen nicht angegangen (Status: {tv_status()})")
    return False


# --- Denon ---------------------------------------------------------------------

_avr_lock = threading.Lock()          # der Denon nimmt nur eine Telnet-Verbindung an


def avr_senden(befehl, erwarte=None, timeout=3):
    """
    Sendet einen Befehl. Mit erwarte (z.B. "MU") wird auf die passende
    Antwortzeile gewartet und diese zurueckgegeben. Eine Verbindung pro Befehl.
    """
    with _avr_lock, socket.create_connection((AVR_IP, 23), timeout=timeout) as s:
        s.sendall((befehl + "\r").encode("ascii"))
        if erwarte is None:
            time.sleep(0.2)
            return None
        puffer = b""
        ende = time.monotonic() + timeout
        while time.monotonic() < ende:
            teil = s.recv(256)
            if not teil:
                break
            puffer += teil
            for zeile in puffer.split(b"\r")[:-1]:
                text = zeile.decode("ascii", "replace").strip()
                if text.startswith(erwarte):
                    return text
        return None


def avr_eingang(eingang):
    if not eingang:
        return
    try:
        if avr_senden("PW?", erwarte="PW") != "PWON":
            avr_senden("PWON")
            time.sleep(2)              # AVR braucht kurz, bevor er Befehle annimmt
        avr_senden(eingang)
        log(f"Denon-Eingang: {eingang}")
    except OSError as e:
        log(f"Denon nicht erreichbar: {e}")


def denon_stumm_umschalten():
    try:
        zustand = avr_senden("MU?", erwarte="MU")
        if zustand == "MUON":
            avr_senden("MUOFF")
            log("Denon: Ton an")
        elif zustand == "MUOFF":
            avr_senden("MUON")
            log("Denon: stumm")
        else:
            log(f"Denon: unerwartete Antwort {zustand!r} (Verstaerker aus?)")
    except OSError as e:
        log(f"Denon nicht erreichbar: {e}")


# --- Bluetooth -----------------------------------------------------------------

def btctl(*args, timeout=10):
    try:
        return subprocess.run(["bluetoothctl", *args], capture_output=True,
                              text=True, timeout=timeout).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""


def bt_verbunden(mac):
    return "Connected: yes" in btctl("info", mac)


def bt_name(mac):
    m = re.search(r"^\s*Name: (.+)$", btctl("info", mac), re.M)
    return m.group(1).strip() if m else mac


def bt_adapter_pfade():
    """(USB-Geraet, [PCI-Geraete davor]) des Adapters aus BT_ADAPTER, sonst (None, [])."""
    usb = None
    if re.fullmatch(r"[0-9a-fA-F]{4}:[0-9a-fA-F]{4}", BT_ADAPTER):
        vid, pid = BT_ADAPTER.lower().split(":")
        for d in glob.glob("/sys/bus/usb/devices/*"):
            if sysfs_lesen(d + "/idVendor") == vid and sysfs_lesen(d + "/idProduct") == pid:
                usb = os.path.realpath(d)
                break
    else:
        d = os.path.realpath(f"/sys/class/bluetooth/{BT_ADAPTER}/device")
        while d.startswith("/sys/devices") and not os.path.exists(d + "/idVendor"):
            d = os.path.dirname(d)
        if os.path.exists(d + "/idVendor"):
            usb = d
    if not usb:
        return None, []
    pcis, teile = [], usb.split("/")
    for i, teil in enumerate(teile):
        if PCI_RE.match(teil):
            pcis.append("/".join(teile[:i + 1]))
    return usb, pcis


def bt_wecken_setzen():
    """Adapter + alle PCI-Stationen davor duerfen wecken und schlafen nicht ein."""
    if MEM_SLEEP:
        verfuegbar = sysfs_lesen("/sys/power/mem_sleep") or ""
        if MEM_SLEEP in verfuegbar and f"[{MEM_SLEEP}]" not in verfuegbar:
            sysfs_schreiben("/sys/power/mem_sleep", MEM_SLEEP)
    usb, pcis = bt_adapter_pfade()
    if not usb:
        log(f"Bluetooth-Adapter '{BT_ADAPTER}' nicht gefunden - Wecken nicht eingerichtet")
        return
    for pfad in [usb] + pcis:
        if os.path.exists(pfad + "/power/control"):
            sysfs_schreiben(pfad + "/power/control", "on")
        if os.path.exists(pfad + "/power/wakeup"):
            sysfs_schreiben(pfad + "/power/wakeup", "enabled")
    log(f"Bluetooth-Wecken gesetzt fuer {os.path.basename(usb)} + {len(pcis)} PCI-Stationen")


def bt_beruhigen():
    """Verbundene Geraete aus BT_RUHIG sperren, bis sie das Neuverbinden aufgeben."""
    offen = {mac: warte for mac, warte, *_ in BT_RUHIG if bt_verbunden(mac)}
    if not offen:
        log("Bluetooth: kein Geraet aus BT_RUHIG verbunden - nichts zu tun")
        return
    start = time.time()
    for versuch in range(1, BT_RUHIG_VERSUCHE + 1):
        if not offen:
            break
        namen = ", ".join(f"{bt_name(m)} ({w}s)" for m, w in offen.items())
        for mac in offen:
            btctl("block", mac)
        log(f"Bluetooth: Versuch {versuch}/{BT_RUHIG_VERSUCHE} - sperre {namen}")
        time.sleep(max(offen.values()))
        for mac in offen:
            btctl("unblock", mac)
        time.sleep(BT_RUHIG_PRUEFZEIT)
        # wer sich sofort wieder verbunden hat, funkte noch -> nochmal, laenger
        naechste = {}
        for mac, warte in offen.items():
            if bt_verbunden(mac):
                log(f"Bluetooth: {bt_name(mac)} hat sich nach {warte}s wieder verbunden")
                naechste[mac] = warte + BT_RUHIG_EXTRA
        offen = naechste
    if offen:
        for mac in offen:
            log(f"Bluetooth: WARNUNG - {bt_name(mac)} nach {BT_RUHIG_VERSUCHE} Versuchen "
                "noch aktiv, PC wacht evtl. sofort wieder auf")
    else:
        log(f"Bluetooth: alle ruhig nach {int(time.time() - start)}s")


def bt_test(mac):
    """Misst, wie lange ein Geraet nach dem Trennen noch neu zu verbinden versucht."""
    if not bt_verbunden(mac):
        sys.exit("Geraet ist nicht verbunden - bitte eine Taste druecken und neu starten.")
    for warte in (5, 10, 15, 20, 30, 45):
        print(f"{warte:2d} s gesperrt: ", end="", flush=True)
        btctl("block", mac)
        time.sleep(warte)
        btctl("unblock", mac)
        wieder = False
        for _ in range(8):
            time.sleep(1)
            if bt_verbunden(mac):
                wieder = True
                break
        if wieder:
            print("verbindet sich danach wieder (funkt noch)")
            continue
        print("bleibt getrennt (hat aufgegeben)\n")
        print(f"=> In BT_RUHIG fuer {mac} die Wartezeit {warte} eintragen.")
        print("   Das Geraet ist jetzt getrennt - Taste druecken zum Verbinden.")
        return
    print("\nAuch nach 45 s funkt es noch. Dann ist Sperren keine gute Loesung -")
    print("besser dem Geraet das Weckrecht nehmen und per Controller wecken.")


# --- Alte Tastenbelegung (frueher hing die Fernbedienung direkt am PC) ---------

def alte_hwdb_entfernen():
    """Die frueher erzeugte hwdb-Datei wird nicht mehr gebraucht."""
    if not os.path.exists(HWDB_DATEI) or not ist_root():
        return
    os.remove(HWDB_DATEI)
    subprocess.run(["systemd-hwdb", "update"])
    subprocess.run(["udevadm", "trigger", "--subsystem-match=input", "--action=change"])
    log(f"Alte Tastenbelegung entfernt: {HWDB_DATEI}")


# --- Eingabegeraete (evdev) ---------------------------------------------------

_evdev = None
_ui = None                            # virtuelle Tastatur, wird im Dienst angelegt
_tasten_lock = threading.Lock()
VIRTUELLE_TASTATUR = "heimkino tastatur"


def evdev_modul():
    global _evdev
    if _evdev is None:
        import evdev
        _evdev = evdev
    return _evdev


def code(name):
    return evdev_modul().ecodes.ecodes[name]


def tasten_senden(namen):
    if _ui is None:
        log("Keine virtuelle Tastatur (nur im Dienst verfuegbar) - kann keine Tasten senden")
        return
    codes = [code(n) for n in namen]
    debug(f"  -> sende {' + '.join(namen)}")
    EV_KEY = code("EV_KEY")
    with _tasten_lock:
        # einzeln mit kleinen Pausen, damit Modifier sicher gehalten sind
        for i, c in enumerate(codes):
            if i:
                time.sleep(TASTEN_ABSTAND)
            _ui.write(EV_KEY, c, 1)
            _ui.syn()
        time.sleep(TASTEN_HALTEN)
        for i, c in enumerate(reversed(codes)):
            if i:
                time.sleep(TASTEN_ABSTAND)
            _ui.write(EV_KEY, c, 0)
            _ui.syn()


def virtuelle_tastatur():
    # Als vollstaendige Tastatur anmelden, sonst ignorieren libinput/gamescope sie
    try:
        return evdev_modul().UInput({code("EV_KEY"): list(range(1, 249))},
                                    name=VIRTUELLE_TASTATUR)
    except OSError as e:
        log(f"Kein Zugriff auf /dev/uinput ({e}) - Tastenkombinationen deaktiviert.")
        return None


# --- Aktionen ausfuehren ------------------------------------------------------

def aktion_ausfuehren(name):
    if name not in AKTIONEN:
        log(f"Unbekannte Aktion: {name}")
        return
    eintrag = AKTIONEN[name]
    if not eintrag:
        debug(f"Aktion {name}: nicht belegt")
        return
    art, werte = eintrag[0], eintrag[1:]
    debug(f"Aktion: {name}")
    if art == "starten":
        steam_spiel_starten(str(werte[0]))
    elif art == "steam_seite":
        steam_navigate(werte[0])
    elif art == "app_wechsel":
        steam_app_wechsel(werte[0])
    elif art == "tasten":
        tasten_senden(list(werte))
    elif art == "power_menue":
        steam_call("SteamUIStore.OpenPowerMenu()", "Ein/Aus-Menue")
    elif art == "ruhezustand":
        power_atmen()
        ruhezustand()
    elif art == "tv_aus_und_schlafen":
        power_atmen()                         # sofort sichtbar: Befehl ist angekommen
        switch = bool(SWITCH_IP) and any(ping(SWITCH_IP) for _ in range(2))
        tv = tv_status()
        denon, _ = avr_zustand()
        zustand = (f"Switch {'an' if switch else 'aus'}, TV {tv}, "
                   f"Denon {({True: 'an', False: 'Standby'}).get(denon, '?')}")
        if switch and tv == "on" and denon is True:
            # Switch laeuft mit TV und Denon -> nur der PC schlaeft
            log(f"Nur PC aus ({zustand})")
            stempel_setzen("nur-pc")          # Hook: TV und Denon nicht anfassen
            ruhezustand()
            return
        log(f"TV aus + Ruhezustand ({zustand})")
        stempel_setzen("aus-erzwungen")       # stoppt ein noch laufendes tv_an
        tv_aus(switch_pruefen=False)
        if denon is True and avr_zustand()[0] is True:
            log("Denon ist noch an - schalte ihn aus")
            try:
                avr_senden("PWSTANDBY")
            except OSError as e:
                log(f"Denon nicht erreichbar: {e}")
        ruhezustand()
    elif art == "denon":
        try:
            avr_senden(werte[0])
        except OSError as e:
            log(f"Denon nicht erreichbar: {e}")
    elif art == "denon_stumm":
        denon_stumm_umschalten()
    elif art == "dienst_neustart":
        log(f"Starte {werte[0]} neu")
        r = benutzer_systemctl("restart", werte[0])
        log(f"{werte[0]} neu gestartet" if r.returncode == 0
            else f"Neustart von {werte[0]} fehlgeschlagen: {r.stderr.strip()}")
    elif art == "befehl":
        debug(f"  -> fuehre aus: {' '.join(werte)}")
        try:
            subprocess.Popen(list(werte))
        except OSError as e:
            log(f"Befehl fehlgeschlagen: {e}")
    elif art == "tv_an":
        tv_an()
    elif art == "tv_aus":
        tv_aus(switch_pruefen=False)
    elif art == "tv_aus_auto":
        tv_aus(switch_pruefen=True)
    else:
        log(f"Aktion {name}: unbekannte Art '{art}'")


def ruhezustand():
    """Ueber Steam schlafen legen (sauber), sonst direkt per systemctl."""
    try:
        steam_evaluate("(() => { SteamClient.System.SuspendPC(); return 'ok'; })()")
        log("Ruhezustand ueber Steam ausgeloest")
    except STEAM_FEHLER as e:
        log(f"Steam nicht erreichbar ({e}) - systemctl suspend")
        subprocess.run(["systemctl", "suspend"])


def aktion_starten(name):
    # eigener Thread, damit ein langsamer Denon/Steam die Eingaben nicht blockiert
    im_hintergrund(aktion_ausfuehren, name)


# --- Heimkino-ESP ---------------------------------------------------------------

_esp_fb = None                        # None = kein ESP, sonst Fernbedienung verbunden ja/nein


def esp_tty():
    """Geraetedatei der USB-Schnittstelle des ESP (z.B. /dev/ttyACM0) oder None."""
    for tty in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        geraet = os.path.realpath(os.path.join(tty, "device"))
        # device = Schnittstelle, eine Ebene hoeher liegt das USB-Geraet
        usb = os.path.dirname(geraet)
        if (sysfs_lesen(os.path.join(usb, "idVendor")) == ESP_USB_ID[0]
                and sysfs_lesen(os.path.join(usb, "idProduct")) == ESP_USB_ID[1]):
            return "/dev/" + os.path.basename(tty)
    return None


def esp_zeile(zeile):
    global _esp_fb
    if zeile.startswith("@AKTION "):
        name = zeile[8:].strip()
        if name in AKTIONEN and AKTIONEN[name] is not None:
            log(f"ESP: {name}")
            aktion_starten(name)
        else:
            log(f"ESP: unbekannte Aktion '{name}' - Namen siehe AKTIONEN")
    elif zeile.startswith("@WOL"):
        # der ESP schaltet den TV ein und bittet zusaetzlich um ein Wake-on-LAN vom PC
        debug("ESP: Wake-on-LAN fuer den TV")
        im_hintergrund(tv_wol)
    elif zeile.startswith("@FB "):
        neu = zeile[4:].strip() == "1"
        if neu != _esp_fb:
            log(f"ESP: Fernbedienung {'verbunden' if neu else 'getrennt'}")
        _esp_fb = neu


def esp_beobachten():
    """Liest die USB-Schnittstelle des ESP und fuehrt die gemeldeten Aktionen aus."""
    import termios
    global _esp_fb
    gemeldet = False
    while True:
        pfad = esp_tty()
        if not pfad:
            if not gemeldet:
                log("ESP: nicht gefunden - warte")
                gemeldet = True
            _esp_fb = None
            time.sleep(5)
            continue
        gemeldet = False
        try:
            fd = os.open(pfad, os.O_RDWR | os.O_NOCTTY)
        except OSError as e:
            log(f"ESP: {pfad} laesst sich nicht oeffnen ({e}) - neuer Versuch in 10 s")
            time.sleep(10)
            continue
        log(f"ESP: verbunden ({pfad})")
        try:
            # roh, ohne Echo; beim Oeffnen setzt Linux DTR -> der ESP weiss, dass wir zuhoeren
            attr = termios.tcgetattr(fd)
            attr[0] = attr[1] = attr[3] = 0
            attr[2] |= termios.CLOCAL | termios.CREAD
            attr[6][termios.VMIN], attr[6][termios.VTIME] = 1, 0
            termios.tcsetattr(fd, termios.TCSANOW, attr)
            rest = b""
            while True:
                daten = os.read(fd, 1024)
                if not daten:
                    break
                rest += daten
                *zeilen, rest = rest.split(b"\n")
                rest = rest[-4096:]
                for z in zeilen:
                    z = z.decode("utf-8", "replace").strip()
                    if z.startswith("@"):
                        esp_zeile(z)
        except OSError:
            pass                              # ESP abgesteckt oder neu gestartet
        finally:
            os.close(fd)
        log("ESP: Verbindung weg")
        _esp_fb = None
        time.sleep(2)


# --- Controller ---------------------------------------------------------------

class ControllerHandler:
    def __init__(self):
        self.modifier = code(CONTROLLER_MODIFIER)
        self.kombis = {code(k): v for k, v in CONTROLLER_KOMBIS.items()}
        self.gedrueckt = set()
        self.zuletzt = 0.0

    def reset(self):
        self.gedrueckt.clear()

    def handle(self, e):
        if e.type != code("EV_KEY"):
            return
        if e.value == 1:
            self.gedrueckt.add(e.code)
        elif e.value == 0:
            self.gedrueckt.discard(e.code)
            return
        else:
            return                            # Auto-Repeat
        if self.modifier not in self.gedrueckt:
            return
        jetzt = time.monotonic()
        if jetzt - self.zuletzt < CONTROLLER_ENTPRELLEN:
            return
        for taste, aktion in self.kombis.items():
            if taste in self.gedrueckt:
                log(f"Controller-Kombi: {aktion}")
                aktion_starten(aktion)
                self.zuletzt = jetzt
                self.gedrueckt.clear()
                break


def ist_controller(dev):
    return (CONTROLLER_NAME.lower() in dev.name.lower()
            and code(CONTROLLER_MODIFIER) in dev.capabilities().get(code("EV_KEY"), []))


def controller_beobachten():
    ev = evdev_modul()
    handler = ControllerHandler()
    while True:
        dev = None
        for pfad in ev.list_devices():
            try:
                d = ev.InputDevice(pfad)
            except OSError:
                continue
            try:
                if ist_controller(d):
                    dev = d
                    break
            except OSError:
                pass
            d.close()
        if dev is None:
            time.sleep(NEUSUCHE_SEKUNDEN)
            continue
        log(f"Verbunden (Controller): {dev.name} ({dev.path})")
        try:
            for e in dev.read_loop():
                try:
                    handler.handle(e)
                except Exception as ex:
                    log(f"Fehler beim Controller: {ex!r}")
        except OSError:
            log("Verbindung zum Controller verloren, suche neu ...")
        try:
            dev.close()
        except OSError:
            pass
        handler.reset()
        time.sleep(NEUSUCHE_SEKUNDEN)


# --- Steam-Downloads -----------------------------------------------------------

DL_TIMEOUT_MS = 2500        # so lange insgesamt auf Steams Antworten warten
DL_ITEMS_WAIT_MS = 600      # nach dem Overview noch so lange auf die Warteschlange
DL_GRACE_SECONDS = 20       # Luecke zwischen zwei Downloads ueberbruecken

_DL_PROBE_JS = """
(function() {
    return new Promise((resolve) => {
        let done = false, ov = null, items = null;
        let hOv = null, hIt = null, itemsTimer = null;
        const finish = (extra) => {
            if (done) return;
            done = true;
            clearTimeout(timer);
            if (itemsTimer) clearTimeout(itemsTimer);
            for (const h of [hOv, hIt]) {
                if (h && typeof h.unregister === 'function') {
                    try { h.unregister(); } catch (e) {}
                }
            }
            resolve(JSON.stringify(Object.assign({ overview: ov, items: items }, extra || {})));
        };
        const check = () => {
            if (ov && items) finish();
            else if (ov && !itemsTimer)
                itemsTimer = setTimeout(() => finish({ __items_timeout: true }), __ITEMS__);
        };
        const timer = setTimeout(() => finish({ __timeout: true }), __TIMEOUT__);
        try {
            hOv = SteamClient.Downloads.RegisterForDownloadOverview((d) => {
                // Steam meldet auch andere Rechner im Netz (remote_client_id != "0")
                if (d && d.remote_client_id !== undefined && String(d.remote_client_id) !== "0") return;
                ov = d; check();
            });
        } catch (e) { finish({ __error: String(e) }); return; }
        try {
            hIt = SteamClient.Downloads.RegisterForDownloadItems((isDownloading, list) => {
                items = Array.isArray(list) ? list : [];
                check();
            });
        } catch (e) {}
    });
})()
""".replace("__ITEMS__", str(DL_ITEMS_WAIT_MS)).replace("__TIMEOUT__", str(DL_TIMEOUT_MS))


def _int(wert, sonst=0):
    try:
        return int(float(wert))
    except (TypeError, ValueError):
        return sonst


def lokale_items(items):
    """Neuere Steam-Versionen liefern die Warteschlange je Rechner:
    [{remote_client_id, item_data: [...]}, ...] - hier nur die dieses Rechners."""
    if items is None:
        return None
    aus = []
    for it in items:
        if isinstance(it, dict) and "item_data" in it:
            if str(it.get("remote_client_id", "0")) == "0":
                aus.extend(it.get("item_data") or [])
        else:
            aus.append(it)
    return aus


def download_berechnen(overview, items, zustand, jetzt):
    """
    Reine Rechenfunktion. Liefert (ausgabe oder None, neuer_zustand oder None).
    PERCENT ist der Gesamtfortschritt der aktuellen "Runde" (nach Groesse
    gewichtet); fertige Downloads zaehlen weiter als 100 %, damit der Balken
    nicht zurueckspringt.
    """
    appid = _int(overview.get("update_appid", 0))
    status = overview.get("update_state", "") or ""
    aktuell = _int(overview.get("overall_percent_complete", -1), -1)
    pausiert = bool(overview.get("paused", False))
    eta = _int(overview.get("overall_estimated_time_remaining_sec", -1), -1)
    aktiv = bool(appid) and status not in ("", "None")

    warteschlange, fertig = {}, set()
    for it in items or []:
        if not isinstance(it, dict):
            continue
        iid = _int(it.get("appid", 0))
        if not iid:
            continue
        if it.get("completed"):
            fertig.add(iid)
        elif it.get("active") or it.get("queue_index", 0) >= 0:
            warteschlange[iid] = it           # nur echt eingereihte, keine geplanten Updates

    if not aktiv:
        # zwischen zwei Downloads meldet Steam kurz "nichts" -> kein falscher Fertig-Blitz
        if zustand and warteschlange and jetzt - zustand.get("last_active", 0) < DL_GRACE_SECONDS:
            return {"APPID": 0, "STATE": "Queued", "PERCENT": zustand.get("last_percent", 0),
                    "PERCENT_CURRENT": 0, "QUEUE": len(warteschlange), "PAUSED": 0,
                    "ETA": -1}, zustand
        return None, None

    if items is None:                          # aeltere Steam-Version: nur Overview
        return {"APPID": appid, "STATE": status, "PERCENT": aktuell,
                "PERCENT_CURRENT": aktuell, "QUEUE": 1, "PAUSED": int(pausiert),
                "ETA": eta}, None

    runde = dict(zustand["batch"]) if zustand else {}
    for iid, it in warteschlange.items():
        runde[iid] = max(_int(it.get("total_bytes", 0)), runde.get(iid, 0))
    runde.setdefault(appid, 0)

    summe, erledigt = 0, 0.0
    for iid in list(runde):
        gesamt = runde[iid]
        if iid in warteschlange:
            it = warteschlange[iid]
            gesamt = max(gesamt, _int(it.get("total_bytes", 0)))
            if iid == appid and aktuell >= 0:
                done = gesamt * aktuell / 100.0      # Steams eigene Zahl (wie in der UI)
            else:
                done = min(_int(it.get("downloaded_bytes", 0)), gesamt)
        elif iid in fertig or iid == appid:
            done = gesamt
        else:
            del runde[iid]                           # aus der Warteschlange entfernt
            continue
        summe += gesamt
        erledigt += done

    prozent = int(erledigt * 100 / summe) if summe > 0 else aktuell
    prozent = max(0, min(100, prozent))
    neu = {"batch": runde, "last_active": jetzt, "last_percent": prozent}
    return {"APPID": appid, "STATE": status, "PERCENT": prozent, "PERCENT_CURRENT": aktuell,
            "QUEUE": max(len(warteschlange), 1), "PAUSED": int(pausiert), "ETA": eta}, neu


class SteamDownloads:
    def __init__(self):
        self.zustand = None

    def abfragen(self):
        try:
            daten = json.loads(steam_evaluate(_DL_PROBE_JS, warten=True,
                                              timeout=DL_TIMEOUT_MS / 1000 + 3))
        except Exception as e:
            if WLED_DEBUG:
                log(f"[WLED] Steam nicht erreichbar: {e}")
            return None
        if "__error" in daten or not daten.get("overview"):
            return None
        if WLED_DEBUG and daten.get("items") is not None:
            for it in daten["items"]:
                log(f"[WLED] Queue: appid={it.get('appid')} completed={it.get('completed')} "
                    f"{it.get('downloaded_bytes')}/{it.get('total_bytes')} Bytes")
        aus, self.zustand = download_berechnen(daten["overview"], lokale_items(daten.get("items")),
                                               self.zustand, time.time())
        return aus


# --- WLED-Anzeige ----------------------------------------------------------------

def steam_bibliotheken():
    vdf = f"{STEAM_HOME}/.local/share/Steam/steamapps/libraryfolders.vdf"
    gefunden = []
    try:
        for m in re.finditer(r'^\s*"path"\s*"(.*)"\s*$', open(vdf).read(), re.M):
            gefunden.append(m.group(1) + "/steamapps")
    except OSError:
        pass
    return gefunden or [f"{STEAM_HOME}/.local/share/Steam/steamapps"]


def cpu_prozent():
    def lesen():
        with open("/proc/stat") as f:
            w = [int(x) for x in f.readline().split()[1:9]]
        return w[3] + w[4], sum(w)            # idle + iowait, gesamt
    i1, t1 = lesen()
    time.sleep(WLED_CPU_SAMPLE_SECONDS)
    i2, t2 = lesen()
    dt = t2 - t1
    return 0 if dt <= 0 else 100 * (dt - (i2 - i1)) // dt


def gpu_prozent():
    if shutil.which("nvidia-smi"):
        try:
            out = subprocess.run(["nvidia-smi", "--query-gpu=utilization.gpu",
                                  "--format=csv,noheader,nounits"],
                                 capture_output=True, text=True, timeout=3).stdout
            werte = re.sub(r"[^0-9]", "", out.splitlines()[0]) if out else ""
            if werte:
                return int(werte)
        except (OSError, subprocess.TimeoutExpired):
            pass
    for datei in sorted(glob.glob("/sys/class/drm/card*/device/gpu_busy_percent")):
        wert = re.sub(r"[^0-9]", "", sysfs_lesen(datei) or "")
        return int(wert) if wert else 0
    return 0


def speicher_frei_prozent(ordner):
    gesehen, frei, gesamt = set(), 0, 0
    for d in ordner:
        try:
            dev = os.stat(d).st_dev
            st = os.statvfs(d)
        except OSError:
            continue
        if dev in gesehen:
            continue
        gesehen.add(dev)
        frei += st.f_bavail * st.f_frsize
        gesamt += st.f_blocks * st.f_frsize
    return frei * 100 // gesamt if gesamt else 0


def keine_spiele():
    """AppIDs, die nicht als "Spiel laeuft" zaehlen."""
    ids = {str(x) for x in WLED_KEINE_SPIELE}
    if WLED_STARTER_SIND_KEINE_SPIELE:
        for eintrag in AKTIONEN.values():
            if eintrag and eintrag[0] == "starten":
                gid = int(eintrag[1])
                ids.add(str(gid >> 32) if gid >> 32 else str(gid))   # 64-Bit-ID -> AppId
    return ids


def laufende_appids():
    """Alle AppIDs laufender Apps (Steams 'reaper'-Prozesse mit AppId=...)."""
    ids = set()
    for datei in glob.glob("/proc/[0-9]*/cmdline"):
        try:
            with open(datei, "rb") as f:
                cmd = f.read().replace(b"\0", b" ").decode(errors="replace")
        except OSError:
            continue
        ids.update(re.findall(r"AppId=(\d+)", cmd))
    ids.discard("0")
    return ids


def laufendes_spiel():
    """AppID des laufenden Spiels, sonst '0' (Apps aus keine_spiele() zaehlen nicht)."""
    ids = laufende_appids()
    if WLED_DEBUG:
        log(f"[WLED] Laufende AppIDs: {' '.join(sorted(ids))}")
    ignorieren = keine_spiele()
    for appid in sorted(ids):
        if appid not in ignorieren:
            return appid
    return "0"


_DL_ROH_JS = r"""
(function() {
  return new Promise((resolve) => {
    const out = { api: null, ov: [], items: [], stores: {} };
    const flach = (o, t = 0) => {
      if (o === null || typeof o !== "object") return o;
      if (t > 4) return "...";
      if (Array.isArray(o)) return o.slice(0, 6).map(x => flach(x, t + 1));
      if (typeof o.toObject === "function") { try { return flach(o.toObject(), t + 1); } catch (e) {} }
      const r = {};
      for (const k of Object.getOwnPropertyNames(o)) {
        try { const v = o[k]; if (typeof v !== "function") r[k] = flach(v, t + 1); } catch (e) {}
      }
      const proto = Object.getPrototypeOf(o);
      if (proto && proto !== Object.prototype) {
        r.__klasse = (proto.constructor && proto.constructor.name) || "?";
        r.__methoden = Object.getOwnPropertyNames(proto).slice(0, 40);
      }
      return r;
    };
    try { out.api = Object.keys(SteamClient.Downloads); } catch (e) { out.api = String(e); }
    let h1 = null, h2 = null;
    try { h1 = SteamClient.Downloads.RegisterForDownloadOverview(d => out.ov.push(flach(d))); }
    catch (e) { out.ov.push("Fehler: " + e); }
    try { h2 = SteamClient.Downloads.RegisterForDownloadItems((a, l) =>
            out.items.push({ isDownloading: a, list: flach(l) })); }
    catch (e) { out.items.push("Fehler: " + e); }
    for (const name of ["downloadsStore", "g_DownloadsStore", "DownloadsStore"]) {
      try { if (typeof window[name] !== "undefined" && window[name])
              out.stores[name] = flach(window[name], 2); } catch (e) {}
    }
    setTimeout(() => {
      for (const h of [h1, h2]) { try { h && h.unregister && h.unregister(); } catch (e) {} }
      resolve(JSON.stringify(out));
    }, 4000);
  });
})()
"""


def download_rohdaten():
    """Fuer 'heimkino.py download roh': alles, was Steam zu Downloads liefert, in eine Datei."""
    datei = "/tmp/steam-download-roh.json"
    print("Lausche 4 s auf Steams Download-Meldungen ...")
    try:
        roh = json.loads(steam_evaluate(_DL_ROH_JS, warten=True, timeout=10))
    except Exception as e:
        print(f"FEHLER: {e!r}")
        return
    with open(datei, "w") as f:
        json.dump(roh, f, indent=1, ensure_ascii=False)
    print(f"Funktionen von SteamClient.Downloads: {roh.get('api')}")
    print(f"Overview-Meldungen: {len(roh.get('ov', []))}, "
          f"Warteschlangen-Meldungen: {len(roh.get('items', []))}, "
          f"Stores gefunden: {list(roh.get('stores', {})) or '-'}")
    print(f"Alles gespeichert in {datei} - bitte den Inhalt schicken.")


def download_diagnose():
    """Fuer 'heimkino.py download': zeigt, was die WLED-Anzeige sieht und warum."""
    print("Steam-Abfrage:")
    try:
        roh = json.loads(steam_evaluate(_DL_PROBE_JS, warten=True,
                                        timeout=DL_TIMEOUT_MS / 1000 + 3))
    except Exception as e:
        print(f"  FEHLER: {e!r}")
        print("  -> CEF-Fernwartung an? (~/.steam/steam/.cef-enable-remote-debugging,"
              " Steam neu starten)")
        return
    for k in ("__error", "__timeout", "__items_timeout"):
        if k in roh:
            print(f"  Hinweis: {k} {roh[k]}")
    ov = roh.get("overview") or {}
    print(f"  Overview: appid={ov.get('update_appid')} state={ov.get('update_state')!r} "
          f"prozent={ov.get('overall_percent_complete')} paused={ov.get('paused')}")
    items = lokale_items(roh.get("items"))
    print(f"  Warteschlange: {'nicht verfuegbar' if items is None else len(items)}")
    for it in items or []:
        print(f"    appid={it.get('appid')} aktiv={it.get('active')} "
              f"fertig={it.get('completed')} platz={it.get('queue_index')}")
    info, _ = download_berechnen(ov, items, None, time.time()) if ov else (None, None)
    print(f"  Ergebnis: {info if info else 'kein Download aktiv'}")

    ids, ign = laufende_appids(), keine_spiele()
    print("\nLaufende Apps (AppId):")
    for i in sorted(ids):
        print(f"  {i}{'   (zaehlt nicht als Spiel)' if i in ign else '   <- zaehlt als SPIEL'}")
    if not ids:
        print("  keine")
    spiel = any(i not in ign for i in ids)
    print("\nDie Leiste zeigt jetzt: ", end="")
    if not info or _int(info["PERCENT"], -1) < 0:
        print("Leerlauf (kein Download)")
    elif spiel:
        print("Mini-Anzeige auf 3 Segmenten (ein Spiel laeuft) - bis 10 % pulsiert nur "
              "die Power-LED. Soll die App nicht als Spiel zaehlen: AppId in "
              "WLED_KEINE_SPIELE eintragen.")
    else:
        print(f"Download-Balken ({info['PERCENT']} %)")
    if boottime() < _atmen_bis:
        print("(Hinweis: Power-LED atmet gerade)")


_wled = None                 # laufende WLED-Anzeige im Dienst (fuer power_atmen)
_atmen_bis = 0.0             # bis dahin atmet die Power-LED (CLOCK_BOOTTIME)


def boottime():
    """Uhr, die auch waehrend des Ruhezustands weiterlaeuft."""
    return time.clock_gettime(time.CLOCK_BOOTTIME)


_atmen_farbe = None


def power_atmen(sekunden=60, farbe=None):
    """Power-LED atmen lassen, bis der PC schlaeft (oder hoechstens 'sekunden')."""
    global _atmen_bis, _atmen_farbe
    _atmen_bis, _atmen_farbe = boottime() + sekunden, farbe
    if _wled is not None:
        _wled.senden([])                      # sofort, nicht erst in der naechsten Runde


_versatz = None
_versatz_lock = threading.Lock()


def aufwachen_erkennen():
    """True genau einmal nach jedem Aufwachen (BOOTTIME laeuft im Ruhezustand
    weiter, monotonic nicht). Wird vor jedem WLED-Senden und jede Sekunde gefragt."""
    global _versatz
    with _versatz_lock:
        neu = boottime() - time.monotonic()
        alt, _versatz = _versatz, neu
        return alt is not None and neu - alt > 5


def nach_dem_aufwachen():
    """Atmen vom Einschlafen beenden und die Leiste neu aufbauen. TV an macht der
    Ruhezustand-Teil; wecken duerfen nur der ESP (Tasten mit "weckt") und der Controller."""
    global _atmen_bis
    log("PC ist aufgewacht")
    _atmen_bis = 0.0
    if _wled is not None:
        _wled.neu_aufbauen = True
        _wled.erreichbar = False              # Segmente neu anlegen


def wled_post(daten):
    req = urllib.request.Request(f"http://{WLED_IP}/json/state",
                                 data=json.dumps(daten).encode(), method="POST",
                                 headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=2):
            return True
    except Exception:
        return False


def wled_schlafen():
    """Kurz vor dem Ruhezustand: Leiste aus bzw. Power-LED wieder ruhig."""
    if not WLED_AKTIV:
        return
    if WLED_AUS_BEIM_SUSPEND:
        wled_post({"on": False})
    else:
        wled_post({"seg": [{"id": WLED_SEGMENT_ORDER[0], "on": True, "fx": 0,
                            "bri": WLED_SEGMENT_BRIGHTNESS,
                            "col": [list(WLED_COLOR_POWER)]}]})


def power_farbe():
    """Farbe der Power-LED: anders, solange die Fernbedienung verbunden ist."""
    return WLED_COLOR_POWER_FB if _esp_fb else WLED_COLOR_POWER


def _drittel(prozent):
    return max(0, min(3, prozent * 3 // 100))


class WledAnzeige:
    def __init__(self):
        self.downloads = SteamDownloads()
        self.ordner = WLED_STEAMAPPS_DIRS or steam_bibliotheken()
        self.erreichbar = False
        self.neu_aufbauen = False

    # --- Senden ---
    def _post(self, daten):
        return wled_post(daten)

    def _layout(self):
        """Legt die Segmente an (beim Start und wenn die WLED wieder erreichbar ist)."""
        n = WLED_LEDS_PRO_SEGMENT
        segs = []
        for i in range(WLED_SEGMENT_COUNT):
            an = i == WLED_SEGMENT_ORDER[0]
            segs.append({"id": i, "start": i * n, "stop": (i + 1) * n, "grp": 1, "spc": 0,
                         "of": 0, "on": an, "frz": False, "bri": WLED_SEGMENT_BRIGHTNESS,
                         "col": [list(power_farbe() if an else (0, 0, 0)), [0, 0, 0], [0, 0, 0]],
                         "fx": 0, "sx": 128, "ix": 128, "pal": 0, "rev": False, "mi": False,
                         "sel": an})
        segs += [{"id": i, "stop": 0} for i in range(WLED_SEGMENT_COUNT, 32)]   # Rest loeschen
        return {"on": True, "bri": 255, "transition": 0, "bs": 0,
                "mainseg": WLED_SEGMENT_ORDER[0], "seg": segs}

    def senden(self, segs):
        if aufwachen_erkennen():              # vor allem anderen: nichts Altes zeigen
            nach_dem_aufwachen()
        if not self.erreichbar:
            if not self._post(self._layout()):
                return
            self.erreichbar = True
            log(f"WLED {WLED_IP} erreichbar - Segmente angelegt")
        if boottime() < _atmen_bis:
            # Ruhezustand laeuft: Power-LED atmet, egal was gerade angezeigt wird
            sid = WLED_SEGMENT_ORDER[0]
            segs = [x for x in segs if x["id"] != sid] + [self.seg(
                sid, _atmen_farbe or power_farbe(), bri=WLED_SCHLAF_BRIGHTNESS, fx=2,
                sx=WLED_SCHLAF_PULSE_SPEED)]
        if not self._post({"on": True, "seg": segs}):
            self.erreichbar = False

    @staticmethod
    def seg(sid, farbe=None, bri=None, fx=0, sx=None):
        s = {"id": sid, "on": farbe is not None, "bri": bri or WLED_SEGMENT_BRIGHTNESS,
             "col": [list(farbe or (0, 0, 0))], "fx": fx}
        if sx is not None:
            s["sx"] = sx
        return s

    # --- Bausteine ---
    def balken(self, anzahl, farbe):
        """Fuellt anzahl Segmente entlang WLED_SEGMENT_ORDER."""
        self.senden([self.seg(sid, farbe if pos < anzahl else None)
                     for pos, sid in enumerate(WLED_SEGMENT_ORDER)])

    def cpu_gpu_speicher(self):
        cpu, gpu = cpu_prozent(), gpu_prozent()
        frei = speicher_frei_prozent(self.ordner)
        frei_segs = _drittel(frei)
        if cpu < WLED_BOTH_IDLE_THRESHOLD_PERCENT and gpu < WLED_BOTH_IDLE_THRESHOLD_PERCENT:
            gpu_segs = cpu_segs = 0
        else:
            gpu_segs, cpu_segs = _drittel(gpu), _drittel(cpu)
        if WLED_DEBUG:
            log(f"[WLED] CPU={cpu}% ({cpu_segs}/3) GPU={gpu}% ({gpu_segs}/3) frei={frei}% ({frei_segs}/3)")
        segs = []
        for i, sid in enumerate(WLED_CPU_GPU_SEGMENT_ORDER):
            r = WLED_GPU_INTENSITY if i < gpu_segs else 0
            b = WLED_CPU_INTENSITY if i < cpu_segs else 0
            segs.append(self.seg(sid, (r, 0, b) if (r or b) else None))
        for i, sid in enumerate(WLED_DISK_SEGMENT_ORDER):
            segs.append(self.seg(sid, WLED_COLOR_DISK if i < frei_segs else WLED_COLOR_DISK_USED))
        return segs

    def mini_fortschritt(self, prozent):
        """3 Segmente je Cyan->Blau->Lila (wie ein Kilometerzaehler), ~10 %-Schritte."""
        o = WLED_GAME_DOWNLOAD_SEGMENT_ORDER
        if prozent <= 10:
            # noch keine Stufe erreicht -> erstes Segment pulsiert ("Breathe", fx=2)
            return [self.seg(o[0], WLED_COLOR_MINI_STEP1, bri=WLED_PULSE_SEGMENT_BRIGHTNESS,
                             fx=2, sx=WLED_MINI_PULSE_SPEED),
                    self.seg(o[1]), self.seg(o[2])]
        stufe = min(prozent * 10 // 100 - 1, 8)
        volle, rest = stufe // 3, stufe % 3
        farben = (WLED_COLOR_MINI_STEP1, WLED_COLOR_MINI_STEP2, WLED_COLOR_MINI_STEP3)
        segs = []
        for pos, sid in enumerate(o):
            if pos < volle:
                segs.append(self.seg(sid, WLED_COLOR_MINI_STEP3))
            elif pos == volle:
                segs.append(self.seg(sid, farben[rest]))
            else:
                segs.append(self.seg(sid))
        return segs

    def leerlauf(self):
        farbe = power_farbe()
        power = [self.seg(sid, farbe if sid == WLED_SEGMENT_ORDER[0] else None)
                 for sid in WLED_GAME_DOWNLOAD_SEGMENT_ORDER]
        self.senden(self.cpu_gpu_speicher() + power)

    def spiel_download(self, prozent):
        self.senden(self.cpu_gpu_speicher() + self.mini_fortschritt(prozent))

    # --- Hauptschleife ---
    def lauf(self):
        log(f"WLED-Anzeige gestartet, Bibliotheken: {', '.join(self.ordner)}")
        letzter = ""
        atmet = False
        while True:
            if self.neu_aufbauen:             # nach dem Aufwachen
                self.neu_aufbauen = False
                letzter = ""
            # Atmen vorbei (Ruhezustand kam nicht)? Dann normale Anzeige neu senden
            if atmet and boottime() >= _atmen_bis:
                letzter = ""
            atmet = boottime() < _atmen_bis
            info = self.downloads.abfragen()
            prozent = _int(info["PERCENT"], -1) if info else -1
            pausiert = bool(info and info["PAUSED"])
            if WLED_DEBUG and info:
                log(f"[WLED] Steam: {info}")
            if prozent < 0:
                if letzter.startswith(("dl_", "paused_", "gamedl_")):
                    self.balken(WLED_SEGMENT_COUNT, WLED_COLOR_DONE)   # fertig -> gruener Blitz
                    time.sleep(3)
                if WLED_IDLE_EXTRAS:
                    self.leerlauf()           # jedes Mal: CPU/GPU aendern sich staendig
                    letzter = "idle"
                else:
                    farbe = power_farbe()
                    if letzter != f"idle{farbe}":
                        self.balken(1, farbe)
                    letzter = f"idle{farbe}"
            elif laufendes_spiel() != "0":
                self.spiel_download(prozent)  # Spiel laeuft: Mini-Anzeige statt Balken
                letzter = f"gamedl_{prozent}"
            else:
                aktiv = max(1, prozent * WLED_SEGMENT_COUNT // 100)
                schluessel = f"{'paused' if pausiert else 'dl'}_{aktiv}"
                if schluessel != letzter:
                    self.balken(aktiv, WLED_COLOR_PAUSED if pausiert else WLED_COLOR_PROGRESS)
                    letzter = schluessel
            time.sleep(WLED_POLL_INTERVAL)


# --- Dienst und Ruhezustand ----------------------------------------------------

def avr_zustand():
    """(an, eingang) des Denon: an = True/False/None (unbekannt), eingang z.B. 'SIAUX1'."""
    try:
        pw = avr_senden("PW?", erwarte="PW")
        si = avr_senden("SI?", erwarte="SI")
    except OSError:
        return None, None
    return {"PWON": True, "PWSTANDBY": False}.get(pw), si


def aufwachen_beobachten():
    aufwachen_erkennen()                      # Ausgangswert merken
    while True:
        time.sleep(1)
        if aufwachen_erkennen():
            nach_dem_aufwachen()


def dienst():
    global _ui, _wled
    if not ist_root():
        log("Hinweis: ohne root fehlen evtl. Rechte (uinput, Eingabegeraete, hwdb)")
    alte_hwdb_entfernen()
    try:
        evdev_modul()
        evdev_da = True
    except ImportError:
        log("python-evdev fehlt - Controller-Kombis und Tasten-Aktionen sind deaktiviert")
        evdev_da = False
    if evdev_da:
        _ui = virtuelle_tastatur()
        dauerlauf(controller_beobachten)
    if ESP_AKTIV:
        dauerlauf(esp_beobachten)
    if WLED_AKTIV:
        _wled = WledAnzeige()
        dauerlauf(_wled.lauf)
    dauerlauf(aufwachen_beobachten)
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


def schlaf(phase):
    if phase == "pre":
        if BT_WECKEN:
            bt_wecken_setzen()
        threads = []
        if ESP_SCHALTET_TV:
            log("TV und Denon schaltet der ESP")
        elif stempel_alter("nur-pc") < 180 and stempel_zeit("nur-pc") > stempel_zeit("aus-erzwungen"):
            log("Nur der PC schlaeft (Switch laeuft) - TV und Denon bleiben an")
        elif stempel_alter("aus-erzwungen") < 180:
            # "TV aus + Ruhezustand": letzte Kontrolle, Switch und Denon egal
            log("Ausschalten wurde angefordert - pruefe TV ohne Switch-Abfrage")
            threads.append(im_hintergrund(tv_aus, switch_pruefen=False, beim_suspend=True))
        elif TV_AUS_BEIM_SUSPEND and stempel_alter("tv-aus") < 60:
            # gerade erst ausgeschaltet - trotzdem nachsehen (koennte wieder an sein),
            # aber ohne Switch-Abfrage und ohne den Denon umzuschalten
            log("TV wurde gerade erst ausgeschaltet - pruefe nur, ob er aus ist")
            threads.append(im_hintergrund(tv_aus, switch_pruefen=False, beim_suspend=True))
        elif TV_AUS_BEIM_SUSPEND:
            threads.append(im_hintergrund(tv_aus, switch_pruefen=True, beim_suspend=True))
        if BT_RUHIG:
            threads.append(im_hintergrund(bt_beruhigen))
        for t in threads:
            t.join()
        wled_schlafen()
        log("Vor dem Ruhezustand: fertig")
    elif phase == "post":
        for mac, *_ in BT_RUHIG:              # Sicherheitsnetz, falls mittendrin abgebrochen
            btctl("unblock", mac)
        log(f"Aufgewacht (Wakeup-IRQ: {sysfs_lesen('/sys/power/pm_wakeup_irq') or '?'})")
        if BT_WECKEN:
            bt_wecken_setzen()
        if TV_AN_NACH_RESUME and not ESP_SCHALTET_TV:
            tv_an()
    else:
        sys.exit("Aufruf: schlaf pre|post")


# --- Einrichten, Aufraeumen, Pruefen -------------------------------------------

UNIT_DIENST_TEXT = """[Unit]
Description=heimkino: Aktionen vom ESP, Controller, WLED
After=bluetooth.target network.target

[Service]
ExecStart={python} {skript} dienst
Environment=PYTHONUNBUFFERED=1
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
"""

UNIT_SCHLAF_TEXT = """[Unit]
Description=heimkino: TV aus/an, Bluetooth beruhigen beim Ruhezustand
Before=sleep.target
StopWhenUnneeded=yes

[Service]
Type=oneshot
RemainAfterExit=yes
Environment=PYTHONUNBUFFERED=1
ExecStart={python} {skript} schlaf pre
ExecStop={python} {skript} schlaf post
TimeoutStartSec=90
TimeoutStopSec=150

[Install]
WantedBy=sleep.target
"""

ALTE_NAMEN = ("combo-watcher", "remote-quiet", "tv-suspend", "tv-always_off",
              "wled-steam-status", "steam_download_status", "remote-disconnect",
              "bluetooth-wakeup-fix")


def alte_reste():
    """Findet Dienste und Dateien der alten Einzel-Skripte."""
    reste = []

    def units(ordner, art):
        for pfad in sorted(glob.glob(ordner + "/*.service") + glob.glob(ordner + "/*.timer")):
            name = os.path.basename(pfad)
            if name in (DIENST, SCHLAF_DIENST):
                continue
            try:
                inhalt = open(pfad).read()
            except OSError:
                continue
            if any(a in inhalt or a in name for a in ALTE_NAMEN):
                reste.append((art, pfad))

    units(UNIT_DIR, "System-Dienst")
    units(f"{STEAM_HOME}/.config/systemd/user", "Benutzer-Dienst")
    for pfad in ("/etc/systemd/system-sleep/bluetooth-wakeup-fix.sh",
                 "/etc/udev/rules.d/99-bluetooth-nosuspend.rules"):
        if os.path.lexists(pfad):
            reste.append(("Datei", pfad))
    # alte Tastenbelegungen der Fernbedienungen (hwdb oder udev-Regeln)
    for pfad in sorted(glob.glob("/etc/udev/hwdb.d/*") + glob.glob("/etc/udev/rules.d/*")):
        if pfad in (HWDB_DATEI, UDEV_REGEL):
            continue
        inhalt = sysfs_lesen(pfad) or ""
        if "COMBO_REMOTE" in inhalt or "KEYBOARD_KEY" in inhalt:
            reste.append(("Datei", pfad))
    for pfad in glob.glob(UNIT_DIR + "/*.wants/remote-disconnect.service"):
        reste.append(("Link", pfad))
    return reste


def aufraeumen(reste):
    sicherung = os.path.join(os.path.dirname(SKRIPT), "alt-" + time.strftime("%Y%m%d-%H%M%S"))
    os.makedirs(sicherung)
    for i, (art, pfad) in enumerate(reste):
        name = os.path.basename(pfad)
        inhalt = sysfs_lesen(pfad) or ""
        # Dienste am Ruhezustand nicht stoppen - deren ExecStop wuerde z.B. den TV einschalten
        stoppen = "sleep.target" not in inhalt
        if art == "System-Dienst":
            subprocess.run(["systemctl", "disable", name])
            if stoppen:
                subprocess.run(["systemctl", "stop", name])
        elif art == "Benutzer-Dienst":
            benutzer_systemctl("disable", name)
            if stoppen:
                benutzer_systemctl("stop", name)
        if os.path.lexists(pfad):
            shutil.move(pfad, os.path.join(sicherung, f"{i:02d}-{name}"))
        log(f"  abgeschaltet/verschoben: {pfad}")
    subprocess.run(["systemctl", "daemon-reload"])
    benutzer_systemctl("daemon-reload")
    pw = pwd.getpwnam(STEAM_USER)
    for wurzel, ordner, dateien in os.walk(sicherung):
        for n in [wurzel] + [os.path.join(wurzel, d) for d in dateien]:
            try:
                os.lchown(n, pw.pw_uid, pw.pw_gid)
            except OSError:
                pass
    log(f"  Sicherung der alten Dateien: {sicherung}")


def einrichten():
    if not ist_root():
        sys.exit(f"Bitte als root: sudo python3 {SKRIPT} einrichten")

    log("=== 1. Alte Einzel-Dienste und -Dateien ===")
    reste = alte_reste()
    if not reste:
        log("  nichts gefunden")
    else:
        for art, pfad in reste:
            log(f"  {art}: {pfad}")
            for zeile in (sysfs_lesen(pfad) or "").splitlines():
                if zeile.startswith(("ExecStart", "Environment", "User=")):
                    log(f"      {zeile}")
        antwort = input("\nDiese abschalten und in einen Sicherungsordner verschieben? [j/N] ")
        if antwort.strip().lower() in ("j", "ja", "y", "yes"):
            aufraeumen(reste)
        else:
            log("  Uebersprungen - ACHTUNG: dann laufen alt und neu doppelt!")

    log("\n=== 2. python-evdev ===")
    try:
        evdev_modul()
        log(f"  ok ({sys.executable})")
    except ImportError:
        log(f"  FEHLT fuer {sys.executable} - Controller-Kombis laufen dann nicht.")
        log("  Im alten combo-watcher-Dienst nachsehen (ExecStart oben), welches python")
        log("  dort benutzt wurde, und dieses Skript damit einrichten.")

    log("\n=== 3. Bluetooth-Adapter darf wecken ===")
    usb, pcis = bt_adapter_pfade()
    if not usb:
        log(f"  Adapter '{BT_ADAPTER}' nicht gefunden - BT_ADAPTER pruefen (hci0 oder lsusb-ID)")
    else:
        vid, pid = sysfs_lesen(usb + "/idVendor"), sysfs_lesen(usb + "/idProduct")
        with open(UDEV_REGEL, "w") as f:
            f.write("# erzeugt von heimkino.py - verhindert Autosuspend des BT-Adapters\n"
                    f'ACTION=="add", SUBSYSTEM=="usb", ATTR{{idVendor}}=="{vid}", '
                    f'ATTR{{idProduct}}=="{pid}", ATTR{{power/control}}="on", '
                    'ATTR{power/wakeup}="enabled"\n')
        subprocess.run(["udevadm", "control", "--reload-rules"])
        log(f"  Adapter {vid}:{pid} unter {usb}")
        log(f"  PCI-Kette: {', '.join(os.path.basename(p) for p in pcis) or '-'}")
        log(f"  udev-Regel: {UDEV_REGEL}")
        bt_wecken_setzen()

    log("\n=== 4. Alte Tastenbelegung ===")
    alte_hwdb_entfernen()
    log("  keine (mehr) vorhanden")

    log("\n=== 5. systemd-Dienste ===")
    werte = {"python": sys.executable, "skript": SKRIPT}
    for name, text in ((DIENST, UNIT_DIENST_TEXT), (SCHLAF_DIENST, UNIT_SCHLAF_TEXT)):
        with open(f"{UNIT_DIR}/{name}", "w") as f:
            f.write(text.format(**werte))
        log(f"  {UNIT_DIR}/{name}")
    subprocess.run(["systemctl", "daemon-reload"])
    subprocess.run(["systemctl", "enable", SCHLAF_DIENST])
    subprocess.run(["systemctl", "enable", DIENST])
    subprocess.run(["systemctl", "restart", DIENST])

    log("\n=== Fertig ===")
    log(f"Kontrolle:   python3 {SKRIPT} pruefen")
    log("Log:         journalctl -b -u heimkino -u heimkino-schlaf")
    log("Testen:      sudo systemctl suspend  -> eine Weile warten -> per Controller wecken")


def pruefen():
    def ok(t):
        log(f"  [OK]      {t}")

    def schlecht(t):
        log(f"  [PRUEFEN] {t}")

    def systemctl(*args):
        return subprocess.run(["systemctl", *args], capture_output=True, text=True).stdout.strip()

    log("=== Dienste ===")
    for unit, soll_aktiv in ((DIENST, True), (SCHLAF_DIENST, False)):
        an, laeuft = systemctl("is-enabled", unit), systemctl("is-active", unit)
        text = f"{unit}: {an}, {laeuft}"
        (ok if an == "enabled" and (laeuft == "active" or not soll_aktiv) else schlecht)(text)

    log("\n=== Reste der alten Einrichtung ===")
    reste = alte_reste()
    for art, pfad in reste:
        schlecht(f"{art}: {pfad}  ->  sudo python3 {SKRIPT} einrichten")
    if not reste:
        ok("keine")

    log("\n=== Schlafmodus (aktiver Wert in [Klammern]) ===")
    log(f"  {sysfs_lesen('/sys/power/mem_sleep')}")

    log("\n=== Bluetooth-Adapter ===")
    usb, pcis = bt_adapter_pfade()
    if not usb:
        schlecht(f"Adapter '{BT_ADAPTER}' nicht gefunden")
    for pfad in ([usb] if usb else []) + pcis:
        for datei, soll in (("wakeup", "enabled"), ("control", "on")):
            wert = sysfs_lesen(f"{pfad}/power/{datei}")
            if wert is not None:
                (ok if wert == soll else schlecht)(f"{os.path.basename(pfad)} {datei} = {wert}")
    acpi = sysfs_lesen("/proc/acpi/wakeup") or ""
    for pfad in pcis:
        adr = os.path.basename(pfad)
        zeile = next((z for z in acpi.splitlines() if f"pci:{adr}" in z), None)
        if zeile is None:
            log(f"  {adr}: kein ACPI-Eintrag (normal fuer Zwischenstationen)")
        else:
            (ok if "*enabled" in zeile else schlecht)(" ".join(zeile.split()))

    log("\n=== Heimkino-ESP ===")
    if not ESP_AKTIV:
        log("  aus (ESP_AKTIV = False)")
    elif esp_tty():
        ok(f"USB-Schnittstelle {esp_tty()}")
    else:
        schlecht("nicht gefunden - ESP eingesteckt?")
    if os.path.exists(HWDB_DATEI):
        schlecht(f"alte Tastenbelegung {HWDB_DATEI} -> sudo systemctl restart heimkino")

    log("\n=== Bluetooth-Geraete ===")
    powered = re.search(r"Powered: \w+", btctl("show"))
    log(f"  Adapter {powered.group(0) if powered else 'nicht gefunden'}")
    for zeile in btctl("devices").splitlines():
        teile = zeile.split(" ", 2)
        if len(teile) < 3 or teile[0] != "Device":
            continue
        log(f"  {teile[2]} ({teile[1]})")
        for z in btctl("info", teile[1]).splitlines():
            if re.search(r"Paired|Bonded|Trusted|Connected|WakeAllowed", z):
                log(f"      {z.strip()}")

    log("\n=== Netzwerk ===")
    for name, ip in (("Router", GATEWAY), ("TV", TV_IP), ("Denon", AVR_IP),
                     ("Switch-Dock", SWITCH_IP), ("WLED", WLED_IP if WLED_AKTIV else None)):
        if ip:
            log(f"  {name:12s} {ip:16s} {'erreichbar' if ping(ip) else 'nicht erreichbar'}")
    log(f"  TV-Status: {tv_status()}")
    try:
        steam_evaluate("1")
        ok("Steam-CEF-Fernwartung erreichbar")
    except Exception as e:
        schlecht(f"Steam-CEF-Fernwartung: {e}")


# --- Befehlszeile ------------------------------------------------------------------

def main():
    a = sys.argv[1:]
    befehl = a[0] if a else ""
    if befehl == "dienst":
        dienst()
    elif befehl == "schlaf" and len(a) > 1:
        schlaf(a[1])
    elif befehl == "einrichten":
        einrichten()
    elif befehl == "pruefen":
        pruefen()
    elif befehl == "tv" and len(a) > 1:
        if a[1] == "an":
            sys.exit(0 if tv_an() else 1)
        elif a[1] == "aus":
            tv_aus(switch_pruefen=False)
        elif a[1] == "aus-auto":
            tv_aus(switch_pruefen=True)
        elif a[1] == "status":
            print(tv_status())
        elif a[1] == "koppeln":
            tv_koppeln()
        else:
            sys.exit("Aufruf: tv an|aus|aus-auto|status|koppeln")
    elif befehl == "avr" and len(a) > 1:
        cmd = a[1]
        antwort = avr_senden(cmd, erwarte=cmd.rstrip("?")[:2] if cmd.endswith("?") else None)
        if antwort:
            print(antwort)
    elif befehl == "aktion" and len(a) > 1:
        aktion_ausfuehren(a[1])
    elif befehl == "download":
        download_rohdaten() if a[1:2] == ["roh"] else download_diagnose()
    elif befehl == "wled":
        WledAnzeige().lauf()
    elif befehl == "bt-test" and len(a) > 1:
        bt_test(a[1])
    else:
        print(__doc__)
        sys.exit(1)


if __name__ == "__main__":
    main()
