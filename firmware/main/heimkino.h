/* heimkino.h - gemeinsame Deklarationen der Heimkino-Firmware */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "cJSON.h"

#define FIRMWARE_VERSION "3.3"

/* --- Log: geht an die USB-Konsole und in einen Puffer fuer die Weboberflaeche --- */
double sekunden(void);
void log_zeile(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOG(...) log_zeile(__VA_ARGS__)
void log_debug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define DBG(...) log_debug(__VA_ARGS__)
void log_debug_setzen(bool an);
bool log_debug_an(void);
void log_zeit_ok(void);
bool log_holen(int nr, char *out, size_t n);
void log_bereich(int seit, int *von, int *bis);

/* --- Konfiguration (JSON im Flash) ---------------------------------------------------- */
void konfig_laden(void);
cJSON *konfig(void);                           /* die aktuelle Konfiguration */
const char *konfig_text(const char *pfad, const char *standard);   /* "denon.ip" */
int konfig_zahl(const char *pfad, int standard);
bool konfig_ersetzen(const char *json);        /* pruefen, speichern, uebernehmen */
char *konfig_als_text(void);                   /* free()! */
void konfig_sperren(void);
void konfig_freigeben(void);
/* kleine Werte ausserhalb der Konfiguration (TV-Token) */
const char *wert(const char *key);
void wert_setzen(const char *key, const char *v);

/* --- USB ------------------------------------------------------------------------------- */
void usb_start(void (*zeile_empfangen)(char *zeile));
bool usb_bereit(void);
bool usb_schlaeft(void);
bool usb_verbunden(void);                      /* am PC angemeldet (wach oder schlafend) */
void usb_zaehler(uint32_t z[4]);               /* Anzahl Ereignisse: angemeldet, getrennt, schlaeft, wach */
bool usb_wecken(void);
void usb_tastatur_roh(const uint8_t *bericht8);  /* 8-Byte-Tastaturbericht */
void usb_medientaste(uint16_t usage);
void usb_maus(uint8_t tasten, int8_t x, int8_t y, int8_t rad);
void usb_an_pc(const char *zeile);             /* "@AKTION tidal" fuer heimkino.py */
bool usb_pc_hoert(void);                       /* heimkino.py hat die Schnittstelle offen */
const char *usb_zustand(void);

/* --- Bluetooth (Fernbedienung) ---------------------------------------------------------- */
void ble_start(void);
void ble_koppeln(int nummer);
void ble_vergessen(void);
const char *ble_zustand(void);
bool ble_verbunden(void);
int ble_batterie(void);
extern bool hk_scan_log;

/* --- Tasten-Logik --------------------------------------------------------------------------- */
void tasten_start(void);
/* code z.B. 0xC0224, roh = Originalbericht zum Weiterleiten */
void taste_ereignis(uint32_t code, bool gedrueckt, bool tastatur, const uint8_t *roh, size_t roh_len);
void maus_ereignis(const uint8_t *d, size_t len);
char *tasten_ereignisse_json(int seit);        /* zuletzt empfangene Tasten (free()!) */
void aktion_testen(const char *json_aktion);   /* aus der Weboberflaeche */

/* --- Netzwerk ------------------------------------------------------------------------------- */
void netz_start(void);
void wlan_neu_verbinden(void);
const char *wlan_zustand(void);
bool wlan_da(void);
const char *wlan_ip(void);
bool wlan_ap_aktiv(void);
void tv_befehl(const char *was);               /* status|koppeln|power|an|aus (im Hintergrund) */
const char *tv_letzter_status(void);
void avr_senden(const char *befehl);
const char *avr_zustand(void);
bool avr_verbunden(void);
const char *avr_power(void);                   /* "ON", "STANDBY" oder "" */
const char *avr_eingang(void);                 /* z.B. "GAME1" */
const char *avr_lautstaerke(void);             /* z.B. "45" */
bool avr_stumm(void);
void avr_eingang_wechseln(int richtung);       /* +1 / -1 durch die Liste */
void avr_stumm_umschalten(void);
void avr_auf_eingang(const char *eingang);     /* PWON falls noetig, dann Eingang (blockiert) */
bool tv_ausschalten(bool denon_auch);          /* sicher, ohne doppeltes KEY_POWER (blockiert) */
int tv_einschalten(bool (*abbruch)(void));     /* WoL zuerst; 1 = an, 2 = war schon an, 0 = nein */
bool netz_ping(const char *ip, int versuche);  /* blockiert ~1 s je Versuch */

/* --- PC schlaeft / wacht: TV und Denon mitschalten (schlaf.c) ---------------------------- */
void schlaf_start(void);
const char *schlaf_zustand(void);              /* "wach", "schlaeft", ... fuer die Oberflaeche */
void schlaf_pc_geweckt(void);                  /* Taste weckt den PC: TV schon anstossen */
void tv_vorab_wecken(void);
void tv_vorab_vergessen(void);
void schlaf_alles_aus(void);                   /* langer Druck auf Power: "Alles aus + PC schlafen" */

/* --- Weboberflaeche ----------------------------------------------------------------------------- */
void web_start(void);
