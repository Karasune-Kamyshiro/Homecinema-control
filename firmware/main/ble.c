/* ble.c - Fernbedienung per Bluetooth LE: koppeln, verbinden halten, Tasten auswerten */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"
#include "esp_hidh.h"
#include "esp_hid_gap.h"
#include "heimkino.h"

extern bool (*hk_ist_gekoppelt)(const uint8_t *bda);

static int s_batterie = -1;

static esp_hidh_dev_t *s_dev;
static volatile bool s_verbunden;
static char s_name[40];
static double s_t_verbunden, s_t_getrennt, s_t_letzte_taste;
static bool s_erste_taste;
static QueueHandle_t s_auftraege;

/* letzte Suchergebnisse fuer "koppeln <nr>" */
typedef struct { uint8_t bda[6]; uint8_t typ; char name[32]; int rssi; } fund_t;
static fund_t s_funde[10];
static int s_anzahl_funde;

#define BDA_FMT "%02x:%02x:%02x:%02x:%02x:%02x"
#define BDA_ARG(b) b[0], b[1], b[2], b[3], b[4], b[5]

/* --- gekoppelte Geraete ------------------------------------------------------------ */

static int bonds(esp_ble_bond_dev_t *liste, int max)
{
    int n = esp_ble_get_bond_device_num();
    if (n <= 0 || liste == NULL) {
        return n < 0 ? 0 : n;
    }
    if (n > max) {
        n = max;
    }
    esp_ble_get_bond_device_list(&n, liste);
    return n;
}

static bool ist_gekoppelt(const uint8_t *bda)
{
    esp_ble_bond_dev_t liste[8];
    int n = bonds(liste, 8);
    for (int i = 0; i < n; i++) {
        if (memcmp(liste[i].bd_addr, bda, 6) == 0) {
            return true;
        }
    }
    return false;
}

/* --- Berichte der Fernbedienung in Tasten zerlegen ----------------------------------------- */

static uint8_t s_alte_tasten[6];
static uint16_t s_alte_medien;
static bool s_mausformat_gezeigt;

static void gedrueckt_merken(void)
{
    double jetzt = sekunden();
    if (s_erste_taste) {
        LOG("Bluetooth: erste Taste %.0f ms nach dem Verbinden", (jetzt - s_t_verbunden) * 1000);
        s_erste_taste = false;
    }
    s_t_letzte_taste = jetzt;
}

static void tastatur_bericht(const uint8_t *d, size_t len)
{
    if (len < 7) {
        return;
    }
    uint8_t bericht[8] = {0};
    if (len >= 8) {
        memcpy(bericht, d, 8);
    } else {                                      /* ohne reserviertes Byte */
        bericht[0] = d[0];
        memcpy(bericht + 2, d + 1, 6);
    }
    const uint8_t *neu = bericht + 2;
    for (int i = 0; i < 6; i++) {
        if (s_alte_tasten[i] && !memchr(neu, s_alte_tasten[i], 6)) {
            taste_ereignis(0x70000 | s_alte_tasten[i], false, true, bericht, 8);
        }
    }
    for (int i = 0; i < 6; i++) {
        if (neu[i] && !memchr(s_alte_tasten, neu[i], 6)) {
            gedrueckt_merken();
            taste_ereignis(0x70000 | neu[i], true, true, bericht, 8);
        }
    }
    memcpy(s_alte_tasten, neu, 6);
}

/* --- Sprachtaste (Google ATV Voice) ---------------------------------------------------------
 * Die UR02 meldet die Sprachtaste nicht als normale Taste, sondern ueber einen eigenen
 * Dienst und schickt danach ~20 s Audio. Der ESP macht daraus die Taste c00cf ("Sprache")
 * und schliesst die Audio-Sitzung gleich wieder. */

#define SPRACH_CODE 0xcf
static double s_t_sprache;                        /* letzte Sprachtaste, egal woher */
static portMUX_TYPE s_sprach_mux = portMUX_INITIALIZER_UNLOCKED;

