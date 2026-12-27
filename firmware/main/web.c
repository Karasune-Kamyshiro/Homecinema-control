/* web.c - Weboberflaeche (http://heimkino.local) und JSON-Schnittstelle */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "heimkino.h"

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char fb_html_start[] asm("_binary_fb_html_start");
extern const char fb_html_end[] asm("_binary_fb_html_end");
extern const uint8_t icon192_start[] asm("_binary_icon192_png_start");
extern const uint8_t icon192_end[] asm("_binary_icon192_png_end");
extern const uint8_t icon512_start[] asm("_binary_icon512_png_start");
extern const uint8_t icon512_end[] asm("_binary_icon512_png_end");

#define PASS_PLATZHALTER "********"

static esp_err_t json_senden(httpd_req_t *req, char *text)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_sendstr(req, text ? text : "{}");
    free(text);
    return r;
}

static esp_err_t ok_senden(httpd_req_t *req, bool ok, const char *meldung)
{
    char text[160];
    snprintf(text, sizeof(text), "{\"ok\":%s,\"meldung\":\"%s\"}", ok ? "true" : "false", meldung);
    return json_senden(req, strdup(text));
}

static char *body_lesen(httpd_req_t *req, size_t max)
{
    if (req->content_len > max) {
        return NULL;
    }
    char *buf = malloc(req->content_len + 1);
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        got += r;
    }
    buf[got] = 0;
    return buf;
}

static int query_zahl(httpd_req_t *req, const char *name, int standard)
{
    char q[64], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, name, v, sizeof(v)) == ESP_OK) {
        return atoi(v);
    }
    return standard;
}

static bool query_text(httpd_req_t *req, const char *name, char *out, size_t len)
{
    char q[96];
    return httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
           httpd_query_key_value(q, name, out, len) == ESP_OK;
}

/* --- Seiten ----------------------------------------------------------------------------------- */

static esp_err_t seite(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

/* --- Virtuelle Fernbedienung (/fb) ------------------------------------------------------------
 * Die Seite schickt ueber einen WebSocket "d <code>" (gedrueckt), "h <code>" (noch gehalten,
 * alle 400 ms) und "u <code>" (losgelassen). Der ESP behandelt das genau wie die echte
 * Fernbedienung. Bleibt "h" aus (Handy gesperrt, WLAN weg), wird die Taste losgelassen. */

static esp_err_t seite_fb(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, fb_html_start, fb_html_end - fb_html_start - 1);
}

static esp_err_t manifest(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/manifest+json");
    return httpd_resp_sendstr(req,
        "{\"name\":\"Heimkino Fernbedienung\",\"short_name\":\"Heimkino\",\"start_url\":\"/fb\","
        "\"display\":\"standalone\",\"background_color\":\"#14161a\",\"theme_color\":\"#14161a\","
        "\"icons\":[{\"src\":\"/icon192.png\",\"sizes\":\"192x192\",\"type\":\"image/png\"},"
        "{\"src\":\"/icon512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\"}]}");
}

static esp_err_t icon(httpd_req_t *req)
{
    bool gross = strstr(req->uri, "512") != NULL;
    httpd_resp_set_type(req, "image/png");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return gross ? httpd_resp_send(req, (const char *)icon512_start, icon512_end - icon512_start)
                 : httpd_resp_send(req, (const char *)icon192_start, icon192_end - icon192_start);
}

#define MAX_VIRTUELL 8
typedef struct { bool aktiv; int fd; uint32_t code; double zuletzt; } virtuell_t;
static virtuell_t s_virt[MAX_VIRTUELL];
static portMUX_TYPE s_virt_mux = portMUX_INITIALIZER_UNLOCKED;

static void virtuell_ereignis(uint32_t code, bool gedrueckt)
{
    uint8_t roh[8] = {0};
    bool tastatur = (code >> 16) == 0x07;         /* 7xxxx = Tastatur, sonst Medientaste */
    if (tastatur && gedrueckt) {
        roh[2] = code & 0xff;
    }
    taste_ereignis(code, gedrueckt, tastatur, roh, 8);
}

