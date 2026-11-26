// Bluetooth A2DP source (sender) to one speaker, found by name. Step 2 of the Bluetooth speaker work: it streams a
// test tone; step 3 replaces the tone with the S3's audio.
//
// Follows the IDF example examples/bluetooth/bluedroid/classic_bt/a2dp_source (same calls, same order), condensed:
//   scan (inquiry) -> device named BT_SPEAKER_NAME found -> stop scan -> A2DP connect -> "source ready?" -> "start"
//   -> the stack pulls PCM from data_cb: 44.1 kHz, 16-bit, stereo, fixed in IDF (btc_a2dp_source.c:445-449).
// Bluedroid calls our callbacks from its own task; they only copy what they need into a queue, and one task (bt)
// runs the state machine plus a 1 s tick, so no state is shared between tasks. data_cb only reads the tone state
// and bumps a counter.
#include <math.h>
#include <string.h>

#include "bt_source.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "bt";

#define OWN_NAME        "Tune Knob"
#define SCAN_UNITS      10        // inquiry length, x 1.28 s
#define RETRY_S         5         // reconnect delay after a disconnect
#define CONNECT_TIMEOUT 20        // s
#define STATS_EVERY_S   5

#define TONE_HZ         440
#define TONE_AMPLITUDE  3277      // -20 dBFS: clearly audible, not loud
#define SAMPLE_RATE     44100
#define TABLE_BITS      10

typedef enum { EV_FOUND, EV_SCAN_STOPPED, EV_CONN, EV_MEDIA_ACK, EV_AUDIO } ev_type_t;

typedef struct {
    ev_type_t type;
    esp_bd_addr_t bda;
    int a, b;   // EV_CONN: state; EV_MEDIA_ACK: cmd, status; EV_AUDIO: state
} ev_t;

typedef enum { ST_SCANNING, ST_FOUND, ST_CONNECTING, ST_CONNECTED, ST_RETRY } state_t;
typedef enum { MEDIA_IDLE, MEDIA_STARTING, MEDIA_STARTED } media_t;

static QueueHandle_t s_queue;
static state_t s_state;
static media_t s_media;
static esp_bd_addr_t s_peer;
static int s_wait_s;

// data_cb state (written only by data_cb; s_cb_bytes read by the bt task for the rate log)
static int16_t s_table[1 << TABLE_BITS];
static uint32_t s_phase, s_step;
static volatile uint32_t s_cb_bytes;

static void post(const ev_t *ev)
{
    if (xQueueSend(s_queue, ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full: event %d dropped", ev->type);
    }
}

static const char *bda_str(const esp_bd_addr_t bda, char *buf)
{
    sprintf(buf, "%02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return buf;
}

// Name from the inquiry result (EIR, complete or short name); "" if it has none.
static void eir_name(const esp_bt_gap_cb_param_t *p, char *out, size_t cap)
{
    out[0] = '\0';
    for (int i = 0; i < p->disc_res.num_prop; i++) {
        const esp_bt_gap_dev_prop_t *prop = &p->disc_res.prop[i];
        if (prop->type != ESP_BT_GAP_DEV_PROP_EIR) {
            continue;
        }
        uint8_t len = 0;
        uint8_t *name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
        if (!name) {
            name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
        }
        if (name) {
            if (len >= cap) {
                len = (uint8_t)(cap - 1);
            }
            memcpy(out, name, len);
            out[len] = '\0';
        }
    }
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p)
{
    char addr[18];
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT: {
        char name[ESP_BT_GAP_MAX_BDNAME_LEN + 1];
        eir_name(p, name, sizeof name);
        ESP_LOGI(TAG, "seen %s \"%s\"", bda_str(p->disc_res.bda, addr), name);
        if (strcmp(name, BT_SPEAKER_NAME) == 0) {
            ev_t ev = {.type = EV_FOUND};
            memcpy(ev.bda, p->disc_res.bda, sizeof ev.bda);
            post(&ev);
            esp_bt_gap_cancel_discovery();
        }
        break;
    }
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            post(&(ev_t){.type = EV_SCAN_STOPPED});
        }
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "paired with \"%s\"", p->auth_cmpl.device_name);
        } else {
            ESP_LOGE(TAG, "pairing failed, status %d", p->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {   // legacy pairing: speakers without a keypad use 0000
        ESP_LOGI(TAG, "PIN requested: replying 0000");
        esp_bt_pin_code_t pin = {'0', '0', '0', '0'};
        esp_bt_gap_pin_reply(p->pin_req.bda, true, 4, pin);
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:     // secure simple pairing: confirm (as the IDF example)
        ESP_LOGI(TAG, "pairing confirmation %06u: accepted", (unsigned)p->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda, true);
        break;
    default:
        break;
    }
}

static void a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *p)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        ev_t ev = {.type = EV_CONN, .a = p->conn_stat.state};
        memcpy(ev.bda, p->conn_stat.remote_bda, sizeof ev.bda);
        post(&ev);
        break;
    }
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        post(&(ev_t){.type = EV_MEDIA_ACK, .a = p->media_ctrl_stat.cmd, .b = p->media_ctrl_stat.status});
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        post(&(ev_t){.type = EV_AUDIO, .a = p->audio_stat.state});
        break;
    case ESP_A2D_REPORT_SNK_DELAY_VALUE_EVT:
        ESP_LOGI(TAG, "speaker reports its delay: %u.%u ms", p->a2d_report_delay_value_stat.delay_value / 10,
                 p->a2d_report_delay_value_stat.delay_value % 10);
        break;
    default:
        break;
    }
}

