/* netz.c - WLAN (mit Einrichtungs-Zugangspunkt), heimkino.local, Samsung-TV, Denon */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_tls.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mdns.h"
#include "ping/ping_sock.h"
#include "esp_sntp.h"
#include "lwip/sockets.h"
#include "heimkino.h"

#define AP_NAME "Heimkino-ESP"
#define AP_PASS "heimkino123"

/* --- WLAN ---------------------------------------------------------------------------------- */

static volatile bool s_wlan_da, s_ap_an;
static char s_ip[16] = "-";
static double s_seit_getrennt;

static void ap_schalten(bool an)
{
    if (an == s_ap_an) {
        return;
    }
    s_ap_an = an;
    esp_wifi_set_mode(an ? WIFI_MODE_APSTA : WIFI_MODE_STA);
    if (an) {
        wifi_config_t ap = {0};
        strlcpy((char *)ap.ap.ssid, AP_NAME, sizeof(ap.ap.ssid));
        strlcpy((char *)ap.ap.password, AP_PASS, sizeof(ap.ap.password));
        ap.ap.ssid_len = strlen(AP_NAME);
        ap.ap.max_connection = 2;
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        esp_wifi_set_config(WIFI_IF_AP, &ap);
        LOG("WLAN: Einrichtungs-Netz '%s' (Passwort %s) an - Oberflaeche unter http://192.168.4.1",
            AP_NAME, AP_PASS);
    } else {
        LOG("WLAN: Einrichtungs-Netz aus");
    }
}

static void zeit_da(struct timeval *tv)
{
    log_zeit_ok();
}

static void wlan_ereignis(void *arg, esp_event_base_t base, int32_t id, void *daten)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (konfig_text("wlan.ssid", "")[0]) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (s_wlan_da) {
            LOG("WLAN: getrennt - verbinde neu");
            s_seit_getrennt = sekunden();
        }
        s_wlan_da = false;
        strcpy(s_ip, "-");
        if (konfig_text("wlan.ssid", "")[0]) {
            esp_wifi_connect();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)daten;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&e->ip_info.ip));
        s_wlan_da = true;
        LOG("WLAN: verbunden, IP %s - Oberflaeche unter http://heimkino.local", s_ip);
        static bool sntp_laeuft;
        if (!sntp_laeuft) {                       /* Uhrzeit fuers Log */
            sntp_laeuft = true;
            esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
            esp_sntp_setservername(0, "fritz.box");
            esp_sntp_setservername(1, "pool.ntp.org");
            sntp_set_time_sync_notification_cb(zeit_da);
            esp_sntp_init();
        }
    }
}