static void sprache_gedrueckt(const char *quelle)
{
    /* Taste (HID-Host) und Sprachdienst (GATT) kommen aus zwei verschiedenen Tasks fast
     * gleichzeitig an - Pruefen und Merken deshalb in einem Stueck, sonst kommen beide durch */
    double jetzt = sekunden();
    bool doppelt;
    taskENTER_CRITICAL(&s_sprach_mux);
    doppelt = jetzt - s_t_sprache < 1.5;
    if (!doppelt) {
        s_t_sprache = jetzt;
    }
    taskEXIT_CRITICAL(&s_sprach_mux);
    if (doppelt) {
        return;                                   /* dieselbe Taste kam schon auf dem anderen Weg */
    }
    gedrueckt_merken();
    LOG("Bluetooth: Sprachtaste (%s)", quelle);
    taste_ereignis(0xC0000 | SPRACH_CODE, true, false, NULL, 0);
    taste_ereignis(0xC0000 | SPRACH_CODE, false, false, NULL, 0);
}

static void medien_bericht(const uint8_t *d, size_t len)
{
    uint16_t usage = len >= 2 ? (d[0] | (d[1] << 8)) : (len ? d[0] : 0);
    if (usage == s_alte_medien) {
        return;
    }
    if (usage == SPRACH_CODE || (usage == 0 && s_alte_medien == SPRACH_CODE)) {
        if (usage) {
            sprache_gedrueckt("Taste");
        }
        s_alte_medien = usage;
        return;
    }
    if (s_alte_medien) {
        taste_ereignis(0xC0000 | s_alte_medien, false, false, NULL, 0);
    }
    if (usage) {
        gedrueckt_merken();
        taste_ereignis(0xC0000 | usage, true, false, NULL, 0);
    }
    s_alte_medien = usage;
}

static void maus_bericht(const uint8_t *d, size_t len)
{
    if (!s_mausformat_gezeigt) {
        LOG("Bluetooth: Maus meldet sich (%u Bytes pro Bewegung)", (unsigned)len);
        s_mausformat_gezeigt = true;
    }
    maus_ereignis(d, len);
}

/* GATT-Merkmale des Sprachdienstes (128-Bit-UUIDs, Bytes rueckwaerts) */
#define ATV_UUID(x) {0x64, 0xb6, 0x17, 0xf6, 0x01, 0xaf, 0x7d, 0xbc, 0x05, 0x4f, 0x21, 0x5a, x, 0x00, 0x5e, 0xab}
static const uint8_t ATV_TX[16] = ATV_UUID(0x02);     /* Befehle ESP -> FB */
static const uint8_t ATV_AUDIO[16] = ATV_UUID(0x03);  /* Audio FB -> ESP */
static const uint8_t ATV_CTL[16] = ATV_UUID(0x04);    /* Meldungen FB -> ESP */
#define ATV_AUDIO_STOP 0x00
#define ATV_AUDIO_START 0x04
#define ATV_SEARCH 0x08
#define ATV_MIC_CLOSE 0x0d

static esp_gatt_if_t s_gattc_if;
static uint16_t s_conn_id;
static esp_bd_addr_t s_bda;
static uint16_t s_h_tx, s_h_audio, s_h_ctl, s_h_ctl_ccc;
static volatile bool s_atv_einrichten;
static int s_sid = -1;                            /* offene Audio-Sitzung */
static double s_schliessen_um;
static int s_schliess_versuche;
static uint32_t s_audio_pakete;

static bool eigener_griff(uint16_t h)
{
    return h && (h == s_h_tx || h == s_h_audio || h == s_h_ctl || h == s_h_ctl_ccc);
}

static uint16_t merkmal_suchen(const uint8_t *uuid128)
{
    esp_bt_uuid_t uuid = {.len = ESP_UUID_LEN_128};
    memcpy(uuid.uuid.uuid128, uuid128, 16);
    esp_gattc_char_elem_t e;
    uint16_t n = 1;
    if (esp_ble_gattc_get_char_by_uuid(s_gattc_if, s_conn_id, 0x0001, 0xffff, uuid, &e, &n) == ESP_GATT_OK && n) {
        return e.char_handle;
    }
    return 0;
}