static void virtuell(int fd, char was, uint32_t code)
{
    double jetzt = sekunden();
    int frei = -1, gefunden = -1;
    taskENTER_CRITICAL(&s_virt_mux);
    for (int i = 0; i < MAX_VIRTUELL; i++) {
        if (s_virt[i].aktiv && s_virt[i].fd == fd && s_virt[i].code == code) {
            gefunden = i;
        } else if (!s_virt[i].aktiv && frei < 0) {
            frei = i;
        }
    }
    bool druecken = false, loslassen = false;
    if (was == 'd' && gefunden < 0 && frei >= 0) {
        s_virt[frei] = (virtuell_t){true, fd, code, jetzt};
        druecken = true;
    } else if (was == 'h' && gefunden >= 0) {
        s_virt[gefunden].zuletzt = jetzt;
    } else if (was == 'u' && gefunden >= 0) {
        s_virt[gefunden].aktiv = false;
        loslassen = true;
    }
    taskEXIT_CRITICAL(&s_virt_mux);
    if (druecken || loslassen) {
        virtuell_ereignis(code, druecken);
    }
}

/* alle Tasten einer Verbindung loslassen (fd < 0: nur die ohne Lebenszeichen) */
static void virtuell_aufraeumen(int fd)
{
    double jetzt = sekunden();
    for (int i = 0; i < MAX_VIRTUELL; i++) {
        uint32_t code = 0;
        taskENTER_CRITICAL(&s_virt_mux);
        virtuell_t *v = &s_virt[i];
        if (v->aktiv && (fd >= 0 ? v->fd == fd : jetzt - v->zuletzt > 1.5)) {
            v->aktiv = false;
            code = v->code;
        }
        taskEXIT_CRITICAL(&s_virt_mux);
        if (code) {
            LOG("Virtuelle FB: %05lx losgelassen (Verbindung weg)", (unsigned long)code);
            virtuell_ereignis(code, false);
        }
    }
}

static void virtuell_waechter(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(250));
        virtuell_aufraeumen(-1);
    }
}

static void verbindung_zu(httpd_handle_t hd, int fd)
{
    virtuell_aufraeumen(fd);
    close(fd);
}

static esp_err_t api_ws(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        return ESP_OK;                            /* Handshake */
    }
    httpd_ws_frame_t f = {.type = HTTPD_WS_TYPE_TEXT};
    esp_err_t r = httpd_ws_recv_frame(req, &f, 0);
    if (r != ESP_OK || f.len == 0 || f.len > 32) {
        return r;
    }
    uint8_t buf[33] = {0};
    f.payload = buf;
    r = httpd_ws_recv_frame(req, &f, f.len);
    if (r != ESP_OK || f.type != HTTPD_WS_TYPE_TEXT) {
        return r;
    }
    /* "d c0041" */
    if (f.len >= 3 && buf[1] == ' ' && strchr("dhu", buf[0])) {
        uint32_t code = strtoul((char *)buf + 2, NULL, 16);
        if (code) {
            virtuell(httpd_req_to_sockfd(req), buf[0], code);
        }
    }
    return ESP_OK;
}

static esp_err_t api_status(httpd_req_t *req)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "version", FIRMWARE_VERSION);
    cJSON_AddNumberToObject(o, "laufzeit", (int)sekunden());
    cJSON_AddStringToObject(o, "usb", usb_zustand());
    cJSON_AddBoolToObject(o, "pc_hoert", usb_pc_hoert());
    cJSON *b = cJSON_AddObjectToObject(o, "ble");
    cJSON_AddStringToObject(b, "zustand", ble_zustand());
    cJSON_AddBoolToObject(b, "verbunden", ble_verbunden());
    cJSON_AddNumberToObject(b, "batterie", ble_batterie());
    cJSON *w = cJSON_AddObjectToObject(o, "wlan");
    cJSON_AddStringToObject(w, "zustand", wlan_zustand());
    cJSON_AddBoolToObject(w, "ap", wlan_ap_aktiv());
    cJSON *d = cJSON_AddObjectToObject(o, "denon");
    cJSON_AddBoolToObject(d, "verbunden", avr_verbunden());
    cJSON_AddStringToObject(d, "power", avr_power());
    cJSON_AddStringToObject(d, "eingang", avr_eingang());
    cJSON_AddStringToObject(d, "lautstaerke", avr_lautstaerke());
    cJSON_AddBoolToObject(d, "stumm", avr_stumm());
    cJSON_AddStringToObject(o, "pc", schlaf_zustand());
    cJSON *sp = cJSON_AddObjectToObject(o, "speicher");
    cJSON_AddNumberToObject(sp, "intern", heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(sp, "tief", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024);
    cJSON_AddNumberToObject(sp, "zusatz", heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    cJSON *t = cJSON_AddObjectToObject(o, "tv");
    cJSON_AddStringToObject(t, "status", tv_letzter_status());
    cJSON_AddBoolToObject(t, "gekoppelt", wert("tv_token")[0] != 0);
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return json_senden(req, text);
}

static esp_err_t api_konfig_lesen(httpd_req_t *req)
{
    bool export = query_zahl(req, "export", 0);
    konfig_sperren();
    cJSON *kopie = cJSON_Duplicate(konfig(), true);
    konfig_freigeben();
    cJSON *wl = cJSON_GetObjectItem(kopie, "wlan");
    if (!export && cJSON_GetObjectItem(wl, "pass")) {
        cJSON_ReplaceItemInObject(wl, "pass", cJSON_CreateString(PASS_PLATZHALTER));
    }
    if (export) {
        httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"heimkino-einstellungen.json\"");
    }
    char *text = cJSON_Print(kopie);
    cJSON_Delete(kopie);
    return json_senden(req, text);
}