/* Einrichtungs-Netz an, solange kein WLAN eingerichtet oder es seit 60 s nicht klappt */
static void wlan_waechter(void *arg)
{
    while (1) {
        bool eingerichtet = konfig_text("wlan.ssid", "")[0] != 0;
        if (s_wlan_da) {
            ap_schalten(false);
        } else if (!eingerichtet || sekunden() - s_seit_getrennt > 60) {
            ap_schalten(true);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void wlan_neu_verbinden(void)
{
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, konfig_text("wlan.ssid", ""), sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, konfig_text("wlan.pass", ""), sizeof(cfg.sta.password));
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    s_seit_getrennt = sekunden();
    if (cfg.sta.ssid[0]) {
        LOG("WLAN: verbinde mit '%s' ...", cfg.sta.ssid);
        esp_wifi_connect();
    }
}

bool wlan_da(void) { return s_wlan_da; }
bool wlan_ap_aktiv(void) { return s_ap_an; }
const char *wlan_ip(void) { return s_ip; }

const char *wlan_zustand(void)
{
    static char text[112];
    const char *ssid = konfig_text("wlan.ssid", "");
    if (!ssid[0]) {
        return "nicht eingerichtet";
    }
    if (s_wlan_da) {
        wifi_ap_record_t ap;
        int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
        snprintf(text, sizeof(text), "verbunden mit '%s', IP %s, Signal %d dBm", ssid, s_ip, rssi);
    } else {
        snprintf(text, sizeof(text), "verbinde mit '%s' ...", ssid);
    }
    return text;
}

/* --- Samsung-TV -------------------------------------------------------------------------------- */

static char s_tv_status[16] = "?";

static const char *tv_status_lesen(void)
{
    /* Die Antwort des Samsung ist laenger als 1 KB (Laenge je nach Modell/Zustand) */
    const size_t MAX_ANTWORT = 16384;
    char url[64];
    snprintf(url, sizeof(url), "http://%s:8001/api/v2/", konfig_text("tv.ip", ""));
    esp_http_client_config_t cfg = {.url = url, .timeout_ms = 3000};
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        LOG("TV: Statusabfrage nicht moeglich (kein Speicher?)");
        strcpy(s_tv_status, "?");
        return s_tv_status;
    }
    char neu[16] = "off";                         /* erst am Ende setzen: kein kurzes "off" */
    char *antwort = malloc(MAX_ANTWORT);
    if (!antwort) {
        strcpy(neu, "?");
    } else if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        int n = esp_http_client_read_response(c, antwort, MAX_ANTWORT - 1);
        if (n > 0) {
            antwort[n] = 0;
            cJSON *j = cJSON_Parse(antwort);
            cJSON *ps = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "device"), "PowerState");
            /* unlesbare Antwort (z.B. kein Speicher) heisst NICHT "an" */
            strlcpy(neu, cJSON_IsString(ps) ? ps->valuestring : j ? "on" : "?", sizeof(neu));
            if (!j) {
                DBG("TV: Status-Antwort nicht lesbar (%d Bytes)", n);
            }
            cJSON_Delete(j);
        }
    }
    esp_http_client_cleanup(c);
    free(antwort);
    if (strcmp(neu, s_tv_status) != 0 && s_tv_status[0] != '?' && neu[0] != '?') {
        LOG("TV: %s", !strcmp(neu, "on") ? "an" : !strcmp(neu, "standby") ? "Standby" : "aus");
    }
    strlcpy(s_tv_status, neu, sizeof(s_tv_status));
    return s_tv_status;
}

