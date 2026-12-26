/* usb.c - USB-Geraet: serielle Konsole + Tastatur + Medientasten/Maus, PC wecken */
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_console.h"
#include "class/hid/hid_device.h"
#include "class/cdc/cdc_device.h"
#include "heimkino.h"

/* --- Deskriptoren ------------------------------------------------------------ */

enum { ITF_CDC = 0, ITF_CDC_DATEN, ITF_TASTATUR, ITF_EXTRA, ITF_ANZAHL };
enum { RID_MEDIEN = 1, RID_MAUS = 2 };

#define EP_CDC_MELDUNG 0x81
#define EP_CDC_AUS     0x02
#define EP_CDC_EIN     0x82
#define EP_TASTATUR    0x83
#define EP_EXTRA       0x84

static const uint8_t s_desc_tastatur[] = {TUD_HID_REPORT_DESC_KEYBOARD()};
static const uint8_t s_desc_extra[] = {
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(RID_MEDIEN)),
    TUD_HID_REPORT_DESC_MOUSE(HID_REPORT_ID(RID_MAUS)),
};

#define CONFIG_LAENGE (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + 2 * TUD_HID_DESC_LEN)

static const uint8_t s_desc_config[] = {
    /* Remote-Wakeup anmelden: nur dann darf das Geraet den PC wecken */
    TUD_CONFIG_DESCRIPTOR(1, ITF_ANZAHL, 0, CONFIG_LAENGE, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_CDC_DESCRIPTOR(ITF_CDC, 4, EP_CDC_MELDUNG, 8, EP_CDC_AUS, EP_CDC_EIN, 64),
    /* als Boot-Tastatur: Linux erlaubt Tastaturen dann von sich aus das Wecken */
    TUD_HID_DESCRIPTOR(ITF_TASTATUR, 5, HID_ITF_PROTOCOL_KEYBOARD, sizeof(s_desc_tastatur), EP_TASTATUR, 16, 5),
    TUD_HID_DESCRIPTOR(ITF_EXTRA, 6, HID_ITF_PROTOCOL_NONE, sizeof(s_desc_extra), EP_EXTRA, 16, 5),
};

static const tusb_desc_device_t s_desc_geraet = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = 0x303A,              /* Espressif */
    .idProduct = 0x4011,
    .bcdDevice = 0x0100,
    .iManufacturer = 1,
    .iProduct = 2,
    .iSerialNumber = 3,
    .bNumConfigurations = 1,
};

static char s_seriennummer[13];
static const char *s_texte[] = {
    (const char[]){0x09, 0x04},      /* Sprache: Englisch */
    "heimkino",
    "Heimkino ESP",
    s_seriennummer,
    "Heimkino Konsole",
    "Heimkino Tastatur",
    "Heimkino Medientasten",
};

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    return instance == 0 ? s_desc_tastatur : s_desc_extra;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
}

/* --- Zustand ----------------------------------------------------------------- */

static volatile bool s_verbunden, s_schlaeft, s_wecken_erlaubt;
static volatile uint32_t s_zaehler[4];            /* angemeldet, getrennt, schlaeft, wach */

void usb_zaehler(uint32_t z[4])
{
    for (int i = 0; i < 4; i++) {
        z[i] = s_zaehler[i];
    }
}

static void usb_ereignis(tinyusb_event_t *ev, void *arg)
{
    switch (ev->id) {
    case TINYUSB_EVENT_ATTACHED:
        s_verbunden = true;
        s_schlaeft = false;
        s_zaehler[0]++;
        break;
    case TINYUSB_EVENT_DETACHED:
        s_verbunden = false;
        s_zaehler[1]++;
        break;
    case TINYUSB_EVENT_SUSPENDED:
        s_schlaeft = true;
        s_wecken_erlaubt = ev->suspended.remote_wakeup;
        s_zaehler[2]++;   /* hier nichts loggen: die Konsole haengt selbst am schlafenden USB */
        /* Ausgabe geht hier nicht mehr an den PC - erscheint nach dem Aufwachen nicht */
        break;
    case TINYUSB_EVENT_RESUMED:
        s_schlaeft = false;
        s_zaehler[3]++;
        break;
    }
}