static void avrc_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *p)
{
    // Registered only because speakers commonly expect AVRCP next to A2DP; nothing to do with it yet.
    if (event == ESP_AVRC_CT_CONNECTION_STATE_EVT) {
        ESP_LOGI(TAG, "AVRCP %s", p->conn_stat.connected ? "connected" : "disconnected");
    }
}

// Called by the stack for len bytes of 44.1 kHz 16-bit stereo PCM.
static int32_t data_cb(uint8_t *data, int32_t len)
{
    if (!data || len <= 0) {
        return 0;
    }
    int16_t *out = (int16_t *)data;
    for (int32_t i = 0; i + 1 < len / 2; i += 2) {
        int16_t v = s_table[s_phase >> (32 - TABLE_BITS)];
        out[i] = v;
        out[i + 1] = v;
        s_phase += s_step;
    }
    s_cb_bytes += (uint32_t)len;
    return len;
}

static void scan(void)
{
    ESP_LOGI(TAG, "scanning for \"%s\" (%.1f s)", BT_SPEAKER_NAME, SCAN_UNITS * 1.28);
    s_state = ST_SCANNING;
    esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, SCAN_UNITS, 0);
}

static void connect(void)
{
    char addr[18];
    ESP_LOGI(TAG, "connecting to %s", bda_str(s_peer, addr));
    s_state = ST_CONNECTING;
    s_wait_s = 0;
    esp_a2d_source_connect(s_peer);
}

