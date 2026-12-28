/* tasten.c - was eine Taste der Fernbedienung ausloest
 *
 * Jede Taste hat in der Konfiguration eine Aktion fuer kurz (und optional lang)
 * druecken und das Merkmal "weckt" (darf den PC aufwecken). Aktionsarten:
 *   taste          an den PC weitergeben (wie eine normale Tastatur)
 *   pc             Aktion in heimkino.py ausfuehren lassen (name = Eintrag aus AKTIONEN)
 *   denon          Telnet-Befehl (befehl), optional halten = wiederholen
 *   denon_stumm    Denon stumm/laut
 *   denon_eingang  naechster/vorheriger Eingang aus der Liste (richtung = 1 / -1)
 *   tv             an | aus | power
 *   nichts         Taste ausschalten
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "heimkino.h"

typedef struct {
    uint32_t code;
    bool gedrueckt, tastatur;
    uint8_t roh[8];
} ereignis_t;

typedef struct {
    bool aktiv;
    uint32_t code;
    double seit;
    cJSON *kurz, *lang;             /* Kopien aus der Konfiguration */
    bool weiterleiten, lang_gefeuert, verbraucht;
    double losgelassen_um;          /* > 0: losgelassen, wartet auf eine Wiederholung */
    int wiederholungen;
    double luecke_erste, luecke_max;
    double lang_s;                  /* eigene Zeit fuer langen Druck, 0 = Standard */  /* Abstand losgelassen -> wieder gedrueckt */
    char name[24];
    bool wiederholen;
    double zuletzt;
    uint8_t ziel;                   /* als diese Tastatur-Taste weitergeben (0 = wie empfangen) */
} gehalten_t;

#define MAX_GEHALTEN 6
static gehalten_t s_gehalten[MAX_GEHALTEN];
static QueueHandle_t s_queue;
static float s_maus_rest_x, s_maus_rest_y;

/* nach dem Wecken auszufuehrende PC-Aktion (der PC hoert erst nach ein paar Sekunden zu) */
static char s_nach_wecken[40];
static double s_geweckt_um;

/* zuletzt empfangene Tasten fuer die Weboberflaeche (Anlernen) */
typedef struct { int nr; double t; char code[8]; bool gedrueckt; } protokoll_t;
static protokoll_t s_protokoll[32];
static int s_protokoll_nr;

static void code_text(uint32_t code, char *out) { sprintf(out, "%05lx", (unsigned long)code); }

static const char *art_von(cJSON *aktion)
{
    cJSON *a = cJSON_GetObjectItem(aktion, "art");
    return cJSON_IsString(a) ? a->valuestring : "nichts";
}

static const char *feld(cJSON *aktion, const char *name, const char *standard)
{
    cJSON *a = cJSON_GetObjectItem(aktion, name);
    return cJSON_IsString(a) ? a->valuestring : standard;
}

/* Tastatur-Tasten fuer "taste" mit Ziel (HID-Nummern) */
static const struct { const char *name; uint8_t usage; } ZIELE[] = {
    {"enter", 0x28}, {"esc", 0x29}, {"backspace", 0x2a}, {"tab", 0x2b}, {"space", 0x2c},
    {"rechts", 0x4f}, {"links", 0x50}, {"runter", 0x51}, {"hoch", 0x52},
    {"bild_hoch", 0x4b}, {"bild_runter", 0x4e}, {"pos1", 0x4a}, {"ende", 0x4d}, {"entf", 0x4c},
    {"f1", 0x3a}, {"f2", 0x3b}, {"f3", 0x3c}, {"f4", 0x3d}, {"f5", 0x3e}, {"f6", 0x3f},
    {"f7", 0x40}, {"f8", 0x41}, {"f9", 0x42}, {"f10", 0x43}, {"f11", 0x44}, {"f12", 0x45},
};

static uint8_t ziel_von(cJSON *aktion)
{
    cJSON *z = cJSON_GetObjectItem(aktion, "ziel");
    if (!cJSON_IsString(z) || !z->valuestring[0]) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(ZIELE) / sizeof(ZIELE[0]); i++) {
        if (!strcasecmp(z->valuestring, ZIELE[i].name)) {
            return ZIELE[i].usage;
        }
    }
    return (uint8_t)strtol(z->valuestring, NULL, 0);   /* oder direkt als Zahl, z.B. "0x28" */
}

