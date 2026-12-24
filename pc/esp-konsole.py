#!/usr/bin/env python3
"""
esp-konsole.py - serielle Konsole zum Heimkino-ESP (nur Python-Standardbibliothek)

  python3 esp-konsole.py                  Konsole oeffnen
                                          (Beenden: exit + Enter, Strg+C, Strg+D oder Strg+Q)
  sudo python3 esp-konsole.py wecken      dem ESP erlauben, den PC zu wecken
                                          (USB-Geraet + Controller davor), danach Konsole

Ausgaben werden zusaetzlich in esp-konsole.log mitgeschrieben.
"""
import glob
import os
import re
import select
import sys
import termios
import time
import tty

VID, PID = "303a", "4011"
LOGDATEI = os.path.join(os.path.dirname(os.path.abspath(__file__)), "esp-konsole.log")


def lesen(pfad):
    try:
        with open(pfad) as f:
            return f.read().strip()
    except OSError:
        return None


def usb_geraet():
    for d in glob.glob("/sys/bus/usb/devices/*"):
        if lesen(d + "/idVendor") == VID and lesen(d + "/idProduct") == PID:
            return os.path.realpath(d)
    return None


def finde_tty():
    for t in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        geraet = os.path.realpath(t + "/device")
        while geraet.startswith("/sys/devices") and not os.path.exists(geraet + "/idVendor"):
            geraet = os.path.dirname(geraet)
        if lesen(geraet + "/idVendor") == VID and lesen(geraet + "/idProduct") == PID:
            return "/dev/" + os.path.basename(t)
    return None


def wecken_erlauben():
    if os.geteuid() != 0:
        sys.exit("Dafuer root noetig: sudo python3 esp-konsole.py wecken")
    usb = usb_geraet()
    if not usb:
        sys.exit("Heimkino-ESP nicht gefunden - eingesteckt und Test-Firmware drauf?")
    # das Geraet selbst, alle USB-Hubs und PCI-Stationen davor
    pfade, teile = [], usb.split("/")
    for i in range(3, len(teile) + 1):
        p = "/".join(teile[:i])
        if os.path.exists(p + "/power/wakeup"):
            pfade.append(p)
    for p in pfade:
        try:
            with open(p + "/power/wakeup", "w") as f:
                f.write("enabled")
            print(f"  wakeup=enabled  {p}")
        except OSError as e:
            print(f"  FEHLER {p}: {e}")
    acpi = lesen("/proc/acpi/wakeup") or ""
    for p in pfade:
        adr = os.path.basename(p)
        if re.match(r"^[0-9a-f]{4}:", adr):
            zeile = next((z for z in acpi.splitlines() if f"pci:{adr}" in z), None)
            if zeile:
                print(f"  ACPI: {' '.join(zeile.split())}")
    print("Hinweis: gilt bis zum naechsten Neustart oder Ab-/Anstecken.\n")


def konsole():
    pfad = finde_tty()
    while not pfad:
        print("Warte auf den Heimkino-ESP ... (Strg+C bricht ab)")
        time.sleep(2)
        pfad = finde_tty()
    print(f"Verbunden mit {pfad} - Beenden mit 'exit' + Enter oder Strg+C/D/Q"
          f"  (Mitschnitt: {LOGDATEI})")
    fd = os.open(pfad, os.O_RDWR | os.O_NOCTTY)
    attr = termios.tcgetattr(fd)
    tty.setraw(fd)
    alt = termios.tcgetattr(sys.stdin)
    tty.setraw(sys.stdin)
    log = open(LOGDATEI, "a")
    beendet = False
    zeile = b""                               # bisher getippt, fuer "exit"
    try:
        os.write(fd, b"\r")
        while True:
            bereit, _, _ = select.select([sys.stdin, fd], [], [])
            if sys.stdin in bereit:
                daten = os.read(sys.stdin.fileno(), 64)
                # Strg+C, Strg+D, Strg+Q, Strg+] beenden
                if any(b in daten for b in (b"\x03", b"\x04", b"\x11", b"\x1d")):
                    if zeile:
                        os.write(fd, b"\b" * len(zeile))   # halbe Zeile beim ESP loeschen
                    beendet = True
                    break
                for i in range(len(daten)):
                    c = daten[i:i + 1]
                    if c in (b"\r", b"\n"):
                        if zeile.strip().lower() in (b"exit", b"quit"):
                            os.write(fd, b"\b" * len(zeile))  # nicht an den ESP schicken
                            beendet = True
                            break
                        zeile = b""
                    elif c in (b"\x7f", b"\b"):
                        zeile = zeile[:-1]
                    elif c >= b" ":
                        zeile += c
                    os.write(fd, c)
                if beendet:
                    break
            if fd in bereit:
                try:
                    daten = os.read(fd, 1024)
                except OSError:
                    daten = b""
                if not daten:
                    sys.stdout.write("\r\n[ESP getrennt - PC eingeschlafen oder ESP neu gestartet]\r\n")
                    sys.stdout.flush()
                    break
                sys.stdout.buffer.write(daten)
                sys.stdout.flush()
                log.write(daten.decode(errors="replace").replace("\r", ""))
                log.flush()
    finally:
        termios.tcsetattr(sys.stdin, termios.TCSADRAIN, alt)
        try:
            termios.tcsetattr(fd, termios.TCSADRAIN, attr)
        except termios.error:
            pass
        os.close(fd)
        log.close()
    print()
    return beendet


if __name__ == "__main__":
    if sys.argv[1:2] == ["wecken"]:
        wecken_erlauben()
    try:
        while not konsole():
            print("Neu verbinden in 2 s (Strg+C beendet) ...")
            time.sleep(2)
    except KeyboardInterrupt:
        print()