/* TV-Status regelmaessig abfragen (fuer die Weboberflaeche und das Log) */
static void tv_waechter(void *arg)
{
    while (1) {
        if (s_wlan_da && konfig_text("tv.ip", "")[0]) {
            tv_status_lesen();
        }
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

const char *tv_letzter_status(void) { return s_tv_status; }

static int ws_schreiben(esp_tls_t *tls, const char *text)
{
    size_t n = strlen(text);
    uint8_t kopf[8];
    size_t k = 0;
    kopf[k++] = 0x81;
    if (n < 126) {
        kopf[k++] = 0x80 | n;
    } else {
        kopf[k++] = 0x80 | 126;
        kopf[k++] = n >> 8;
        kopf[k++] = n & 0xff;
    }
    uint32_t maske = esp_random();
    memcpy(kopf + k, &maske, 4);
    k += 4;
    uint8_t *daten = malloc(n);
    for (size_t i = 0; i < n; i++) {
        daten[i] = text[i] ^ ((uint8_t *)&maske)[i % 4];
    }
    int r = esp_tls_conn_write(tls, kopf, k) > 0 && esp_tls_conn_write(tls, daten, n) > 0 ? 0 : -1;
    free(daten);
    return r;
}

static int tls_lesen_genau(esp_tls_t *tls, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int r = esp_tls_conn_read(tls, buf + got, n - got);
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    return 0;
}

static int ws_lesen(esp_tls_t *tls, char *buf, size_t max)
{
    uint8_t k[2];
    if (tls_lesen_genau(tls, k, 2)) {
        return -1;
    }
    uint64_t n = k[1] & 0x7f;
    if (n == 126) {
        uint8_t e[2];
        if (tls_lesen_genau(tls, e, 2)) {
            return -1;
        }
        n = (e[0] << 8) | e[1];
    } else if (n == 127) {
        uint8_t e[8];
        if (tls_lesen_genau(tls, e, 8)) {
            return -1;
        }
        n = 0;
        for (int i = 0; i < 8; i++) {
            n = (n << 8) | e[i];
        }
    }
    size_t behalten = n < max - 1 ? n : max - 1;
    if (tls_lesen_genau(tls, (uint8_t *)buf, behalten)) {
        return -1;
    }
    for (uint64_t rest = n - behalten; rest > 0; rest--) {
        uint8_t m;
        if (tls_lesen_genau(tls, &m, 1)) {
            return -1;
        }
    }
    buf[behalten] = 0;
    return (int)behalten;
}

static esp_tls_t *tv_verbinden(int timeout_ms)
{
    const char *ip = konfig_text("tv.ip", "");
    esp_tls_cfg_t cfg = {.timeout_ms = timeout_ms, .skip_common_name = true};
    esp_tls_t *tls = esp_tls_init();
    if (!tls || esp_tls_conn_new_sync(ip, strlen(ip), 8002, &cfg, tls) != 1) {
        LOG("TV: keine Verbindung zu %s:8002", ip);
        esp_tls_conn_destroy(tls);
        return NULL;
    }
    size_t blen;
    unsigned char name[32], schluessel_roh[16], schluessel[32];
    mbedtls_base64_encode(name, sizeof(name), &blen, (const unsigned char *)"Heimkino ESP", 12);
    for (int i = 0; i < 16; i++) {
        schluessel_roh[i] = esp_random() & 0xff;
    }
    mbedtls_base64_encode(schluessel, sizeof(schluessel), &blen, schluessel_roh, 16);
    char name_url[48] = "";
    for (char *p = (char *)name; *p; p++) {
        if (*p == '=') {
            strlcat(name_url, "%3D", sizeof(name_url));
        } else {
            strncat(name_url, p, 1);
        }
    }
    char anfrage[512];
    const char *token = wert("tv_token");
    snprintf(anfrage, sizeof(anfrage),
             "GET /api/v2/channels/samsung.remote.control?name=%s%s%s HTTP/1.1\r\n"
             "Host: %s:8002\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
             name_url, token[0] ? "&token=" : "", token, ip, schluessel);
    esp_tls_conn_write(tls, anfrage, strlen(anfrage));
    char kopf[512];
    size_t len = 0;
    while (len < sizeof(kopf) - 1) {
        if (esp_tls_conn_read(tls, kopf + len, 1) <= 0) {
            break;
        }
        len++;
        if (len >= 4 && memcmp(kopf + len - 4, "\r\n\r\n", 4) == 0) {
            break;
        }
    }
    kopf[len] = 0;
    if (!strstr(kopf, " 101 ")) {
        LOG("TV: Handshake abgelehnt: %.60s", kopf);
        esp_tls_conn_destroy(tls);
        return NULL;
    }
    static char msg[4096];                        /* listet alle Clients auf; nur unter s_tv_lock */
    if (ws_lesen(tls, msg, sizeof(msg)) < 0) {
        LOG("TV: keine Antwort (am TV 'Zulassen' gedrueckt?)");
        esp_tls_conn_destroy(tls);
        return NULL;
    }
    cJSON *j = cJSON_Parse(msg);
    cJSON *ev = cJSON_GetObjectItem(j, "event");
    if (!cJSON_IsString(ev) || strcmp(ev->valuestring, "ms.channel.connect") != 0) {
        LOG("TV: Verbindung abgelehnt (%s)", cJSON_IsString(ev) ? ev->valuestring : "?");
        cJSON_Delete(j);
        esp_tls_conn_destroy(tls);
        return NULL;
    }
    cJSON *t = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "data"), "token");
    if (cJSON_IsString(t) && strcmp(t->valuestring, token) != 0) {
        wert_setzen("tv_token", t->valuestring);
        LOG("TV: gekoppelt, Token gespeichert");
    }
    cJSON_Delete(j);
    return tls;
}

