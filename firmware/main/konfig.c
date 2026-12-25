/* konfig.c - Konfiguration als JSON im Flash (NVS), Vorgabe = bisherige heimkino.py-Belegung */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "heimkino.h"

static const char VORGABE[] =
    "{"
    "\"wlan\":{\"ssid\":\"\",\"pass\":\"\"},"
    "\"tv\":{\"ip\":\"192.168.178.119\",\"mac\":\"04:CB:01:E0:1B:B8\"},"
    "\"schalten\":{\"aktiv\":true,\"pc_ip\":\"\",\"switch_ip\":\"192.168.178.114\","
    "\"eingang_steam\":\"SIGAME\",\"eingang_switch\":\"SIAUX1\"},"
    "\"denon\":{\"ip\":\"192.168.178.75\",\"eingaenge\":[\"SIGAME\",\"SIAUX1\"],\"intervall_ms\":150},"
    "\"lang_ms\":3000,"
    "\"fb_layout\":\"# Hoehe; Taste; Taste; ... (Name oder Code aus der Tastentabelle, - = Luecke)\\n"
    "56; Zurueck; Home; Menue\\n0\\n68; -; Hoch; -\\n68; Links; OK; Rechts\\n68; -; Runter; -\\n10\\n"
    "64; Leiser; Stumm; Lauter\\n64; VacuumTube; Jellyfin; VacuumStream\\n64; Tidal; Sammlung\","
    "\"wiederhol_ms\":0,"
    "\"maus_faktor\":2.5,"
    "\"unbekannte_tasten\":\"weiterleiten\","
    "\"pc_aktionen\":[\"vacuumtube\",\"jellyfin\",\"vacuumstream\",\"tidal\",\"installiert\",\"sammlung\","
    "\"home\",\"sprache\",\"app_vor\",\"app_zurueck\",\"power_menue\",\"aus_und_schlafen\",\"tunnel_sink\","
    "\"tv_an\",\"tv_aus\"],"
    "\"tasten\":["
    "{\"code\":\"c0041\",\"name\":\"OK\",\"weckt\":true,\"kurz\":{\"art\":\"taste\",\"ziel\":\"enter\"}},"
    "{\"code\":\"c0042\",\"name\":\"Hoch\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c0043\",\"name\":\"Runter\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c0044\",\"name\":\"Links\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c0045\",\"name\":\"Rechts\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c0224\",\"name\":\"Zurueck\",\"kurz\":{\"art\":\"taste\",\"ziel\":\"esc\"}},"
    "{\"code\":\"c0223\",\"name\":\"Home\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"home\"}},"
    "{\"code\":\"c0030\",\"name\":\"Power\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"power_menue\"},"
    "\"lang\":{\"art\":\"aus\"},\"lang_ms\":3000},"
    "{\"code\":\"c0040\",\"name\":\"Menue\",\"kurz\":{\"art\":\"pc\",\"name\":\"installiert\"}},"
    "{\"code\":\"7002a\",\"name\":\"Ruecktaste\",\"kurz\":{\"art\":\"pc\",\"name\":\"app_vor\"}},"
    "{\"code\":\"c00e9\",\"name\":\"Lauter\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c00ea\",\"name\":\"Leiser\",\"kurz\":{\"art\":\"taste\"}},"
    "{\"code\":\"c00e2\",\"name\":\"Stumm\",\"kurz\":{\"art\":\"denon_stumm\"}},"
    "{\"code\":\"c00b6\",\"name\":\"VacuumTube\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"vacuumtube\"}},"
    "{\"code\":\"c0196\",\"name\":\"Jellyfin\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"jellyfin\"}},"
    "{\"code\":\"c0221\",\"name\":\"VacuumStream\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"vacuumstream\"}},"
    "{\"code\":\"c0183\",\"name\":\"Tidal\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"tidal\"}},"
    "{\"code\":\"c00cd\",\"name\":\"Sammlung\",\"weckt\":true,\"kurz\":{\"art\":\"pc\",\"name\":\"sammlung\"}},"
    "{\"code\":\"c009c\",\"name\":\"P+\",\"kurz\":{\"art\":\"pc\",\"name\":\"app_vor\"}},"
    "{\"code\":\"c009d\",\"name\":\"P-\",\"kurz\":{\"art\":\"pc\",\"name\":\"app_zurueck\"}},"
    "{\"code\":\"c00cf\",\"name\":\"Sprache\",\"kurz\":{\"art\":\"pc\",\"name\":\"sprache\"}},"
    "{\"code\":\"c00b5\",\"name\":\"frei\",\"kurz\":{\"art\":\"nichts\"}}"
    "]}";

static cJSON *s_konfig;
static SemaphoreHandle_t s_lock;