bool usb_bereit(void) { return s_verbunden && !s_schlaeft; }
bool usb_schlaeft(void) { return s_verbunden && s_schlaeft; }
bool usb_verbunden(void) { return s_verbunden; }
bool usb_wecken_erlaubt(void) { return s_wecken_erlaubt; }

const char *usb_zustand(void)
{
    if (!s_verbunden) {
        return "nicht verbunden";
    }
    if (s_schlaeft) {
        return s_wecken_erlaubt ? "PC schlaeft (Wecken erlaubt)" : "PC schlaeft (Wecken NICHT erlaubt)";
    }
    return "verbunden";
}

bool usb_wecken(void)
{
    if (!usb_schlaeft()) {
        return false;
    }
    return tinyusb_remote_wakeup() == ESP_OK;
}

/* --- HID senden ------------------------------------------------------------------ */

void usb_tastatur_roh(const uint8_t *b)
{
    /* b = [Modifier, reserviert, 6 Tasten] wie von der Fernbedienung */
    if (usb_bereit() && tud_hid_n_ready(0)) {
        tud_hid_n_keyboard_report(0, 0, b[0], b + 2);
    }
}

bool usb_pc_hoert(void)
{
    return usb_bereit() && tud_cdc_n_connected(0);
}

void usb_an_pc(const char *zeile)
{
    /* Zeilen mit '@' wertet heimkino.py aus, alles andere ist Log */
    if (!usb_bereit()) {
        return;
    }
    tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)"\r\n", 2);
    tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)zeile, strlen(zeile));
    tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, (const uint8_t *)"\r\n", 2);
    tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
}

void usb_medientaste(uint16_t usage)
{
    if (usb_bereit() && tud_hid_n_ready(1)) {
        tud_hid_n_report(1, RID_MEDIEN, &usage, sizeof(usage));
    }
}

void usb_maus(uint8_t tasten, int8_t x, int8_t y, int8_t rad)
{
    if (usb_bereit() && tud_hid_n_ready(1)) {
        tud_hid_n_mouse_report(1, RID_MAUS, tasten, x, y, rad, 0);
    }
}

/* --- Konsole: Zeilen von der seriellen Schnittstelle --------------------------------- */

static void (*s_zeile_cb)(char *zeile);
static char s_zeile[256];
static size_t s_len;

static void cdc_empfang(int itf, cdcacm_event_t *event)
{
    uint8_t buf[64];
    size_t n = 0;
    if (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) != ESP_OK) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        char c = (char)buf[i];
        if (c == '\r' || c == '\n') {
            if (s_len == 0) {
                continue;
            }
            tinyusb_cdcacm_write_queue(itf, (const uint8_t *)"\r\n", 2);
            tinyusb_cdcacm_write_flush(itf, 0);
            s_zeile[s_len] = 0;
            s_len = 0;
            if (s_zeile_cb) {
                s_zeile_cb(s_zeile);
            }
        } else if (c == 0x7f || c == '\b') {              /* Ruecktaste */
            if (s_len) {
                s_len--;
                tinyusb_cdcacm_write_queue(itf, (const uint8_t *)"\b \b", 3);
                tinyusb_cdcacm_write_flush(itf, 0);
            }
        } else if (c >= 32 && s_len < sizeof(s_zeile) - 1) {
            s_zeile[s_len++] = c;
            tinyusb_cdcacm_write_queue(itf, (const uint8_t *)&c, 1);   /* Echo */
            tinyusb_cdcacm_write_flush(itf, 0);
        }
    }
}

void usb_start(void (*zeile_empfangen)(char *zeile))
{
    s_zeile_cb = zeile_empfangen;
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_seriennummer, sizeof(s_seriennummer), "%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG(usb_ereignis);
    cfg.descriptor.device = &s_desc_geraet;
    cfg.descriptor.full_speed_config = s_desc_config;
    cfg.descriptor.string = s_texte;
    cfg.descriptor.string_count = sizeof(s_texte) / sizeof(s_texte[0]);
    ESP_ERROR_CHECK(tinyusb_driver_install(&cfg));

    tinyusb_config_cdcacm_t cdc = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = cdc_empfang,
    };
    ESP_ERROR_CHECK(tinyusb_cdcacm_init(&cdc));
    /* printf und Logs gehen ab jetzt ueber die serielle USB-Schnittstelle */
    ESP_ERROR_CHECK(tinyusb_console_init(TINYUSB_CDC_ACM_0));
}