static bool tv_power_t(int timeout_ms)
{
    esp_tls_t *tls = tv_verbinden(timeout_ms);
    if (!tls) {
        LOG("TV: KEY_POWER nicht gesendet - keine Verbindung");
        return false;
    }
    DBG("TV: sende KEY_POWER");
    ws_schreiben(tls, "{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"Click\","
                      "\"DataOfCmd\":\"KEY_POWER\",\"Option\":\"false\",\"TypeOfRemote\":\"SendRemoteKey\"}}");
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_tls_conn_destroy(tls);
    return true;
}

static bool tv_power(void) { return tv_power_t(10000); }

static double s_wol_erst, s_wol_zuletzt;          /* Beginn / letztes Paket der laufenden Weck-Reihe */
static volatile double s_vorab;                   /* wann wir den TV vorab geweckt haben, 0 = nein */

static void tv_wol(void)
{
    double jetzt = sekunden();
    if (!s_wol_erst || jetzt - s_wol_zuletzt > 20) {
        s_wol_erst = jetzt;
    }
    s_wol_zuletzt = jetzt;
    unsigned int m[6];
    if (sscanf(konfig_text("tv.mac", ""), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
        LOG("TV: MAC-Adresse ungueltig");
        return;
    }
    uint8_t paket[102];
    memset(paket, 0xff, 6);
    for (int i = 0; i < 16; i++) {
        for (int j = 0; j < 6; j++) {
            paket[6 + i * 6 + j] = m[j];
        }
    }
    /* An die Broadcast-Adresse des Heimnetzes (z.B. 192.168.178.255) UND an 255.255.255.255:
     * Letztere kann lwIP auf die falsche Schnittstelle legen (der ESP hat auch das
     * Einrichtungs-Netz), die Netz-Adresse geht sicher ins WLAN. */
    uint32_t netz_bc = 0;
    esp_netif_ip_info_t ip;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && esp_netif_get_ip_info(sta, &ip) == ESP_OK && ip.ip.addr) {
        netz_bc = ip.ip.addr | ~ip.netmask.addr;
    }
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    int an = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &an, sizeof(an));
    struct sockaddr_in ziele[3] = {
        {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = netz_bc},
        {.sin_family = AF_INET, .sin_port = htons(7), .sin_addr.s_addr = netz_bc},
        {.sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_BROADCAST)},
    };
    int ok = 0;
    for (int runde = 0; runde < 3; runde++) {
        for (int z = netz_bc ? 0 : 2; z < 3; z++) {
            ok += sendto(s, paket, sizeof(paket), 0, (struct sockaddr *)&ziele[z], sizeof(ziele[z])) == sizeof(paket);
        }
        vTaskDelay(pdMS_TO_TICKS(150));
    }
    close(s);
    DBG("TV: Wake-on-LAN an " IPSTR " und 255.255.255.255 (%d Pakete gesendet)",
        IP2STR((esp_ip4_addr_t *)&netz_bc), ok);
}

static SemaphoreHandle_t s_tv_lock;

static void tv_task(void *arg)
{
    char *was = (char *)arg;
    xSemaphoreTake(s_tv_lock, portMAX_DELAY);      /* nie zwei TV-Befehle gleichzeitig */
    if (!s_wlan_da) {
        LOG("TV: kein WLAN");
    } else if (strcmp(was, "status") == 0) {
        LOG("TV: Status %s", tv_status_lesen());
    } else if (strcmp(was, "koppeln") == 0) {
        LOG("TV: bitte am TV die Anfrage von 'Heimkino ESP' zulassen (60 s) ...");
        esp_tls_t *tls = tv_verbinden(60000);
        if (tls) {
            LOG("TV: Kopplung ok");
            esp_tls_conn_destroy(tls);
        }
    } else if (strcmp(was, "power") == 0) {
        LOG("TV: KEY_POWER %s", tv_power() ? "gesendet" : "fehlgeschlagen");
    }
    xSemaphoreGive(s_tv_lock);
    if (s_wlan_da && strcmp(was, "aus") == 0) {
        tv_ausschalten(false);
    } else if (s_wlan_da && strcmp(was, "an") == 0) {
        tv_einschalten(NULL);
    }
    free(was);
    vTaskDelete(NULL);
}