static void ziel_senden(uint8_t usage)
{
    uint8_t bericht[8] = {0};
    bericht[2] = usage;
    usb_tastatur_roh(bericht);
}

static bool ist_netzaktion(cJSON *aktion)
{
    const char *art = art_von(aktion);
    return !strncmp(art, "denon", 5) || !strcmp(art, "tv");
}

/* --- Aktionen ausfuehren --------------------------------------------------------------------------- */

static void ausfuehren(cJSON *aktion, const char *wer)
{
    const char *art = art_von(aktion);
    if (!strcmp(art, "pc")) {
        const char *name = feld(aktion, "name", "");
        if (usb_pc_hoert()) {
            char zeile[64];
            snprintf(zeile, sizeof(zeile), "@AKTION %s", name);
            usb_an_pc(zeile);
            LOG("%s: PC-Aktion %s", wer, name);
        } else {
            LOG("%s: PC-Aktion %s - heimkino.py hoert nicht zu", wer, name);
        }
    } else if (!strcmp(art, "denon")) {
        const char *befehl = feld(aktion, "befehl", "");
        if (befehl[0]) {
            avr_senden(befehl);
        }
    } else if (!strcmp(art, "denon_stumm")) {
        avr_stumm_umschalten();
    } else if (!strcmp(art, "denon_eingang")) {
        cJSON *r = cJSON_GetObjectItem(aktion, "richtung");
        avr_eingang_wechseln(cJSON_IsNumber(r) && r->valuedouble < 0 ? -1 : 1);
    } else if (!strcmp(art, "aus")) {
        LOG("%s: Alles aus", wer);
        schlaf_alles_aus();
    } else if (!strcmp(art, "tv")) {
        tv_befehl(feld(aktion, "was", "power"));
    }
}

/* "an PC weitergeben" zum Ausprobieren: Taste kurz druecken und loslassen.
 * Ohne Ziel wird der Code der Zeile benutzt (c.... = Medientaste, 7.... = Tastatur). */
static void taste_testen(cJSON *a)
{
    if (usb_schlaeft() || !usb_bereit()) {
        LOG("Test: PC schlaeft oder USB nicht bereit - Taste nicht gesendet");
        return;
    }
    uint8_t ziel = ziel_von(a);
    const char *code = feld(a, "code", "");
    uint32_t c = (uint32_t)strtoul(code, NULL, 16);
    if (ziel) {
        ziel_senden(ziel);
        vTaskDelay(pdMS_TO_TICKS(40));
        ziel_senden(0);
        LOG("Test: Tastatur-Taste 0x%02x gesendet", ziel);
    } else if ((c >> 16) == 0x0c) {
        usb_medientaste(c & 0xffff);
        vTaskDelay(pdMS_TO_TICKS(40));
        usb_medientaste(0);
        LOG("Test: Medientaste %s gesendet", code);
    } else if ((c >> 16) == 0x07) {
        ziel_senden(c & 0xff);
        vTaskDelay(pdMS_TO_TICKS(40));
        ziel_senden(0);
        LOG("Test: Tastatur-Taste %s gesendet", code);
    } else {
        LOG("Test: Code '%s' kann ich nicht nachbilden", code);
    }
}

void aktion_testen(const char *json)
{
    cJSON *a = cJSON_Parse(json);
    if (!a) {
        return;
    }
    if (!strcmp(art_von(a), "taste")) {
        taste_testen(a);
    } else {
        ausfuehren(a, "Test");
    }
    cJSON_Delete(a);
}

/* --- Konfiguration der Taste suchen ------------------------------------------------------------------ */

static cJSON *taste_suchen(const char *code)
{
    cJSON *t;
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(konfig(), "tasten")) {
        cJSON *c = cJSON_GetObjectItem(t, "code");
        if (cJSON_IsString(c) && !strcasecmp(c->valuestring, code)) {
            return t;
        }
    }
    return NULL;
}

/* --- Ereignisse verarbeiten -------------------------------------------------------------------------- */