static esp_err_t api_konfig_speichern(httpd_req_t *req)
{
    char *body = body_lesen(req, 48 * 1024);
    if (!body) {
        return ok_senden(req, false, "zu gross oder unvollstaendig");
    }
    cJSON *neu = cJSON_Parse(body);
    free(body);
    if (!neu) {
        return ok_senden(req, false, "kein gueltiges JSON");
    }
    /* Passwort-Platzhalter: altes Passwort behalten */
    char alt_ssid[64], alt_pass[96];
    strlcpy(alt_ssid, konfig_text("wlan.ssid", ""), sizeof(alt_ssid));
    strlcpy(alt_pass, konfig_text("wlan.pass", ""), sizeof(alt_pass));
    cJSON *wl = cJSON_GetObjectItem(neu, "wlan");
    cJSON *pass = cJSON_GetObjectItem(wl, "pass");
    if (cJSON_IsString(pass) && !strcmp(pass->valuestring, PASS_PLATZHALTER)) {
        cJSON_ReplaceItemInObject(wl, "pass", cJSON_CreateString(alt_pass));
    }
    char *text = cJSON_PrintUnformatted(neu);
    cJSON_Delete(neu);
    bool ok = konfig_ersetzen(text);
    if (ok) {
        konfig_sperren();
        log_debug_setzen(!cJSON_IsFalse(cJSON_GetObjectItem(konfig(), "debug")));
        konfig_freigeben();
    }
    free(text);
    if (ok && (strcmp(alt_ssid, konfig_text("wlan.ssid", "")) || strcmp(alt_pass, konfig_text("wlan.pass", "")))) {
        wlan_neu_verbinden();
    }
    return ok_senden(req, ok, ok ? "gespeichert" : "Einstellungen ungueltig");
}

static esp_err_t api_tasten(httpd_req_t *req)
{
    return json_senden(req, tasten_ereignisse_json(query_zahl(req, "seit", 0)));
}

static esp_err_t api_log(httpd_req_t *req)
{
    /* Zeile fuer Zeile senden: braucht kaum Speicher, egal wie voll das Log ist */
    int von, bis;
    log_bereich(query_zahl(req, "seit", 0), &von, &bis);
    char roh[140], aus[300];
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    snprintf(aus, sizeof(aus), "{\"nr\":%d,\"von\":%d,\"zeilen\":[", bis, von);
    esp_err_t r = httpd_resp_sendstr_chunk(req, aus);
    for (int nr = von; nr < bis && r == ESP_OK; nr++) {
        if (!log_holen(nr, roh, sizeof(roh))) {
            roh[0] = 0;                           /* inzwischen ueberschrieben */
        }
        size_t k = 0;
        if (nr > von) {
            aus[k++] = ',';
        }
        aus[k++] = '"';
        for (const char *p = roh; *p; p++) {
            if (*p == '"' || *p == '\\') {
                aus[k++] = '\\';
            }
            aus[k++] = (unsigned char)*p < 0x20 ? ' ' : *p;
        }
        aus[k++] = '"';
        aus[k] = 0;
        r = httpd_resp_sendstr_chunk(req, aus);
    }
    if (r == ESP_OK) {
        r = httpd_resp_sendstr_chunk(req, "]}");
    }
    return r == ESP_OK ? httpd_resp_sendstr_chunk(req, NULL) : r;
}