/* --- TV sicher ein-/ausschalten (blockiert, fuer eigene Tasks) ------------------------------- */

static double s_power_gesendet;                   /* letztes KEY_POWER zum Ausschalten */

static bool tv_warten_auf(const char *soll, int sekunden_max, bool nicht)
{
    for (int i = 0; i < sekunden_max; i++) {
        bool gleich = !strcmp(tv_status_lesen(), soll);
        if (nicht ? !gleich : gleich) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

/* Wartet, bis der TV aus ist - oder der Denon (vorher an) per CEC in den Standby ging.
 * Das kommt meist nach ~3 s und ist verlaesslicher als die Statusseite des TVs. */
static bool tv_aus_bestaetigt(bool denon_vorher, int sekunden_max)
{
    for (int i = 0; i < sekunden_max; i++) {
        const char *st = tv_status_lesen();
        if (strcmp(st, "on") != 0 && st[0] != '?') {
            LOG("TV: ist aus");
            return true;
        }
        if (denon_vorher && strcmp(avr_power(), "ON") != 0) {
            LOG("TV: Denon ging per CEC in den Standby - TV ist aus (Statusseite meldet noch '%s')", st);
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

bool tv_ausschalten(bool denon_auch)
{
    DBG("TV aus: warte auf TV-Sperre");
    xSemaphoreTake(s_tv_lock, portMAX_DELAY);
    DBG("TV aus: Status '%s', Denon '%s', letztes KEY_POWER vor %.0f s", tv_letzter_status(), avr_power(),
        sekunden() - s_power_gesendet);
    bool ok = true;
    bool denon_vorher = !strcmp(avr_power(), "ON");
    char st[16];
    for (int i = 0; i < 3; i++) {
        strlcpy(st, tv_status_lesen(), sizeof(st));
        if (st[0] != '?') {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (st[0] == '?' && denon_vorher) {
        LOG("TV: Status unklar, Denon ist an - nehme an, der TV ist an");
        strcpy(st, "on");
    }
    if (sekunden() - s_power_gesendet < 20) {
        /* gerade erst ausgeschaltet, Statusseite meldet evtl. noch "on" - KEY_POWER ist ein
         * Umschalter, ein zweites wuerde ihn wieder EINschalten */
        LOG("TV: wurde gerade erst ausgeschaltet - sende nichts");
    } else if (strcmp(st, "on") != 0) {
        LOG("TV: ist schon aus (%s)", st);
    } else {
        LOG("TV: schalte aus");
        ok = tv_power();
        if (ok) {
            s_power_gesendet = sekunden();
            if (!tv_aus_bestaetigt(denon_vorher, 20)) {
                if (denon_vorher && !strcmp(avr_power(), "ON")) {
                    LOG("TV: TV und Denon nach 20 s noch an - Befehl kam wohl nicht an, nochmal");
                    ok = tv_power() && tv_aus_bestaetigt(true, 15);
                    s_power_gesendet = sekunden();
                } else {
                    LOG("TV: meldet nach 20 s noch 'on' - ohne Bestaetigung vom Denon nicht nachsenden");
                }
            }
        }
    }
    xSemaphoreGive(s_tv_lock);
    if (denon_auch && !strcmp(avr_power(), "ON")) {
        LOG("Denon: ist noch an - schalte ihn aus");
        avr_senden("PWSTANDBY");
    }
    return ok;
}

/* Der PC wird gerade geweckt: TV schon mal anstossen, damit er im Netz ist, wenn der PC
 * wach ist. Nur Wake-on-LAN - das kann ihn nie ausschalten. */
static void vorab_task(void *arg)
{
    LOG("TV: PC wird geweckt - schicke schon mal Wake-on-LAN");
    for (int i = 0; i < 3 && strcmp(s_tv_status, "on") != 0; i++) {
        tv_wol();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelete(NULL);
}

void tv_vorab_wecken(void)
{
    bool an = !strcmp(s_tv_status, "on") && sekunden() - s_power_gesendet > 20;
    if (!s_wlan_da || an) {
        return;                                   /* laeuft schon (z.B. Switch) */
    }
    s_vorab = sekunden();
    if (xTaskCreate(vorab_task, "tvvorab", 4096, NULL, 4, NULL) != pdPASS) {
        LOG("TV: Vorab-Wecken nicht moeglich (kein Speicher)");
    }
}

void tv_vorab_vergessen(void) { s_vorab = 0; }

/* Zuerst immer Wake-on-LAN: schaltet nur EIN, nie aus, und weckt den Samsung auch kurz
 * nach dem Ausschalten, wenn er auf KEY_POWER noch nicht reagiert. KEY_POWER (Umschalter)
 * erst, wenn er 3 s nach dem ersten Wake-on-LAN immer noch im Standby ist, und nie zweimal
 * hintereinander.
 * abbruch(): true = aufhoeren (z.B. "Alles aus" gedrueckt). Rueckgabe: 1 = eingeschaltet,
 * 2 = war schon an, 0 = nicht geklappt */
int tv_einschalten(bool (*abbruch)(void))
{
    xSemaphoreTake(s_tv_lock, portMAX_DELAY);
    int ergebnis = 0;
    bool power_zuletzt = false;
    bool vorab = s_vorab > 0 && sekunden() - s_vorab < 60;
    s_vorab = 0;
    for (int versuch = 1; versuch <= 10; versuch++) {
        if (abbruch && abbruch()) {
            LOG("TV: Einschalten abgebrochen");
            break;
        }
        const char *st = tv_status_lesen();
        if (!strcmp(st, "on")) {
            if (sekunden() - s_power_gesendet < 15) {
                LOG("TV: wurde gerade ausgeschaltet - warte");
                vTaskDelay(pdMS_TO_TICKS(3000));
                continue;
            }
            LOG("TV: ist an");
            ergebnis = versuch == 1 && !vorab ? 2 : 1;   /* vorab geweckt = wir waren das */
            break;
        }
        bool wol_lief = s_wol_erst && sekunden() - s_wol_zuletzt < 20 && sekunden() - s_wol_erst >= 3;
        if (!strcmp(st, "standby") && wol_lief && !power_zuletzt) {
            LOG("TV: Standby - sende KEY_POWER (Versuch %d)", versuch);
            tv_power_t(4000);
            power_zuletzt = true;
        } else {
            power_zuletzt = false;
            LOG("TV: %s - sende Wake-on-LAN (Versuch %d)", !strcmp(st, "standby") ? "Standby" : "nicht erreichbar", versuch);
            tv_wol();
        }
        if (tv_warten_auf("on", 3, false)) {
            LOG("TV: ist an");
            ergebnis = 1;
            break;
        }
    }
    if (!ergebnis) {
        LOG("TV: nicht angegangen (Status %s)", tv_letzter_status());
    }
    s_wol_erst = 0;
    xSemaphoreGive(s_tv_lock);
    return ergebnis;
}

/* Denon einschalten (falls noetig) und Eingang waehlen */
void avr_auf_eingang(const char *eingang)
{
    if (!eingang || !eingang[0]) {
        return;
    }
    if (strcmp(avr_power(), "ON") != 0) {
        avr_senden("PWON");
        vTaskDelay(pdMS_TO_TICKS(2000));          /* braucht kurz, bevor er Befehle annimmt */
    }
    avr_senden(eingang);
    LOG("Denon: Eingang %s", eingang);
}

/* --- Ping (PC, Switch-Dock) ---------------------------------------------------------------- */

typedef struct { SemaphoreHandle_t fertig; volatile int antworten; } ping_ctx_t;

static void ping_ok_cb(esp_ping_handle_t h, void *arg) { ((ping_ctx_t *)arg)->antworten++; }
static void ping_ende_cb(esp_ping_handle_t h, void *arg) { xSemaphoreGive(((ping_ctx_t *)arg)->fertig); }

/* true, sobald eine von 'versuche' Anfragen beantwortet wird (je 1 s Zeitlimit) */
bool netz_ping(const char *ip, int versuche)
{
    ip_addr_t ziel;
    if (!s_wlan_da || !ip || !ip[0] || !ipaddr_aton(ip, &ziel)) {
        return false;
    }
    ping_ctx_t ctx = {.fertig = xSemaphoreCreateBinary()};
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.target_addr = ziel;
    cfg.count = versuche;
    cfg.interval_ms = 300;
    cfg.timeout_ms = 1000;
    cfg.task_stack_size = 3072;
    esp_ping_callbacks_t cb = {.cb_args = &ctx, .on_ping_success = ping_ok_cb, .on_ping_end = ping_ende_cb};
    esp_ping_handle_t h;
    bool ok = false;
    if (esp_ping_new_session(&cfg, &cb, &h) == ESP_OK) {
        esp_ping_start(h);
        xSemaphoreTake(ctx.fertig, pdMS_TO_TICKS(versuche * 1500 + 2000));
        esp_ping_stop(h);
        esp_ping_delete_session(h);
        ok = ctx.antworten > 0;
    }
    vSemaphoreDelete(ctx.fertig);
    return ok;
}

void tv_befehl(const char *was)
{
    char *kopie = strdup(was);
    if (!kopie || xTaskCreate(tv_task, "tv", 8192, kopie, 4, NULL) != pdPASS) {
        free(kopie);
        LOG("TV: Befehl '%s' nicht ausgefuehrt - kein Speicher frei", was);
    }
}

/* --- Denon: dauerhafte Telnet-Verbindung, Zustand mitlesen ------------------------------------ */

static int s_avr = -1;
static SemaphoreHandle_t s_avr_lock;
static char s_pw[12], s_si[16], s_mv[8];
static bool s_mu;

static void avr_zeile(const char *z)
{
    if (!strncmp(z, "PW", 2)) {
        strlcpy(s_pw, z + 2, sizeof(s_pw));
        LOG("Denon: %s", strcmp(s_pw, "ON") == 0 ? "an" : "Standby");
    } else if (!strncmp(z, "SI", 2)) {
        if (strcmp(s_si, z + 2) != 0) {
            strlcpy(s_si, z + 2, sizeof(s_si));
            LOG("Denon: Eingang %s", s_si);
        }
    } else if (!strncmp(z, "MV", 2) && isdigit((unsigned char)z[2])) {
        /* "MV45" = 45, "MV455" = 45.5 */
        if (strlen(z + 2) == 3) {
            snprintf(s_mv, sizeof(s_mv), "%.2s.%c", z + 2, z[4]);
        } else {
            strlcpy(s_mv, z + 2, sizeof(s_mv));
        }
    } else if (!strcmp(z, "MUON")) {
        s_mu = true;
    } else if (!strcmp(z, "MUOFF")) {
        s_mu = false;
    }
}

static void avr_task(void *arg)
{
    char zeile[64];
    size_t len = 0;
    while (1) {
        const char *ip = konfig_text("denon.ip", "");
        if (!s_wlan_da || !ip[0]) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in ziel = {.sin_family = AF_INET, .sin_port = htons(23)};
        inet_pton(AF_INET, ip, &ziel.sin_addr);
        struct timeval tv = {.tv_sec = 5};
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(s, (struct sockaddr *)&ziel, sizeof(ziel)) != 0) {
            close(s);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        int an = 1;                               /* tote Verbindungen bemerken */
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &an, sizeof(an));
        xSemaphoreTake(s_avr_lock, portMAX_DELAY);
        s_avr = s;
        xSemaphoreGive(s_avr_lock);
        LOG("Denon: verbunden (%s)", ip);
        send(s, "PW?\r", 4, 0);
        send(s, "SI?\r", 4, 0);
        send(s, "MV?\r", 4, 0);
        send(s, "MU?\r", 4, 0);
        while (1) {
            char c;
            if (recv(s, &c, 1, 0) <= 0) {
                break;
            }
            if (c == '\r') {
                zeile[len] = 0;
                if (len) {
                    avr_zeile(zeile);
                }
                len = 0;
            } else if (len < sizeof(zeile) - 1) {
                zeile[len++] = c;
            }
        }
        xSemaphoreTake(s_avr_lock, portMAX_DELAY);
        s_avr = -1;
        xSemaphoreGive(s_avr_lock);
        close(s);
        LOG("Denon: Verbindung getrennt - neuer Versuch in 5 s");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

void avr_senden(const char *befehl)
{
    xSemaphoreTake(s_avr_lock, portMAX_DELAY);
    if (s_avr < 0) {
        LOG("Denon: nicht verbunden");
    } else {
        send(s_avr, befehl, strlen(befehl), 0);
        send(s_avr, "\r", 1, 0);
    }
    xSemaphoreGive(s_avr_lock);
}

bool avr_verbunden(void) { return s_avr >= 0; }
const char *avr_power(void) { return s_pw; }
const char *avr_eingang(void) { return s_si; }
const char *avr_lautstaerke(void) { return s_mv; }
bool avr_stumm(void) { return s_mu; }

const char *avr_zustand(void)
{
    static char text[96];
    if (s_avr < 0) {
        return "nicht verbunden";
    }
    snprintf(text, sizeof(text), "%s, Eingang %s, Lautstaerke %s%s",
             strcmp(s_pw, "ON") == 0 ? "an" : "Standby", s_si[0] ? s_si : "?",
             s_mv[0] ? s_mv : "?", s_mu ? ", stumm" : "");
    return text;
}

void avr_stumm_umschalten(void)
{
    avr_senden(s_mu ? "MUOFF" : "MUON");
    s_mu = !s_mu;                                 /* sofort merken, Denon bestaetigt gleich */
}

void avr_eingang_wechseln(int richtung)
{
    if (strcmp(s_pw, "ON") != 0) {
        LOG("Denon: im Standby - schalte nur ein");
        avr_senden("PWON");
        return;
    }
    konfig_sperren();
    cJSON *liste = cJSON_GetObjectItem(cJSON_GetObjectItem(konfig(), "denon"), "eingaenge");
    int n = cJSON_GetArraySize(liste), aktuell = -1;
    char gemeldet[20];
    snprintf(gemeldet, sizeof(gemeldet), "SI%s", s_si);
    for (int i = 0; i < n; i++) {
        const char *e = cJSON_GetArrayItem(liste, i)->valuestring;
        if (e && strncasecmp(gemeldet, e, strlen(e)) == 0) {
            aktuell = i;
            break;
        }
    }
    char ziel[20] = "";
    if (n > 0) {
        int naechster = aktuell < 0 ? 0 : (aktuell + richtung + n) % n;
        strlcpy(ziel, cJSON_GetArrayItem(liste, naechster)->valuestring, sizeof(ziel));
    }
    konfig_freigeben();
    if (!ziel[0]) {
        LOG("Denon: keine Eingaenge eingetragen");
        return;
    }
    LOG("Denon: wechsle zu %s", ziel);
    avr_senden(ziel);
    strlcpy(s_si, ziel + 2, sizeof(s_si));        /* fuer schnelles Mehrfachdruecken */
}

/* --- Start ------------------------------------------------------------------------------------------ */

void netz_start(void)
{
    s_avr_lock = xSemaphoreCreateMutex();
    s_tv_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wlan_ereignis, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wlan_ereignis, NULL);
    esp_wifi_set_mode(WIFI_MODE_STA);
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, konfig_text("wlan.ssid", ""), sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, konfig_text("wlan.pass", ""), sizeof(cfg.sta.password));
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);           /* noetig, solange Bluetooth mitlaeuft */

    if (mdns_init() == ESP_OK) {
        mdns_hostname_set("heimkino");
        mdns_instance_name_set("Heimkino ESP");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }
    xTaskCreate(wlan_waechter, "wlanw", 3072, NULL, 3, NULL);
    xTaskCreate(avr_task, "avr", 4096, NULL, 4, NULL);
    xTaskCreate(tv_waechter, "tvw", 6144, NULL, 3, NULL);
}