void konfig_sperren(void) { xSemaphoreTakeRecursive(s_lock, portMAX_DELAY); }
void konfig_freigeben(void) { xSemaphoreGiveRecursive(s_lock); }
cJSON *konfig(void) { return s_konfig; }

static char *nvs_lesen(const char *key)
{
    nvs_handle_t h;
    if (nvs_open("heimkino", NVS_READONLY, &h) != ESP_OK) {
        return NULL;
    }
    size_t len = 0;
    char *text = NULL;
    if (nvs_get_blob(h, key, NULL, &len) == ESP_OK && len > 0) {
        text = malloc(len + 1);
        nvs_get_blob(h, key, text, &len);
        text[len] = 0;
    }
    nvs_close(h);
    return text;
}

static void nvs_schreiben(const char *key, const char *text)
{
    nvs_handle_t h;
    if (nvs_open("heimkino", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, key, text, strlen(text));
        nvs_commit(h);
        nvs_close(h);
    }
}

void konfig_laden(void)
{
    s_lock = xSemaphoreCreateRecursiveMutex();
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    char *text = nvs_lesen("konfig");
    s_konfig = text ? cJSON_Parse(text) : NULL;
    free(text);
    if (!s_konfig) {
        s_konfig = cJSON_Parse(VORGABE);
    }
    /* Felder, die in einer aelteren gespeicherten Fassung fehlen, aus der Vorgabe ergaenzen */
    cJSON *vorgabe = cJSON_Parse(VORGABE);
    cJSON *feld;
    cJSON_ArrayForEach(feld, vorgabe) {
        if (!cJSON_GetObjectItem(s_konfig, feld->string)) {
            cJSON_AddItemToObject(s_konfig, feld->string, cJSON_Duplicate(feld, true));
        }
    }
    cJSON_Delete(vorgabe);
}

static cJSON *finde(const char *pfad)
{
    char teil[32];
    cJSON *k = s_konfig;
    while (k && *pfad) {
        const char *punkt = strchr(pfad, '.');
        size_t n = punkt ? (size_t)(punkt - pfad) : strlen(pfad);
        if (n >= sizeof(teil)) {
            return NULL;
        }
        memcpy(teil, pfad, n);
        teil[n] = 0;
        k = cJSON_GetObjectItem(k, teil);
        pfad += n + (punkt ? 1 : 0);
    }
    return k;
}

const char *konfig_text(const char *pfad, const char *standard)
{
    static char puffer[8][160];
    static int naechster;
    konfig_sperren();
    cJSON *k = finde(pfad);
    const char *ergebnis = standard;
    if (cJSON_IsString(k)) {
        char *p = puffer[naechster];
        naechster = (naechster + 1) % 8;
        strlcpy(p, k->valuestring, sizeof(puffer[0]));
        ergebnis = p;
    }
    konfig_freigeben();
    return ergebnis;
}

int konfig_zahl(const char *pfad, int standard)
{
    konfig_sperren();
    cJSON *k = finde(pfad);
    int ergebnis = cJSON_IsNumber(k) ? (int)k->valuedouble : standard;
    konfig_freigeben();
    return ergebnis;
}

bool konfig_ersetzen(const char *json)
{
    cJSON *neu = cJSON_Parse(json);
    if (!cJSON_IsObject(neu) || !cJSON_IsArray(cJSON_GetObjectItem(neu, "tasten"))) {
        cJSON_Delete(neu);
        return false;
    }
    konfig_sperren();
    cJSON *alt = s_konfig;
    s_konfig = neu;
    char *text = cJSON_PrintUnformatted(neu);
    nvs_schreiben("konfig", text);
    free(text);
    cJSON_Delete(alt);
    konfig_freigeben();
    LOG("Einstellungen gespeichert");
    return true;
}

char *konfig_als_text(void)
{
    konfig_sperren();
    char *text = cJSON_Print(s_konfig);
    konfig_freigeben();
    return text;
}

/* --- kleine Einzelwerte (TV-Token) -------------------------------------------------------- */

const char *wert(const char *key)
{
    static char puffer[4][128];
    static int naechster;
    char *p = puffer[naechster];
    naechster = (naechster + 1) % 4;
    p[0] = 0;
    nvs_handle_t h;
    if (nvs_open("heimkino", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(puffer[0]);
        if (nvs_get_str(h, key, p, &len) != ESP_OK) {
            p[0] = 0;
        }
        nvs_close(h);
    }
    return p;
}

void wert_setzen(const char *key, const char *v)
{
    nvs_handle_t h;
    if (nvs_open("heimkino", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_str(h, key, v);
        nvs_commit(h);
        nvs_close(h);
    }
}