static void weitergeben(const ereignis_t *e)
{
    if (e->tastatur) {
        usb_tastatur_roh(e->roh);
    } else {
        usb_medientaste(e->gedrueckt ? (uint16_t)(e->code & 0xFFFF) : 0);
    }
}

/* Manche Tasten der Fernbedienung melden beim Halten nicht "gedrueckt", sondern
 * schnell hintereinander "gedrueckt, losgelassen, gedrueckt, ...". Bei Tasten mit
 * langem Druck wird das Loslassen deshalb erst nach einer kurzen Pause gewertet;
 * kommt vorher dieselbe Taste wieder, gilt sie als weiter gehalten. */
static bool wiederholung(const ereignis_t *e)
{
    for (int i = 0; i < MAX_GEHALTEN; i++) {
        gehalten_t *g = &s_gehalten[i];
        if (g->aktiv && g->code == e->code && g->losgelassen_um > 0) {
            double luecke = sekunden() - g->losgelassen_um;
            if (!g->wiederholungen) {
                g->luecke_erste = luecke;
            }
            if (luecke > g->luecke_max) {
                g->luecke_max = luecke;
            }
            g->losgelassen_um = 0;
            g->wiederholungen++;
            return true;
        }
    }
    return false;
}

static void freigeben(gehalten_t *g)
{
    cJSON_Delete(g->kurz);
    cJSON_Delete(g->lang);
    memset(g, 0, sizeof(*g));
}

static void gedrueckt(const ereignis_t *e, const char *code)
{
    if (wiederholung(e)) {
        return;
    }
    gehalten_t *g = NULL;
    for (int i = 0; i < MAX_GEHALTEN && !g; i++) {
        if (!s_gehalten[i].aktiv) {
            g = &s_gehalten[i];
        }
    }
    if (!g) {
        return;
    }
    memset(g, 0, sizeof(*g));
    g->aktiv = true;
    g->code = e->code;
    g->seit = g->zuletzt = sekunden();

    konfig_sperren();
    cJSON *t = taste_suchen(code);
    bool weckt = false;
    char name[32];
    if (t) {
        g->kurz = cJSON_Duplicate(cJSON_GetObjectItem(t, "kurz"), true);
        cJSON *lang = cJSON_GetObjectItem(t, "lang");
        g->lang = cJSON_IsObject(lang) ? cJSON_Duplicate(lang, true) : NULL;
        cJSON *lms = cJSON_GetObjectItem(t, "lang_ms");
        g->lang_s = cJSON_IsNumber(lms) && lms->valuedouble > 0 ? lms->valuedouble / 1000.0 : 0;
        weckt = cJSON_IsTrue(cJSON_GetObjectItem(t, "weckt"));
        strlcpy(name, feld(t, "name", code), sizeof(name));
    } else {
        bool weiter = !strcmp(konfig_text("unbekannte_tasten", "weiterleiten"), "weiterleiten");
        g->kurz = cJSON_Parse(weiter ? "{\"art\":\"taste\"}" : "{\"art\":\"nichts\"}");
        strlcpy(name, code, sizeof(name));
    }
    konfig_freigeben();
    strlcpy(g->name, name, sizeof(g->name));

    const char *art = art_von(g->kurz);

    /* PC schlaeft: nur wecken (wenn erlaubt) oder Netz-Aktionen direkt erledigen */
    if (usb_schlaeft()) {
        g->verbraucht = true;
        if (weckt) {
            bool ok = usb_wecken();
            LOG("%s: wecke den PC%s", name, ok ? "" : " - FEHLGESCHLAGEN");
            s_geweckt_um = sekunden();
            if (ok) {
                schlaf_pc_geweckt();              /* TV gleich mit wecken */
            }
            /* Steam-Aktion nach dem Aufwachen nachholen (App-Tasten); nicht bei Tasten mit
             * langem Druck wie Power - die sollen nur wecken */
            if (!strcmp(art, "pc") && !g->lang) {
                strlcpy(s_nach_wecken, feld(g->kurz, "name", ""), sizeof(s_nach_wecken));
            }
        }
        if (ist_netzaktion(g->kurz)) {
            ausfuehren(g->kurz, name);
            if (!strcmp(art, "denon") && cJSON_IsTrue(cJSON_GetObjectItem(g->kurz, "halten"))) {
                g->wiederholen = true;            /* Lautstaerke halten geht auch im Schlaf */
            }
        } else if (!weckt) {
            LOG("%s: PC schlaeft, Taste weckt nicht", name);
        }
        return;
    }

    if (!strcmp(art, "taste")) {
        g->weiterleiten = true;
        g->ziel = ziel_von(g->kurz);
        if (g->ziel) {
            ziel_senden(g->ziel);
        } else {
            weitergeben(e);
        }
        return;
    }
    if (g->lang) {
        return;                                   /* entscheidet sich beim Loslassen / nach lang_ms */
    }
    ausfuehren(g->kurz, name);
    g->verbraucht = true;
    if (!strcmp(art, "denon") && cJSON_IsTrue(cJSON_GetObjectItem(g->kurz, "halten"))) {
        g->wiederholen = true;
        g->verbraucht = false;
    }
}