static void atv_einrichten(void)
{
    s_h_tx = merkmal_suchen(ATV_TX);
    s_h_audio = merkmal_suchen(ATV_AUDIO);
    s_h_ctl = merkmal_suchen(ATV_CTL);
    if (!s_h_ctl) {
        LOG("Bluetooth: kein Sprachdienst gefunden");
        return;
    }
    esp_bt_uuid_t ccc = {.len = ESP_UUID_LEN_16, .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG};
    esp_gattc_descr_elem_t d;
    uint16_t n = 1;
    if (esp_ble_gattc_get_descr_by_char_handle(s_gattc_if, s_conn_id, s_h_ctl, ccc, &d, &n) == ESP_GATT_OK && n) {
        s_h_ctl_ccc = d.handle;
    }
    esp_ble_gattc_register_for_notify(s_gattc_if, s_bda, s_h_ctl);
    if (s_h_audio) {
        esp_ble_gattc_register_for_notify(s_gattc_if, s_bda, s_h_audio);   /* nur zum Wegwerfen */
    }
    if (s_h_ctl_ccc) {
        uint8_t an[2] = {0x01, 0x00};
        esp_ble_gattc_write_char_descr(s_gattc_if, s_conn_id, s_h_ctl_ccc, 2, an,
                                       ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NO_MITM);
    }
    LOG("Bluetooth: Sprachdienst aktiv%s", s_h_tx ? "" : " (ohne Befehls-Merkmal - Sitzungen bleiben offen)");
}

static void atv_meldung(const uint8_t *v, uint16_t len)
{
    if (!len) {
        return;
    }
    if (v[0] == ATV_SEARCH) {
        sprache_gedrueckt("Sprachdienst");
    } else if (v[0] == ATV_AUDIO_START) {
        int sid = len > 3 ? v[3] : 0;
        sprache_gedrueckt("Sprachdienst");
        if (sid != s_sid) {
            s_sid = sid;
            s_audio_pakete = 0;
            s_schliess_versuche = 0;
            s_schliessen_um = sekunden() + 0.3;   /* zu frueh ignoriert die FB den Befehl */
        }
    } else if (v[0] == ATV_AUDIO_STOP && s_sid >= 0) {
        LOG("Bluetooth: Audio-Sitzung geschlossen (%lu Pakete, %d Versuch(e))",
            (unsigned long)s_audio_pakete, s_schliess_versuche);
        s_sid = -1;
    }
}

/* aus ble_task: offene Sitzung schliessen, sonst nimmt die FB ~20 s keinen Sprachdruck an */
static void atv_pruefen(void)
{
    if (s_atv_einrichten) {
        s_atv_einrichten = false;
        atv_einrichten();
    }
    if (s_sid < 0 || !s_h_tx || sekunden() < s_schliessen_um) {
        return;
    }
    if (s_schliess_versuche >= 3) {
        LOG("Bluetooth: Audio-Sitzung laesst sich nicht schliessen");
        s_sid = -1;
        return;
    }
    uint8_t cmd[2] = {ATV_MIC_CLOSE, (uint8_t)s_sid};
    esp_ble_gattc_write_char(s_gattc_if, s_conn_id, s_h_tx, 2, cmd, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NO_MITM);
    s_schliess_versuche++;
    s_schliessen_um = sekunden() + 0.3;
}

/* Alle GATT-Ereignisse kommen hier an: die des Sprachdienstes behalten wir, der Rest
 * geht an den HID-Host. Wichtig: dessen Bestaetigungen (REG_FOR_NOTIFY, WRITE_*) duerfen
 * ihn nicht erreichen, sonst haelt er sie fuer Antworten auf seine eigenen Anfragen. */
static void gattc_ereignis(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    switch (ev) {
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status == ESP_GATT_OK) {
            s_gattc_if = gif;
            s_conn_id = p->open.conn_id;
            memcpy(s_bda, p->open.remote_bda, 6);
            s_h_tx = s_h_audio = s_h_ctl = s_h_ctl_ccc = 0;
            s_sid = -1;
        }
        break;
    case ESP_GATTC_NOTIFY_EVT:
        if (p->notify.handle == s_h_ctl && s_h_ctl) {
            atv_meldung(p->notify.value, p->notify.value_len);
            return;
        }
        if (p->notify.handle == s_h_audio && s_h_audio) {
            s_audio_pakete++;
            return;
        }
        break;
    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
        if (eigener_griff(p->reg_for_notify.handle)) {
            return;
        }
        break;
    case ESP_GATTC_WRITE_DESCR_EVT:
    case ESP_GATTC_WRITE_CHAR_EVT:
        if (eigener_griff(p->write.handle)) {
            if (p->write.status != ESP_GATT_OK) {
                LOG("Bluetooth: Sprachdienst-Schreiben fehlgeschlagen (0x%x)", p->write.status);
            }
            return;
        }
        break;
    default:
        break;
    }
    esp_hidh_gattc_event_handler(ev, gif, p);
}

