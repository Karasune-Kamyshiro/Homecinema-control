/* schlaf.c - merkt, wann der PC einschlaeft oder aufwacht, und schaltet TV und Denon mit
 *
 * Hauptsignal ist USB: schlaeft der PC, legt er auch den USB-Anschluss schlafen. Weil Linux
 * einen Anschluss auch ohne Ruhezustand schlafen legen kann, prueft der ESP mit Ping nach
 * (schalten.pc_ip): antwortet der PC nicht mehr, schlaeft er wirklich. Haengt der ESP gar
 * nicht am USB, reicht der Ping allein (dann etwas langsamer).
 *
 * Einschlafen: TV aus - ausser die Switch laeuft (Denon an auf dem Switch-Eingang oder das
 *              Switch-Dock antwortet bei Denon im Standby).
 * Aufwachen:   TV an (Wake-on-LAN zuerst), Denon an und auf den Steam-Eingang - war der TV
 *              schon an (z.B. Switch), bleibt der Denon, wie er ist.
 * Langer Druck auf Power ("Alles aus"): Switch an + TV an + Denon an -> nur der PC schlaeft,
 *              sonst TV und Denon aus und PC schlafen. */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "heimkino.h"

typedef enum { PC_UNBEKANNT, PC_WACH, PC_PRUEFEN, PC_SCHLAEFT } pc_t;

static volatile pc_t s_pc = PC_UNBEKANNT;
static double s_nur_pc, s_aus_erzwungen, s_aus_erledigt;   /* Merker vom langen Druck */
static double s_aufwachen_beginn;

/* --- Einstellungen ------------------------------------------------------------------------ */

static bool aktiv(void)
{
    konfig_sperren();
    cJSON *a = cJSON_GetObjectItem(cJSON_GetObjectItem(konfig(), "schalten"), "aktiv");
    bool an = !cJSON_IsFalse(a);                  /* fehlt = an */
    konfig_freigeben();
    return an;
}

static void text(const char *pfad, const char *standard, char *out, size_t n)
{
    strlcpy(out, konfig_text(pfad, standard), n);
}

static bool eingang_ist(const char *gemeldet, const char *eingestellt)
{
    /* Denon meldet "GAME1", eingestellt ist "SIGAME" -> "SI" + Meldung vergleichen */
    char si[24];
    snprintf(si, sizeof(si), "SI%s", gemeldet);
    return gemeldet[0] && eingestellt[0] && !strncasecmp(si, eingestellt, strlen(eingestellt));
}

/* --- Einschlafen / Aufwachen ----------------------------------------------------------------- */

static bool alt(double t, double sekunden_max) { return t == 0 || sekunden() - t > sekunden_max; }

static void einschlafen(void)
{
    tv_vorab_vergessen();
    if (!aktiv()) {
        LOG("Schlafen: Ein-/Ausschalten ist in den Einstellungen aus - TV bleibt");
        return;
    }
    if (!alt(s_nur_pc, 180)) {
        LOG("Schlafen: nur der PC (Switch laeuft) - TV und Denon bleiben an");
        return;
    }
    if (!alt(s_aus_erzwungen, 180)) {
        if (!alt(s_aus_erledigt, 180)) {
            LOG("Schlafen: TV wurde schon ausgeschaltet");
        } else {
            tv_ausschalten(true);
        }
        return;
    }
    char sw_ein[16], sw_ip[20];
    text("schalten.eingang_switch", "SIAUX1", sw_ein, sizeof(sw_ein));
    text("schalten.switch_ip", "", sw_ip, sizeof(sw_ip));
    bool denon_an = !strcmp(avr_power(), "ON");
    DBG("Schlafen: Denon %s, Eingang '%s', Denon verbunden %s, TV '%s'", denon_an ? "an" : avr_power(),
        avr_eingang(), avr_verbunden() ? "ja" : "NEIN", tv_letzter_status());
    if (denon_an && eingang_ist(avr_eingang(), sw_ein)) {
        LOG("Schlafen: Switch laeuft (Denon an, Eingang %s) - TV bleibt an", avr_eingang());
        return;
    }
    if (!denon_an && sw_ip[0] && netz_ping(sw_ip, 2)) {
        LOG("Schlafen: Switch-Dock antwortet (Denon im Standby) - TV bleibt an");
        return;
    }
    LOG("Schlafen: Switch wird nicht benutzt - TV aus");
    tv_ausschalten(false);                        /* der Denon folgt per CEC */
}