static void losgelassen(const ereignis_t *e, const char *code)
{
    for (int i = 0; i < MAX_GEHALTEN; i++) {
        gehalten_t *g = &s_gehalten[i];
        if (!g->aktiv || g->code != e->code) {
            continue;
        }
        if (g->weiterleiten && g->ziel) {
            ziel_senden(0);
        } else if (g->weiterleiten) {
            weitergeben(e);
        } else if (g->lang && !g->verbraucht) {
            g->losgelassen_um = sekunden();       /* entscheidet zeitgeber() */
            if (konfig_zahl("wiederhol_ms", 0) > 0) {
                continue;                         /* erst nach der Pause werten */
            }
            if (!g->lang_gefeuert) {              /* ohne Pause: sofort */
                LOG("%s: kurz gedrueckt (%.2f s gehalten)", g->name, g->losgelassen_um - g->seit);
                ausfuehren(g->kurz, g->name);
            }
        }
        freigeben(g);
    }
}

static void zeitgeber(void)
{
    double jetzt = sekunden();
    double lang = konfig_zahl("lang_ms", 3000) / 1000.0;
    double intervall = konfig_zahl("denon.intervall_ms", 150) / 1000.0;
    double pause = konfig_zahl("wiederhol_ms", 0) / 1000.0;
    for (int i = 0; i < MAX_GEHALTEN; i++) {
        gehalten_t *g = &s_gehalten[i];
        if (!g->aktiv) {
            continue;
        }
        if (g->losgelassen_um > 0) {
            if (jetzt - g->losgelassen_um >= pause && g->lang_gefeuert) {
                freigeben(g);                     /* langer Druck ist vorbei */
            } else if (jetzt - g->losgelassen_um >= pause) {
                LOG("%s: kurz gedrueckt (%.2f s gehalten, %d Wiederholung%s, Luecke erste %.0f / max %.0f ms)",
                    g->name, g->losgelassen_um - g->seit, g->wiederholungen,
                    g->wiederholungen == 1 ? "" : "en", g->luecke_erste * 1000, g->luecke_max * 1000);
                ausfuehren(g->kurz, g->name);
                freigeben(g);
            }
            continue;
        }
        if (g->lang && !g->lang_gefeuert && !g->verbraucht && jetzt - g->seit >= (g->lang_s > 0 ? g->lang_s : lang)) {
            g->lang_gefeuert = true;
            LOG("%s: lang gedrueckt (%d Wiederholungen, Luecke erste %.0f / max %.0f ms)", g->name,
                g->wiederholungen, g->luecke_erste * 1000, g->luecke_max * 1000);
            ausfuehren(g->lang, g->name);
        }
        /* Halten = wiederholen; der erste Schritt etwas spaeter, wie bei einer Tastatur */
        if (g->wiederholen && jetzt - g->seit >= 0.4 && jetzt - g->zuletzt >= intervall) {
            g->zuletzt = jetzt;
            ausfuehren(g->kurz, "Halten");
        }
    }
    /* heimkino.py mitteilen, ob die Fernbedienung verbunden ist (Farbe der Power-LED) */
    static int s_fb_gemeldet = -1;
    static bool s_hoerte;
    bool hoert = usb_pc_hoert();
    if (hoert && (!s_hoerte || s_fb_gemeldet != (int)ble_verbunden())) {
        s_fb_gemeldet = ble_verbunden();
        usb_an_pc(s_fb_gemeldet ? "@FB 1" : "@FB 0");
    }
    s_hoerte = hoert;

    if (s_nach_wecken[0]) {
        if (usb_pc_hoert() && jetzt - s_geweckt_um > 3) {
            cJSON *a = cJSON_CreateObject();
            cJSON_AddStringToObject(a, "art", "pc");
            cJSON_AddStringToObject(a, "name", s_nach_wecken);
            ausfuehren(a, "Nach dem Wecken");
            cJSON_Delete(a);
            s_nach_wecken[0] = 0;
        } else if (jetzt - s_geweckt_um > 60) {
            LOG("Nach dem Wecken: heimkino.py hat sich nicht gemeldet - Aktion %s verworfen", s_nach_wecken);
            s_nach_wecken[0] = 0;
        }
    }
}