/* --- Ereignisse vom HID-Host --------------------------------------------------------- */

static void hidh_ereignis(void *arg, esp_event_base_t base, int32_t id, void *daten)
{
    esp_hidh_event_data_t *p = (esp_hidh_event_data_t *)daten;
    switch ((esp_hidh_event_t)id) {
    case ESP_HIDH_OPEN_EVENT:
        if (p->open.status != ESP_OK) {
            LOG("Bluetooth: Verbinden fehlgeschlagen");
            break;
        }
        s_dev = p->open.dev;
        s_verbunden = true;
        s_erste_taste = true;
        s_mausformat_gezeigt = false;
        memset(s_alte_tasten, 0, 6);
        s_alte_medien = 0;
        s_t_verbunden = sekunden();
        strlcpy(s_name, esp_hidh_dev_name_get(s_dev) ? esp_hidh_dev_name_get(s_dev) : "?", sizeof(s_name));
        if (s_t_getrennt > 0) {
            LOG("Bluetooth: '%s' verbunden (%.1f s nach der Trennung)", s_name, s_t_verbunden - s_t_getrennt);
        } else {
            LOG("Bluetooth: '%s' verbunden", s_name);
        }
        s_atv_einrichten = true;                  /* HID-Host ist fertig - Sprachdienst dazu */
        break;
    case ESP_HIDH_CLOSE_EVENT:
        s_verbunden = false;
        s_dev = NULL;
        s_h_tx = s_h_audio = s_h_ctl = s_h_ctl_ccc = 0;
        s_sid = -1;
        s_t_getrennt = sekunden();
        LOG("Bluetooth: '%s' getrennt (letzte Taste vor %.1f s, verbunden war sie %.1f s)", s_name,
            s_t_letzte_taste > 0 ? s_t_getrennt - s_t_letzte_taste : -1.0, s_t_getrennt - s_t_verbunden);
        break;
    case ESP_HIDH_BATTERY_EVENT:
        s_batterie = p->battery.level;
        LOG("Bluetooth: Batterie %d %%", p->battery.level);
        break;
    case ESP_HIDH_INPUT_EVENT:
        switch (p->input.usage) {
        case ESP_HID_USAGE_KEYBOARD:
            tastatur_bericht(p->input.data, p->input.length);
            break;
        case ESP_HID_USAGE_CCONTROL:
            medien_bericht(p->input.data, p->input.length);
            break;
        case ESP_HID_USAGE_MOUSE:
            maus_bericht(p->input.data, p->input.length);
            break;
        default: {
            char hex[100] = "";
            for (size_t i = 0; i < p->input.length && i < 30; i++) {
                snprintf(hex + strlen(hex), sizeof(hex) - strlen(hex), "%02x ", p->input.data[i]);
            }
            LOG("Bluetooth: Meldung %s, ID %u: %s", esp_hid_usage_str(p->input.usage),
                p->input.report_id, hex);
        }
        }
        break;
    default:
        break;
    }
}

/* --- Koppeln, Verbindung halten ----------------------------------------------------- */