static esp_err_t api_aktion(httpd_req_t *req)
{
    char *body = body_lesen(req, 1024);
    if (!body) {
        return ok_senden(req, false, "fehlt");
    }
    aktion_testen(body);
    free(body);
    return ok_senden(req, true, "ausgefuehrt");
}

static esp_err_t api_tv(httpd_req_t *req)
{
    char was[16];
    if (!query_text(req, "was", was, sizeof(was))) {
        return ok_senden(req, false, "was?");
    }
    tv_befehl(was);
    return ok_senden(req, true, "gestartet");
}

static esp_err_t api_ble(httpd_req_t *req)
{
    char was[16];
    if (!query_text(req, "was", was, sizeof(was))) {
        return ok_senden(req, false, "was?");
    }
    if (!strcmp(was, "koppeln")) {
        ble_koppeln(query_zahl(req, "nr", -1));
    } else if (!strcmp(was, "vergessen")) {
        ble_vergessen();
    } else if (!strcmp(was, "funklog")) {
        hk_scan_log = query_zahl(req, "an", 0);
    }
    return ok_senden(req, true, "gestartet");
}

static void neustart_spaeter(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

static esp_err_t api_neustart(httpd_req_t *req)
{
    ok_senden(req, true, "startet neu");
    xTaskCreate(neustart_spaeter, "neustart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t api_update(httpd_req_t *req)
{
    const esp_partition_t *ziel = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t h;
    if (!ziel || esp_ota_begin(ziel, req->content_len, &h) != ESP_OK) {
        return ok_senden(req, false, "Update nicht moeglich");
    }
    LOG("Firmware-Update: %d Bytes ...", req->content_len);
    char *buf = malloc(4096);
    size_t rest = req->content_len;
    bool ok = true;
    while (rest > 0) {
        int r = httpd_req_recv(req, buf, rest < 4096 ? rest : 4096);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0 || esp_ota_write(h, buf, r) != ESP_OK) {
            ok = false;
            break;
        }
        rest -= r;
    }
    free(buf);
    if (!ok || esp_ota_end(h) != ESP_OK || esp_ota_set_boot_partition(ziel) != ESP_OK) {
        if (ok) {
            esp_ota_abort(h);
        }
        LOG("Firmware-Update fehlgeschlagen");
        return ok_senden(req, false, "Datei ungueltig oder Uebertragung abgebrochen");
    }
    LOG("Firmware-Update ok - starte neu");
    ok_senden(req, true, "ok, startet neu");
    xTaskCreate(neustart_spaeter, "neustart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

void web_start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 20;
    cfg.stack_size = 8192;
    cfg.recv_wait_timeout = 15;
    cfg.lru_purge_enable = true;
    cfg.max_open_sockets = 12;                    /* Handy + PC gleichzeitig (Browser oeffnen mehrere) */
    cfg.close_fn = verbindung_zu;
    httpd_handle_t srv;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        LOG("Webserver konnte nicht starten");
        return;
    }
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
    const httpd_uri_t seiten[] = {
        {"/", HTTP_GET, seite, NULL},
        {"/api/status", HTTP_GET, api_status, NULL},
        {"/api/konfig", HTTP_GET, api_konfig_lesen, NULL},
        {"/api/konfig", HTTP_POST, api_konfig_speichern, NULL},
        {"/api/tasten", HTTP_GET, api_tasten, NULL},
        {"/api/log", HTTP_GET, api_log, NULL},
        {"/api/aktion", HTTP_POST, api_aktion, NULL},
        {"/api/tv", HTTP_POST, api_tv, NULL},
        {"/api/ble", HTTP_POST, api_ble, NULL},
        {"/api/neustart", HTTP_POST, api_neustart, NULL},
        {"/api/update", HTTP_POST, api_update, NULL},
        {"/fb", HTTP_GET, seite_fb, NULL},
        {"/manifest.json", HTTP_GET, manifest, NULL},
        {"/icon192.png", HTTP_GET, icon, NULL},
        {"/icon512.png", HTTP_GET, icon, NULL},
        {.uri = "/ws", .method = HTTP_GET, .handler = api_ws, .is_websocket = true},
    };
    for (size_t i = 0; i < sizeof(seiten) / sizeof(seiten[0]); i++) {
        httpd_register_uri_handler(srv, &seiten[i]);
    }
    xTaskCreate(virtuell_waechter, "virt", 3072, NULL, 4, NULL);
}