static bool aufwachen_abbrechen(void)
{
    /* inzwischen wieder eingeschlafen oder "Alles aus" gedrueckt */
    return s_pc != PC_WACH || s_aus_erzwungen > s_aufwachen_beginn || s_nur_pc > s_aufwachen_beginn;
}

static void aufwachen(void)
{
    s_nur_pc = s_aus_erzwungen = s_aus_erledigt = 0;
    if (!aktiv()) {
        LOG("Aufwachen: Ein-/Ausschalten ist in den Einstellungen aus - TV bleibt");
        return;
    }
    s_aufwachen_beginn = sekunden();
    int tv = tv_einschalten(aufwachen_abbrechen);
    if (tv == 2) {
        LOG("Aufwachen: TV war schon an - Denon bleibt, wie er ist");
    } else if (tv == 1 && !aufwachen_abbrechen()) {
        char steam[16];
        text("schalten.eingang_steam", "SIGAME", steam, sizeof(steam));
        avr_auf_eingang(steam);
    }
}

/* --- Zustand beobachten ---------------------------------------------------------------------- */

static const char *NAMEN[] = {"unbekannt", "wach", "schlaeft vielleicht - pruefe", "schlaeft"};

static void wechsel(pc_t neu, const char *grund, bool handeln)
{
    if (neu == s_pc) {
        return;
    }
    pc_t vorher = s_pc;
    s_pc = neu;
    LOG("PC: %s (%s)", NAMEN[neu], grund);
    if (!handeln) {
        return;
    }
    if (neu == PC_SCHLAEFT) {
        einschlafen();
    } else if (neu == PC_WACH && vorher == PC_SCHLAEFT) {
        aufwachen();
    } else {
        return;
    }
    DBG("Schlaf-Erkennung: Stapel noch frei %u Bytes", (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static void schlaf_task(void *arg)
{
    double pruefen_seit = 0, letzter_ping = 0;
    int fehlschlaege = 0, treffer = 0;
    bool pause_gemeldet = false;
    int usb_vorher = -1;
    vTaskDelay(pdMS_TO_TICKS(4000));              /* USB und WLAN kommen lassen */
    while (1) {
        char pc_ip[20];
        text("schalten.pc_ip", "", pc_ip, sizeof(pc_ip));
        bool usb = usb_verbunden(), usb_wach = usb_bereit();
        double jetzt = sekunden();
        int usb_jetzt = usb ? (usb_wach ? 2 : 1) : 0;
        static uint32_t z_alt[4];
        uint32_t z[4];
        usb_zaehler(z);
        if (memcmp(z, z_alt, sizeof(z))) {
            DBG("USB-Ereignisse: %lux angemeldet, %lux getrennt, %lux schlafen, %lux aufgewacht",
                (unsigned long)(z[0] - z_alt[0]), (unsigned long)(z[1] - z_alt[1]),
                (unsigned long)(z[2] - z_alt[2]), (unsigned long)(z[3] - z_alt[3]));
            memcpy(z_alt, z, sizeof(z));
        }
        if (usb_jetzt != usb_vorher) {
            DBG("Schlaf-Erkennung: USB %s, Zustand '%s', PC-IP '%s'",
                usb_jetzt == 2 ? "wach" : usb_jetzt == 1 ? "schlaeft" : "getrennt", NAMEN[s_pc], pc_ip);
            usb_vorher = usb_jetzt;
        }

        switch (s_pc) {
        case PC_UNBEKANNT:                        /* nach dem Start: nur feststellen, nicht schalten */
            if (usb_wach) {
                wechsel(PC_WACH, "USB aktiv", false);
            } else if (jetzt < 20) {
                /* USB-Anmeldung nach einem Neustart des ESP abwarten; der erste Ping direkt
                 * nach dem WLAN-Start geht ausserdem gern verloren */
            } else if (pc_ip[0]) {
                wechsel(netz_ping(pc_ip, 3) ? PC_WACH : PC_SCHLAEFT, "Ping beim Start", false);
            } else {
                wechsel(PC_SCHLAEFT, "kein USB", false);
            }
            break;

        case PC_WACH:
            if (usb && !usb_wach) {
                pruefen_seit = jetzt;
                fehlschlaege = 0;
                pause_gemeldet = false;
                wechsel(PC_PRUEFEN, "USB schlaeft", false);
            } else if (!usb && pc_ip[0] && jetzt - letzter_ping > 5) {
                /* ohne USB: nur der Ping */
                letzter_ping = jetzt;
                fehlschlaege = netz_ping(pc_ip, 1) ? 0 : fehlschlaege + 1;
                if (fehlschlaege) {
                    DBG("Schlaf-Erkennung (ohne USB): kein Ping (%d/3)", fehlschlaege);
                }
                if (fehlschlaege >= 3) {
                    wechsel(PC_SCHLAEFT, "kein USB, Ping bleibt aus", true);
                }
            } else if (!usb && !pc_ip[0]) {
                wechsel(PC_SCHLAEFT, "USB getrennt", true);
            }
            break;

        case PC_PRUEFEN:
            if (usb_wach) {
                wechsel(PC_WACH, "USB wieder aktiv", false);
            } else if (!pc_ip[0]) {
                if (jetzt - pruefen_seit >= 3) {
                    wechsel(PC_SCHLAEFT, "USB schlaeft seit 3 s", true);
                }
            } else if (netz_ping(pc_ip, 1)) {
                if (fehlschlaege || jetzt - pruefen_seit < 2) {
                    DBG("Schlaf-Erkennung: PC antwortet auf Ping (%.0f s nach USB-Schlaf)", jetzt - pruefen_seit);
                }
                fehlschlaege = 0;
                if (!pause_gemeldet && jetzt - pruefen_seit > 30) {
                    LOG("PC: USB schlaeft, aber der PC antwortet noch - nur eine USB-Pause");
                    pause_gemeldet = true;
                }
            } else {
                DBG("Schlaf-Erkennung: kein Ping (%d/3)", fehlschlaege + 1);
                if (++fehlschlaege >= 3) {
                    wechsel(PC_SCHLAEFT, "USB schlaeft, Ping bleibt aus", true);
                }
            }
            break;

        case PC_SCHLAEFT:
            if (usb_wach) {
                treffer = 0;
                wechsel(PC_WACH, "USB aktiv", true);
            } else if (pc_ip[0] && jetzt - letzter_ping > (usb ? 10 : 3)) {
                /* Rueckfall: antwortet der PC auf Ping, ist er wach - auch wenn USB das nicht
                 * meldet (z.B. ESP nicht angemeldet) */
                letzter_ping = jetzt;
                if (netz_ping(pc_ip, 1)) {
                    DBG("Schlaf-Erkennung: PC antwortet im Schlaf-Zustand (%d/2), USB %s", treffer + 1,
                        usb ? "schlaeft" : "nicht angemeldet");
                    if (++treffer >= 2) {
                        treffer = fehlschlaege = 0;
                        wechsel(PC_WACH, usb ? "Ping antwortet, USB meldet noch Schlaf" : "kein USB, Ping antwortet", true);
                    }
                } else {
                    treffer = 0;
                }
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(s_pc == PC_PRUEFEN ? 300 : 500));
    }
}

/* --- Langer Druck auf Power ------------------------------------------------------------------- */

static void alles_aus_task(void *arg)
{
    char sw_ip[20];
    text("schalten.switch_ip", "", sw_ip, sizeof(sw_ip));
    bool sw = sw_ip[0] && netz_ping(sw_ip, 2);
    bool tv = !strcmp(tv_letzter_status(), "on");
    bool denon = !strcmp(avr_power(), "ON");
    LOG("Alles aus: Switch %s, TV %s, Denon %s", sw ? "an" : "aus", tv ? "an" : "aus", denon ? "an" : "aus");
    if (sw && tv && denon) {
        LOG("Alles aus: Switch laeuft - nur der PC schlaeft");
        s_nur_pc = sekunden();
        usb_an_pc("@AKTION schlafen");
    } else {
        s_aus_erzwungen = sekunden();
        usb_an_pc("@AKTION schlafen");            /* parallel: PC faehrt runter, ESP schaltet ab */
        if (aktiv()) {
            tv_ausschalten(true);
            s_aus_erledigt = sekunden();
        }
    }
    if (!usb_pc_hoert()) {
        LOG("Alles aus: heimkino.py hoert nicht zu - PC kann nicht schlafen gelegt werden");
    }
    vTaskDelete(NULL);
}

void schlaf_alles_aus(void)
{
    /* TV-Befehle laufen ueber TLS (wss://) - das braucht viel Stapel */
    xTaskCreate(alles_aus_task, "allesaus", 12288, NULL, 4, NULL);
}

/* Eine Taste weckt gerade den PC */
void schlaf_pc_geweckt(void)
{
    if (aktiv()) {
        tv_vorab_wecken();
    }
}

const char *schlaf_zustand(void) { return NAMEN[s_pc]; }

void schlaf_start(void)
{
    xTaskCreate(schlaf_task, "schlaf", 12288, NULL, 4, NULL);
}
