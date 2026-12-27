/* heimkino-esp - Heimkino-Zentrale auf dem XIAO ESP32S3
 *
 *  - haelt die Fernbedienung (UR02) per Bluetooth und gibt ihre Tasten an den PC weiter
 *  - weckt den PC nur bei Tasten, die "weckt" haben
 *  - schaltet Denon und TV selbst (auch wenn der PC schlaeft)
 *  - meldet Steam-Aktionen per USB an heimkino.py ("@AKTION name")
 *  - Weboberflaeche unter http://heimkino.local zum Einstellen
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdarg.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include <time.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "heimkino.h"

double sekunden(void) { return esp_timer_get_time() / 1e6; }

/* --- Log -------------------------------------------------------------------------------------- */

/* Das Log liegt in einem Speicherbereich, der einen Neustart des ESP (Update, Absturz)
 * uebersteht - nur Strom weg loescht es. */
#define LOG_ZEILEN 250
#define LOG_MAGIC 0x4c4f4721
static __NOINIT_ATTR char s_log[LOG_ZEILEN][140];
static __NOINIT_ATTR int s_log_nr;
static __NOINIT_ATTR uint32_t s_log_magic;
static SemaphoreHandle_t s_log_lock;
static volatile bool s_debug = true;
static volatile bool s_zeit_ok;                   /* Uhrzeit aus dem Netz geholt */

void log_zeit_ok(void) { s_zeit_ok = true; }

static void log_vzeile(const char *vorne, const char *fmt, va_list ap)
{
    char text[140];
    time_t t = time(NULL);
    int n;
    if (s_zeit_ok && t > 1700000000) {            /* Uhrzeit aus dem Netz ist da (nach einem
                                                     Neustart ist die alte Uhr ungenau) */
        struct tm tm;
        localtime_r(&t, &tm);
        n = snprintf(text, sizeof(text), "[%02d.%02d. %02d:%02d:%02d] %s", tm.tm_mday, tm.tm_mon + 1,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, vorne);
    } else {
        n = snprintf(text, sizeof(text), "[%8.1f] %s", sekunden(), vorne);
    }
    vsnprintf(text + n, sizeof(text) - n, fmt, ap);
    printf("%s\r\n", text);
    if (s_log_lock && xSemaphoreTake(s_log_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        strcpy(s_log[s_log_nr % LOG_ZEILEN], text);
        s_log_nr++;
        xSemaphoreGive(s_log_lock);
    }
}

void log_zeile(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_vzeile("", fmt, ap);
    va_end(ap);
}

/* ausfuehrliches Log (Weboberflaeche -> Log -> "Ausführlich"), Zeilen mit "· " */
void log_debug(const char *fmt, ...)
{
    if (!s_debug) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    log_vzeile("· ", fmt, ap);
    va_end(ap);
}

void log_debug_setzen(bool an) { s_debug = an; }
bool log_debug_an(void) { return s_debug; }

static void log_anfangen(void)
{
    if (s_log_magic != LOG_MAGIC || s_log_nr < 0) {
        memset(s_log, 0, sizeof(s_log));
        s_log_nr = 0;
        s_log_magic = LOG_MAGIC;
    } else {
        for (int i = 0; i < LOG_ZEILEN; i++) {
            s_log[i][139] = 0;                    /* Sicherheit nach einem Absturz */
        }
    }
}

static const char *neustart_grund(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "Strom an";
    case ESP_RST_SW: return "Neustart (Update/Weboberflaeche)";
    case ESP_RST_PANIC: return "ABSTURZ";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "ABSTURZ (Watchdog)";
    case ESP_RST_BROWNOUT: return "Spannung eingebrochen";
    case ESP_RST_USB: return "USB-Reset";
    default: return "unbekannt";
    }
}