static void handle(const ev_t *ev)
{
    char addr[18];
    switch (ev->type) {
    case EV_FOUND:
        if (s_state == ST_SCANNING) {
            memcpy(s_peer, ev->bda, sizeof s_peer);
            s_state = ST_FOUND;
            ESP_LOGI(TAG, "found \"%s\" at %s", BT_SPEAKER_NAME, bda_str(s_peer, addr));
        }
        break;
    case EV_SCAN_STOPPED:
        if (s_state == ST_FOUND) {
            connect();
        } else if (s_state == ST_SCANNING) {
            ESP_LOGI(TAG, "\"%s\" not found (in pairing mode? not connected to a phone or Mac?): scanning again",
                     BT_SPEAKER_NAME);
            scan();
        }
        break;
    case EV_CONN:
        if (ev->a == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            ESP_LOGI(TAG, "connected to %s; asking the speaker to start", bda_str(ev->bda, addr));
            s_state = ST_CONNECTED;
            s_media = MEDIA_IDLE;
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (ev->a == ESP_A2D_CONNECTION_STATE_DISCONNECTED &&
                   (s_state == ST_CONNECTING || s_state == ST_CONNECTED)) {
            ESP_LOGW(TAG, "%s: retrying in %d s", s_state == ST_CONNECTED ? "disconnected" : "connection failed",
                     RETRY_S);
            s_state = ST_RETRY;
            s_wait_s = 0;
        }
        break;
    case EV_MEDIA_ACK:
        if (s_state != ST_CONNECTED) {
            break;
        }
        if (ev->a == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY && ev->b == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
            s_media = MEDIA_STARTING;
        } else if (ev->a == ESP_A2D_MEDIA_CTRL_START) {
            bool ok = ev->b == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
            s_media = ok ? MEDIA_STARTED : MEDIA_IDLE;
            if (ok) {
                ESP_LOGI(TAG, "streaming: %d Hz tone", TONE_HZ);
            } else {
                ESP_LOGW(TAG, "start refused: will ask again");
            }
        }
        break;
    case EV_AUDIO:
        ESP_LOGI(TAG, "audio state %d", ev->a);
        break;
    }
}

static void tick(int *stats_s, uint32_t *last_bytes)
{
    switch (s_state) {
    case ST_CONNECTING:
        if (++s_wait_s >= CONNECT_TIMEOUT) {
            ESP_LOGW(TAG, "no answer to connect in %d s: retrying", CONNECT_TIMEOUT);
            s_state = ST_RETRY;
            s_wait_s = 0;
        }
        break;
    case ST_RETRY:
        if (++s_wait_s >= RETRY_S) {
            connect();
        }
        break;
    case ST_CONNECTED:
        if (s_media == MEDIA_IDLE) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        }
        break;
    default:
        break;
    }
    if (++*stats_s >= STATS_EVERY_S) {
        uint32_t now = s_cb_bytes;
        if (s_media == MEDIA_STARTED) {
            ESP_LOGI(TAG, "audio pulled: %u bytes/s (expect %u)", (unsigned)((now - *last_bytes) / *stats_s),
                     SAMPLE_RATE * 4);
        }
        *last_bytes = now;
        *stats_s = 0;
    }
}

static void bt_task(void *arg)
{
    (void)arg;
    int stats_s = 0;
    uint32_t last_bytes = 0;
    scan();
    for (;;) {
        ev_t ev;
        if (xQueueReceive(s_queue, &ev, pdMS_TO_TICKS(1000)) == pdTRUE) {
            handle(&ev);
        } else {
            tick(&stats_s, &last_bytes);
        }
    }
}

esp_err_t bt_source_start(void)
{
    for (int i = 0; i < (1 << TABLE_BITS); i++) {
        s_table[i] = (int16_t)lroundf(TONE_AMPLITUDE * sinf(2.0f * (float)M_PI * (float)i / (1 << TABLE_BITS)));
    }
    s_step = (uint32_t)((double)TONE_HZ / SAMPLE_RATE * 4294967296.0);
    s_queue = xQueueCreate(16, sizeof(ev_t));

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));   // Classic only, as the IDF example
    esp_bt_controller_config_t ctrl = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bt_controller_init(&ctrl), TAG, "controller init");
    ESP_RETURN_ON_ERROR(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT), TAG, "controller enable");
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bluedroid_init_with_cfg(&host), TAG, "bluedroid init");
    ESP_RETURN_ON_ERROR(esp_bluedroid_enable(), TAG, "bluedroid enable");

    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;   // as the IDF example; confirmations are accepted in gap_cb
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof iocap);
    esp_bt_pin_code_t unused;
    esp_bt_gap_set_pin(ESP_BT_PIN_TYPE_VARIABLE, 0, unused);
    esp_bt_gap_set_device_name(OWN_NAME);
    esp_bt_gap_register_callback(gap_cb);
    esp_avrc_ct_init();
    esp_avrc_ct_register_callback(avrc_cb);
    esp_a2d_source_init();
    esp_a2d_register_callback(a2d_cb);
    esp_a2d_source_register_data_callback(data_cb);
    // Not connectable/discoverable: we connect out to the speaker; nothing should connect in (as the IDF example).
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    char addr[18];
    ESP_LOGI(TAG, "Bluetooth up as \"%s\" %s", OWN_NAME, bda_str(esp_bt_dev_get_address(), addr));
    xTaskCreate(bt_task, "bt", 4096, NULL, 4, NULL);
    return ESP_OK;
}