static void tasten_task(void *arg)
{
    ereignis_t e;
    while (1) {
        if (xQueueReceive(s_queue, &e, pdMS_TO_TICKS(20)) == pdTRUE) {
            char code[8];
            code_text(e.code, code);
            protokoll_t *p = &s_protokoll[s_protokoll_nr % 32];
            p->nr = ++s_protokoll_nr;
            p->t = sekunden();
            strcpy(p->code, code);
            p->gedrueckt = e.gedrueckt;
            if (e.gedrueckt) {
                gedrueckt(&e, code);
            } else {
                losgelassen(&e, code);
            }
        }
        zeitgeber();
    }
}

void taste_ereignis(uint32_t code, bool gedrueckt_, bool tastatur, const uint8_t *roh, size_t roh_len)
{
    ereignis_t e = {.code = code, .gedrueckt = gedrueckt_, .tastatur = tastatur};
    if (roh && roh_len >= 8) {
        memcpy(e.roh, roh, 8);
    }
    xQueueSend(s_queue, &e, 0);
}

static int8_t begrenzen(float v) { return v > 127 ? 127 : (v < -127 ? -127 : (int8_t)v); }

void maus_ereignis(const uint8_t *d, size_t len)
{
    if (len < 3 || usb_schlaeft()) {
        return;
    }
    float faktor = 1.0f;
    konfig_sperren();
    cJSON *f = cJSON_GetObjectItem(konfig(), "maus_faktor");
    if (cJSON_IsNumber(f) && f->valuedouble > 0) {
        faktor = f->valuedouble;
    }
    konfig_freigeben();
    int x, y, rad = 0;
    if (len >= 5) {                               /* 16-Bit-Bewegung */
        x = (int16_t)(d[1] | d[2] << 8);
        y = (int16_t)(d[3] | d[4] << 8);
        rad = len >= 6 ? (int8_t)d[5] : 0;
    } else {
        x = (int8_t)d[1];
        y = (int8_t)d[2];
        rad = len >= 4 ? (int8_t)d[3] : 0;
    }
    /* Nachkommastellen aufheben, damit langsame Bewegungen nicht verloren gehen */
    float fx = x * faktor + s_maus_rest_x, fy = y * faktor + s_maus_rest_y;
    int8_t ax = begrenzen(fx), ay = begrenzen(fy);
    s_maus_rest_x = fx - ax;
    s_maus_rest_y = fy - ay;
    usb_maus(d[0], ax, ay, (int8_t)rad);
}

char *tasten_ereignisse_json(int seit)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "nr", s_protokoll_nr);
    cJSON *liste = cJSON_AddArrayToObject(o, "liste");
    int start = s_protokoll_nr - 31 > seit + 1 ? s_protokoll_nr - 31 : seit + 1;
    for (int nr = start; nr <= s_protokoll_nr; nr++) {
        protokoll_t *p = &s_protokoll[(nr - 1) % 32];
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "nr", p->nr);
        cJSON_AddStringToObject(e, "code", p->code);
        cJSON_AddBoolToObject(e, "gedrueckt", p->gedrueckt);
        cJSON_AddItemToArray(liste, e);
    }
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return text;
}

void tasten_start(void)
{
    s_queue = xQueueCreate(32, sizeof(ereignis_t));
    xTaskCreate(tasten_task, "tasten", 6144, NULL, 6, NULL);
}