/* Eine Zeile holen; false = schon ueberschrieben oder noch nicht da */
bool log_holen(int nr, char *out, size_t n)
{
    bool ok = false;
    if (xSemaphoreTake(s_log_lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        if (nr >= 0 && nr < s_log_nr && nr >= s_log_nr - LOG_ZEILEN) {
            strlcpy(out, s_log[nr % LOG_ZEILEN], n);
            ok = true;
        }
        xSemaphoreGive(s_log_lock);
    }
    return ok;
}

void log_bereich(int seit, int *von, int *bis)
{
    int nr = s_log_nr;
    *bis = nr;
    *von = seit > nr || seit < 0 ? nr : seit;
    if (*von < nr - LOG_ZEILEN) {
        *von = nr - LOG_ZEILEN;
    }
}

/* --- Konsole (USB) fuer Notfaelle - normal wird alles ueber die Weboberflaeche eingestellt --- */

static void status_ausgeben(void)
{
    printf("\r\n  Heimkino ESP %s, laeuft seit %.0f s\r\n", FIRMWARE_VERSION, sekunden());
    printf("  USB:        %s\r\n", usb_zustand());
    printf("  Bluetooth:  %s\r\n", ble_zustand());
    printf("  WLAN:       %s%s\r\n", wlan_zustand(), wlan_ap_aktiv() ? " (+ Einrichtungs-Netz)" : "");
    printf("  Denon:      %s\r\n", avr_zustand());
    printf("  Oberflaeche: http://heimkino.local  bzw. http://%s\r\n\r\n", wlan_ip());
}

static QueueHandle_t s_befehle;

static void befehl(char *zeile)
{
    char *w[4] = {0};
    int n = 0;
    for (char *p = strtok(zeile, " "); p && n < 4; p = strtok(NULL, " ")) {
        w[n++] = p;
    }
    if (n == 0 || w[0][0] == '@') {
        return;                                   /* Meldungen von heimkino.py: derzeit keine */
    }
    if (!strcmp(w[0], "status")) {
        status_ausgeben();
    } else if (!strcmp(w[0], "wlan") && n >= 3) {
        /* Notweg: WLAN ueber die Konsole setzen */
        konfig_sperren();
        cJSON *wl = cJSON_GetObjectItem(konfig(), "wlan");
        cJSON_ReplaceItemInObject(wl, "ssid", cJSON_CreateString(w[1]));
        cJSON_ReplaceItemInObject(wl, "pass", cJSON_CreateString(w[2]));
        char *text = cJSON_PrintUnformatted(konfig());
        konfig_freigeben();
        konfig_ersetzen(text);
        free(text);
        wlan_neu_verbinden();
    } else if (!strcmp(w[0], "koppeln")) {
        ble_koppeln(n >= 2 ? atoi(w[1]) : -1);
    } else if (!strcmp(w[0], "neustart")) {
        esp_restart();
    } else {
        printf("Befehle: status | wlan <name> <passwort> | koppeln [nr] | neustart\r\n"
               "Alles andere in der Weboberflaeche: http://heimkino.local\r\n");
    }
}

static void zeile_empfangen(char *zeile)
{
    char *kopie = strdup(zeile);
    if (xQueueSend(s_befehle, &kopie, 0) != pdTRUE) {
        free(kopie);
    }
}

void app_main(void)
{
    log_anfangen();
    s_log_lock = xSemaphoreCreateMutex();
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);   /* deutsche Zeit fuers Log */
    tzset();
    s_befehle = xQueueCreate(8, sizeof(char *));
    konfig_laden();

    /* neue Firmware als gut markieren (wichtig nach einem Update ueber die Oberflaeche) */
    esp_ota_mark_app_valid_cancel_rollback();

    usb_start(zeile_empfangen);
    tasten_start();
    schlaf_start();
    netz_start();
    ble_start();
    web_start();
    esp_log_level_set("*", ESP_LOG_WARN);
    /* Bluedroid meldet bei jedem Audio-Paket der Sprachtaste einen harmlosen Fehler */
    esp_log_level_set("BT_BTM", ESP_LOG_NONE);
    LOG("===== Heimkino ESP %s gestartet - Grund: %s =====", FIRMWARE_VERSION, neustart_grund());
    konfig_sperren();
    log_debug_setzen(!cJSON_IsFalse(cJSON_GetObjectItem(konfig(), "debug")));
    konfig_freigeben();

    bool begruesst = false;
    double speicher_um = 0;
    size_t gewarnt = SIZE_MAX;
    while (1) {
        char *zeile;
        if (xQueueReceive(s_befehle, &zeile, pdMS_TO_TICKS(500)) == pdTRUE) {
            befehl(zeile);
            free(zeile);
        }
        if (sekunden() - speicher_um > 60) {      /* Speicher im Blick behalten */
            bool erst = speicher_um == 0;
            speicher_um = sekunden();
            size_t min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
            if (erst || (min < 20000 && min + 2000 < gewarnt)) {
                gewarnt = min;
                LOG("Speicher: intern %u KB frei (Tiefststand %u KB, groesster Block %u KB), Zusatz %u KB frei",
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024), (unsigned)(min / 1024),
                    (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                    (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            }
        }
        if (!begruesst && usb_bereit() && sekunden() > 4) {
            begruesst = true;
            status_ausgeben();
        }
    }
}