static void suchen_und_koppeln(int nummer)
{
    if (nummer < 0) {
        LOG("Suche 10 s nach Fernbedienungen - Fernbedienung jetzt in den Kopplungsmodus bringen");
        size_t n = 0;
        esp_hid_scan_result_t *ergebnisse = NULL;
        esp_hid_scan(10, &n, &ergebnisse);
        s_anzahl_funde = 0;
        for (esp_hid_scan_result_t *r = ergebnisse; r && s_anzahl_funde < 10; r = r->next) {
            fund_t *f = &s_funde[s_anzahl_funde++];
            memcpy(f->bda, r->bda, 6);
            f->typ = r->ble.addr_type;
            f->rssi = r->rssi;
            strlcpy(f->name, r->name ? r->name : "(ohne Namen)", sizeof(f->name));
            LOG("  %d: %s  " BDA_FMT "  Signal %d", s_anzahl_funde, f->name, BDA_ARG(f->bda), f->rssi);
        }
        esp_hid_scan_results_free(ergebnisse);
        if (s_anzahl_funde == 0) {
            LOG("Nichts gefunden. Kopplungsmodus aktiv? Nochmal: koppeln");
            return;
        }
        if (s_anzahl_funde > 1) {
            LOG("Mehrere gefunden - waehlen mit: koppeln <nummer>");
            return;
        }
        nummer = 1;
    }
    if (nummer < 1 || nummer > s_anzahl_funde) {
        LOG("Ungueltige Nummer - erst 'koppeln' ohne Nummer");
        return;
    }
    fund_t *f = &s_funde[nummer - 1];
    LOG("Verbinde mit %s ...", f->name);
    esp_hidh_dev_open(f->bda, ESP_HID_TRANSPORT_BLE, f->typ);
}

static void ble_task(void *arg)
{
    while (1) {
        int nummer;
        if (xQueueReceive(s_auftraege, &nummer, 0) == pdTRUE) {
            suchen_und_koppeln(nummer);
            continue;
        }
        if (s_verbunden || bonds(NULL, 0) == 0) {
            if (s_verbunden) {
                atv_pruefen();
            }
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        /* getrennt, aber gekoppelt: kurz lauschen, ob sie sich meldet, dann verbinden */
        size_t n = 0;
        esp_hid_scan_result_t *ergebnisse = NULL;
        esp_hid_scan(2, &n, &ergebnisse);
        for (esp_hid_scan_result_t *r = ergebnisse; r; r = r->next) {
            if (ist_gekoppelt(r->bda)) {
                LOG("Bluetooth: gekoppelte Fernbedienung meldet sich (" BDA_FMT ") - verbinde", BDA_ARG(r->bda));
                esp_hidh_dev_open(r->bda, ESP_HID_TRANSPORT_BLE, r->ble.addr_type);
                break;
            }
        }
        esp_hid_scan_results_free(ergebnisse);
    }
}

void ble_koppeln(int nummer)
{
    xQueueSend(s_auftraege, &nummer, 0);
}

void ble_vergessen(void)
{
    if (s_dev) {
        esp_hidh_dev_close(s_dev);
    }
    esp_ble_bond_dev_t liste[8];
    int n = bonds(liste, 8);
    for (int i = 0; i < n; i++) {
        esp_ble_remove_bond_device(liste[i].bd_addr);
    }
    LOG("Bluetooth: %d Kopplung(en) geloescht", n);
}

const char *ble_zustand(void)
{
    static char text[96];
    esp_ble_bond_dev_t liste[8];
    int n = bonds(liste, 8);
    if (s_verbunden) {
        snprintf(text, sizeof(text), "verbunden mit '%s'", s_name);
    } else if (n) {
        snprintf(text, sizeof(text), "getrennt, %d gekoppelt (" BDA_FMT ") - warte auf Meldung", n,
                 BDA_ARG(liste[0].bd_addr));
    } else {
        snprintf(text, sizeof(text), "nichts gekoppelt - 'koppeln'");
    }
    return text;
}

void ble_start(void)
{
    s_auftraege = xQueueCreate(4, sizeof(int));
    hk_ist_gekoppelt = ist_gekoppelt;
    ESP_ERROR_CHECK(esp_hid_gap_init(HIDH_BLE_MODE));
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(gattc_ereignis));
    esp_hidh_config_t cfg = {
        .callback = hidh_ereignis,
        .event_stack_size = 4096,
        .callback_arg = NULL,
    };
    ESP_ERROR_CHECK(esp_hidh_init(&cfg));
    xTaskCreate(ble_task, "ble", 4096, NULL, 5, NULL);
}

bool ble_verbunden(void) { return s_verbunden; }
int ble_batterie(void) { return s_batterie; }
