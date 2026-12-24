# Homecinema-control

Steuerung des Heimkinos rund um die Steam Machine: Fernbedienung (Ugoos UR02), Samsung-TV,
Denon-Receiver, WLED-Leiste.

## Teile

| Ordner | Was |
|---|---|
| `firmware/` | Heimkino-ESP: Firmware für den Seeed XIAO ESP32S3 (ESP-IDF 5.4.1) |
| `pc/heimkino.py` | Dienst auf der Steam Machine: Steam-Aktionen vom ESP, Ruhezustand, WLED-Anzeige |
| `pc/esp-konsole.py` | serielle Konsole zum ESP (nur zur Fehlersuche) |
| `werkzeuge/` | Build-Umgebung einrichten, Datei fürs erste Aufspielen erzeugen |

## Heimkino-ESP

Hängt per USB am PC und ist dort Tastatur, Medientasten und Maus. Er hält die Fernbedienung per
Bluetooth, weckt den PC nur bei Tasten mit „weckt“, schaltet TV und Denon selbst und schickt
Steam-Aktionen als `@AKTION name` über die USB-Konsole an heimkino.py.

- Weboberfläche: `http://heimkino.local` (Tasten belegen, Einstellungen, Log, Firmware-Update)
- Virtuelle Fernbedienung fürs Handy: `http://heimkino.local/fb`
- Ohne WLAN: Einrichtungs-Netz `Heimkino-ESP` (Passwort `heimkino123`), dann `http://192.168.4.1`

Die Weboberfläche hat kein Passwort – jeder im Heimnetz kann sie bedienen.

### Bauen

```bash
werkzeuge/esp-idf-einrichten.sh          # einmalig: ESP-IDF + Komponenten
. ~/esp/env.sh
cd firmware && idf.py set-target esp32s3 build
werkzeuge/komplett-bin.sh                # nur fürs erste Aufspielen per Kabel
```

- Update über die Weboberfläche: `firmware/build/heimkino-esp.bin`
- Erstes Aufspielen / neue Partitionstabelle: `heimkino-esp-komplett.bin` an Adresse `0x0`
  (BOOT-Taste halten, einstecken; z.B. mit https://espressif.github.io/esptool-js/)

## PC

```bash
sudo python3 pc/heimkino.py einrichten   # Dienste anlegen
python3 pc/heimkino.py pruefen           # Kontrolle
journalctl -b -u heimkino -u heimkino-schlaf
```

Alle Einstellungen stehen oben in `pc/heimkino.py`.
