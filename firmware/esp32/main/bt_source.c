// Bluetooth A2DP source (sender) to the speaker the user chose. Plays the S3's audio from a buffer
// (logic/audio_ring.h, filled by link.c); silence while there is none.
//
// Follows the IDF example examples/bluetooth/bluedroid/classic_bt/a2dp_source (same calls, same order), condensed:
//   A2DP connect -> "source ready?" -> "start" -> the stack pulls PCM from data_cb: 44.1 kHz, 16-bit, stereo, fixed
//   in IDF (btc_a2dp_source.c:445-449).
// The speaker is chosen on the S3's Audio output page (scan -> pick, or one of the remembered devices); its address
// and name are kept in NVS (namespace "speaker", with on/off), plus the last CHIP_LINK_KNOWN_MAX devices chosen
// ("known"), so switching back to one needs no pairing mode. We always connect by address: a paired speaker usually
// stops answering scans (it is only visible in pairing mode). Not the Bluetooth bond list: it may still hold the
// factory firmware's pairings.
// While on and chosen we keep trying to reach it (every RETRY_S after a failure), except while a scan runs.
//
// Bluedroid calls our callbacks from its own task; they only copy what they need into a queue, and one task (bt)
// runs the state machine plus a 1 s tick. Commands from the S3 (link task) go through the same queue. The audio
// buffer is shared: the link task writes it, data_cb (Bluetooth stack task) reads it, both under s_ring_lock.
#include <string.h>

#include "bt_source.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_gap_bt_api.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "link.h"
#include "logic/audio_ring.h"
#include "logic/chip_link.h"
#include "nvs.h"

static const char *TAG = "bt";

#define OWN_NAME        "Tune Knob"
#define SCAN_UNITS      8         // inquiry length, x 1.28 s (10.2 s)
#define RETRY_S         5         // wait before trying the speaker again
#define CONNECT_TIMEOUT 20        // s
#define STATS_EVERY_S   5
#define SAMPLE_RATE     CHIP_LINK_AUDIO_RATE

typedef enum {
    EV_SEEN, EV_SCAN_STOPPED, EV_CONN, EV_MEDIA_ACK, EV_NAME,   // from the stack
    EV_CMD_ON, EV_CMD_SCAN, EV_CMD_CHOOSE,                       // from the S3
} ev_type_t;

typedef struct {
    ev_type_t type;
    int a, b;                  // EV_CONN: state; EV_MEDIA_ACK: cmd, status; EV_CMD_ON: on
    chip_link_device_t dev;    // EV_SEEN, EV_NAME (addr + name), EV_CONN (addr), EV_CMD_CHOOSE
} ev_t;

typedef enum { ST_IDLE, ST_CONNECTING, ST_CONNECTED, ST_WAIT, ST_DISCONNECTING } state_t;
typedef enum { MEDIA_IDLE, MEDIA_STARTING, MEDIA_STARTED } media_t;

static QueueHandle_t s_queue;
static volatile state_t s_state;
static volatile media_t s_media;
static volatile bool s_on = true;
static volatile bool s_scanning;
static chip_link_device_t s_peer;   // the chosen speaker (bt task only, apart from bt_info's copy under s_info_lock)
static volatile bool s_have_peer;
static chip_link_device_t s_known[CHIP_LINK_KNOWN_MAX];   // remembered devices, newest first (bt task)
static uint32_t s_known_n;
static chip_link_device_t s_next;   // speaker to switch to once the current connection is down
static bool s_switching;
static int s_wait_s;
static uint8_t s_seen[CHIP_LINK_SCAN_MAX][6];
static uint32_t s_seen_n;
static portMUX_TYPE s_info_lock = portMUX_INITIALIZER_UNLOCKED;

static int16_t s_ring_buf[CHIP_LINK_AUDIO_CAPACITY];
static audio_ring_t s_ring;
static portMUX_TYPE s_ring_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_cb_bytes;   // written by data_cb, read by the bt task for the rate log

static void post(const ev_t *ev)
{
    if (xQueueSend(s_queue, ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full: event %d dropped", ev->type);
    }
}

static const char *bda_str(const uint8_t *bda, char *buf)
{
    sprintf(buf, "%02x:%02x:%02x:%02x:%02x:%02x", bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
    return buf;
}

static void copy_name(char *out, const uint8_t *name, size_t len)
{
    size_t n = len < CHIP_LINK_NAME_MAX ? len : CHIP_LINK_NAME_MAX;   // chip_link_device_pack cuts at a character
    memcpy(out, name, n);
    out[n] = '\0';
}

// ---- NVS: the chosen speaker and on/off ----------------------------------------------------------------------
#define NVS_NS "speaker"

static void load_settings(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;   // nothing saved yet: on, no speaker
    }
    size_t len = sizeof s_peer.addr;
    s_have_peer = nvs_get_blob(h, "addr", s_peer.addr, &len) == ESP_OK && len == sizeof s_peer.addr;
    len = sizeof s_peer.name;
    if (nvs_get_str(h, "name", s_peer.name, &len) != ESP_OK) {
        s_peer.name[0] = '\0';
    }
    uint8_t on = 1;
    if (nvs_get_u8(h, "on", &on) == ESP_OK) {
        s_on = on != 0;
    }
    uint8_t known[CHIP_LINK_KNOWN_BYTES];
    len = sizeof known;
    if (nvs_get_blob(h, "known", known, &len) == ESP_OK) {
        s_known_n = chip_link_known_unpack(known, len, s_known, CHIP_LINK_KNOWN_MAX);
    }
    nvs_close(h);
    if (s_have_peer) {   // saved before the list existed, or the list was lost: the chosen one is known
        s_known_n = chip_link_known_use(s_known, s_known_n, CHIP_LINK_KNOWN_MAX, &s_peer);
    }
}

static void save_settings(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "cannot open NVS: speaker settings not saved");
        return;
    }
    esp_err_t err = nvs_set_u8(h, "on", s_on ? 1 : 0);
    if (s_have_peer && err == ESP_OK) {
        err = nvs_set_blob(h, "addr", s_peer.addr, sizeof s_peer.addr);
    }
    if (s_have_peer && err == ESP_OK) {
        err = nvs_set_str(h, "name", s_peer.name);
    }
    if (err == ESP_OK) {
        uint8_t known[CHIP_LINK_KNOWN_BYTES];
        err = nvs_set_blob(h, "known", known, chip_link_known_pack(s_known, s_known_n, known));
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "speaker settings not saved: %s", esp_err_to_name(err));
    }
    nvs_close(h);
}

// ---- reporting to the S3 ---------------------------------------------------------------------------------------
static chip_link_device_t s_info;   // copies of s_peer and s_known for other tasks (bt_info, bt_known)
static chip_link_device_t s_info_known[CHIP_LINK_KNOWN_MAX];
static uint32_t s_info_known_n;

// s_peer changed (chosen, renamed): it goes first in the remembered list; save (unless just loaded), tell the S3.
static void publish_peer(bool save)
{
    if (s_have_peer) {
        s_known_n = chip_link_known_use(s_known, s_known_n, CHIP_LINK_KNOWN_MAX, &s_peer);
    }
    if (save) {
        save_settings();
    }
    taskENTER_CRITICAL(&s_info_lock);
    if (s_have_peer) {
        s_info = s_peer;
    } else {
        memset(&s_info, 0, sizeof s_info);
    }
    memcpy(s_info_known, s_known, sizeof s_known);
    s_info_known_n = s_known_n;
    taskEXIT_CRITICAL(&s_info_lock);
    link_send_info();
}

void bt_info(chip_link_device_t *out)
{
    taskENTER_CRITICAL(&s_info_lock);
    *out = s_info;
    taskEXIT_CRITICAL(&s_info_lock);
}

uint32_t bt_known(chip_link_device_t *out)
{
    taskENTER_CRITICAL(&s_info_lock);
    memcpy(out, s_info_known, sizeof s_info_known);
    uint32_t n = s_info_known_n;
    taskEXIT_CRITICAL(&s_info_lock);
    return n;
}

// ---- stack callbacks (Bluedroid task): copy and queue ---------------------------------------------------------
static bool audio_device(const esp_bt_gap_cb_param_t *p)
{
    for (int i = 0; i < p->disc_res.num_prop; i++) {
        const esp_bt_gap_dev_prop_t *prop = &p->disc_res.prop[i];
        if (prop->type == ESP_BT_GAP_DEV_PROP_COD) {
            uint32_t cod = *(uint32_t *)prop->val;
            return esp_bt_gap_get_cod_major_dev(cod) == ESP_BT_COD_MAJOR_DEV_AV ||
                   (esp_bt_gap_get_cod_srvc(cod) & (ESP_BT_COD_SRVC_RENDERING | ESP_BT_COD_SRVC_AUDIO));
        }
    }
    return false;
}

static void disc_result(const esp_bt_gap_cb_param_t *p)
{
    ev_t ev = {.type = EV_SEEN};
    memcpy(ev.dev.addr, p->disc_res.bda, 6);
    ev.dev.rssi = -127;
    for (int i = 0; i < p->disc_res.num_prop; i++) {
        const esp_bt_gap_dev_prop_t *prop = &p->disc_res.prop[i];
        if (prop->type == ESP_BT_GAP_DEV_PROP_RSSI) {
            ev.dev.rssi = *(int8_t *)prop->val;
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_BDNAME && !ev.dev.name[0]) {
            copy_name(ev.dev.name, prop->val, (size_t)prop->len);
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_EIR) {
            uint8_t len = 0;
            uint8_t *name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
            if (!name) {
                name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &len);
            }
            if (name) {
                copy_name(ev.dev.name, name, len);
            }
        }
    }
    char addr[18];
    bool audio = audio_device(p);
    ESP_LOGI(TAG, "seen %s \"%s\" rssi %d%s", bda_str(ev.dev.addr, addr), ev.dev.name, ev.dev.rssi,
             audio ? "" : " (not an audio device: not listed)");
    if (audio) {
        post(&ev);
    }
}

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        disc_result(p);
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            post(&(ev_t){.type = EV_SCAN_STOPPED});
        }
        break;
    case ESP_BT_GAP_READ_REMOTE_NAME_EVT:
        if (p->read_rmt_name.stat == ESP_BT_STATUS_SUCCESS) {
            ev_t ev = {.type = EV_NAME};
            memcpy(ev.dev.addr, p->read_rmt_name.bda, 6);
            copy_name(ev.dev.name, p->read_rmt_name.rmt_name, strlen((const char *)p->read_rmt_name.rmt_name));
            post(&ev);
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
        memcpy(ev.dev.addr, p->conn_stat.remote_bda, 6);
        post(&ev);
        break;
    }
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        post(&(ev_t){.type = EV_MEDIA_ACK, .a = p->media_ctrl_stat.cmd, .b = p->media_ctrl_stat.status});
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

// ---- audio buffer -----------------------------------------------------------------------------------------------
// Called by the stack for len bytes of 44.1 kHz 16-bit stereo PCM.
static int32_t data_cb(uint8_t *data, int32_t len)
{
    if (!data || len <= 0) {
        return 0;
    }
    uint32_t frames = (uint32_t)len / 4;
    taskENTER_CRITICAL(&s_ring_lock);
    audio_ring_read_stereo(&s_ring, (int16_t *)data, frames);
    taskEXIT_CRITICAL(&s_ring_lock);
    memset(data + frames * 4, 0, (size_t)len - frames * 4);
    s_cb_bytes += (uint32_t)len;
    return len;
}

void bt_audio_write(uint32_t index, const int16_t *pcm, uint32_t n)
{
    taskENTER_CRITICAL(&s_ring_lock);
    audio_ring_write(&s_ring, index, pcm, n);
    taskEXIT_CRITICAL(&s_ring_lock);
}

void bt_audio_flush(uint32_t index)
{
    taskENTER_CRITICAL(&s_ring_lock);
    audio_ring_flush(&s_ring, index);
    taskEXIT_CRITICAL(&s_ring_lock);
}

void bt_audio_drain(void)
{
    taskENTER_CRITICAL(&s_ring_lock);
    audio_ring_drain(&s_ring);
    taskEXIT_CRITICAL(&s_ring_lock);
}

void bt_status(chip_link_status_t *st)
{
    taskENTER_CRITICAL(&s_ring_lock);
    st->read_index = audio_ring_read_index(&s_ring);
    st->buffered = s_ring.count;
    st->underruns = s_ring.underruns;
    st->lost = s_ring.lost;
    taskEXIT_CRITICAL(&s_ring_lock);
    state_t state = s_state;
    st->speaker = state != ST_CONNECTED    ? CHIP_LINK_SPEAKER_NONE
                  : s_media == MEDIA_STARTED ? CHIP_LINK_SPEAKER_STREAMING
                                             : CHIP_LINK_SPEAKER_CONNECTED;
    st->flags = (s_on ? CHIP_LINK_FLAG_ON : 0) | (s_have_peer ? CHIP_LINK_FLAG_HAS_SPEAKER : 0) |
                (s_scanning ? CHIP_LINK_FLAG_SCANNING : 0) |
                (state == ST_CONNECTING || state == ST_WAIT ? CHIP_LINK_FLAG_CONNECTING : 0);
}

// ---- commands from the S3 (link task) ---------------------------------------------------------------------------
void bt_cmd_on(bool on)
{
    post(&(ev_t){.type = EV_CMD_ON, .a = on});
}

void bt_cmd_scan(void)
{
    post(&(ev_t){.type = EV_CMD_SCAN});
}

void bt_cmd_choose(const chip_link_device_t *d)
{
    ev_t ev = {.type = EV_CMD_CHOOSE, .dev = *d};
    post(&ev);
}

// ---- state machine (bt task) ------------------------------------------------------------------------------------
static bool want_speaker(void)
{
    return s_on && s_have_peer;
}

static void connect(void)
{
    char addr[18];
    ESP_LOGI(TAG, "connecting to %s \"%s\"", bda_str(s_peer.addr, addr), s_peer.name);
    s_state = ST_CONNECTING;
    s_wait_s = 0;
    esp_a2d_source_connect(s_peer.addr);
}

static void disconnect(void)
{
    s_state = ST_DISCONNECTING;
    s_wait_s = 0;
    esp_a2d_source_disconnect(s_peer.addr);
}

static void retry_later(const char *why)
{
    ESP_LOGW(TAG, "%s: trying again in %d s", why, RETRY_S);
    s_state = ST_WAIT;
    s_wait_s = 0;
}

static void use_peer(const chip_link_device_t *d)
{
    s_peer = *d;
    s_have_peer = true;
    s_on = true;
    publish_peer(true);
}

static void on_conn(const ev_t *ev)
{
    char addr[18];
    if (ev->a == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        if (!want_speaker() || s_switching || memcmp(ev->dev.addr, s_peer.addr, 6) != 0) {
            ESP_LOGI(TAG, "connected to %s, but not wanted now: disconnecting", bda_str(ev->dev.addr, addr));
            s_state = ST_CONNECTED;   // so the disconnect below is tracked
            disconnect();
            return;
        }
        ESP_LOGI(TAG, "connected to %s \"%s\"; asking the speaker to start", bda_str(ev->dev.addr, addr),
                 s_peer.name);
        s_state = ST_CONNECTED;
        s_media = MEDIA_IDLE;
        esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        if (!s_peer.name[0]) {
            esp_bt_gap_read_remote_name(s_peer.addr);   // chosen before names were kept: ask it
        }
    } else if (ev->a == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        state_t was = s_state;
        s_media = MEDIA_IDLE;
        if (s_switching) {
            s_switching = false;
            use_peer(&s_next);
            connect();
        } else if (!want_speaker()) {
            ESP_LOGI(TAG, "disconnected (speaker output off)");
            s_state = ST_IDLE;
        } else if (was == ST_CONNECTED) {
            retry_later("disconnected");
        } else if (was == ST_CONNECTING) {
            retry_later("connection failed (speaker off, out of range, or connected to another device?)");
        } else if (was == ST_DISCONNECTING) {
            retry_later("disconnected");
        }   // ST_IDLE / ST_WAIT: a late report of something already handled
    }
}

static void handle(const ev_t *ev)
{
    char addr[18];
    switch (ev->type) {
    case EV_SEEN:
        if (!s_scanning) {
            break;
        }
        for (uint32_t i = 0; i < s_seen_n; i++) {
            if (memcmp(s_seen[i], ev->dev.addr, 6) == 0) {
                return;   // already reported in this scan
            }
        }
        if (s_seen_n < CHIP_LINK_SCAN_MAX) {
            memcpy(s_seen[s_seen_n++], ev->dev.addr, 6);
            link_send_device('d', &ev->dev);
        }
        break;
    case EV_SCAN_STOPPED:
        if (s_scanning) {
            s_scanning = false;
            ESP_LOGI(TAG, "scan done: %u audio device(s)", (unsigned)s_seen_n);
            link_send_scan_done(s_seen_n);
        }
        break;
    case EV_CONN:
        on_conn(ev);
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
                ESP_LOGI(TAG, "streaming (the S3's audio; silence while it sends none)");
            } else {
                ESP_LOGW(TAG, "start refused: will ask again");
            }
        }
        break;
    case EV_NAME:
        if (s_have_peer && memcmp(ev->dev.addr, s_peer.addr, 6) == 0 && strcmp(s_peer.name, ev->dev.name) != 0) {
            strlcpy(s_peer.name, ev->dev.name, sizeof s_peer.name);
            ESP_LOGI(TAG, "speaker %s is \"%s\"", bda_str(s_peer.addr, addr), s_peer.name);
            publish_peer(true);
        }
        break;
    case EV_CMD_ON:
        if ((bool)ev->a == s_on) {
            break;
        }
        s_on = ev->a;
        save_settings();
        ESP_LOGI(TAG, "speaker output %s", s_on ? "on" : "off");
        if (s_on && s_have_peer && s_state == ST_IDLE) {
            connect();
        } else if (!s_on && (s_state == ST_CONNECTED || s_state == ST_CONNECTING)) {
            disconnect();
        } else if (!s_on) {
            s_state = ST_IDLE;
        }
        break;
    case EV_CMD_SCAN:
        if (!s_scanning) {
            s_scanning = true;
            s_seen_n = 0;
            ESP_LOGI(TAG, "scan for speakers (%.1f s)", SCAN_UNITS * 1.28);
            esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, SCAN_UNITS, 0);
        }
        break;
    case EV_CMD_CHOOSE:
        ESP_LOGI(TAG, "chosen: %s \"%s\"", bda_str(ev->dev.addr, addr), ev->dev.name);
        if (s_scanning) {
            esp_bt_gap_cancel_discovery();   // EV_SCAN_STOPPED reports the end to the S3
        }
        if (s_have_peer && memcmp(ev->dev.addr, s_peer.addr, 6) == 0) {
            s_on = true;   // the same speaker: just make sure it is on and named
            if (ev->dev.name[0]) {
                strlcpy(s_peer.name, ev->dev.name, sizeof s_peer.name);
            }
            publish_peer(true);
            if (s_state == ST_IDLE || s_state == ST_WAIT) {
                connect();
            }
        } else if (s_state == ST_CONNECTED || s_state == ST_CONNECTING || s_state == ST_DISCONNECTING) {
            s_next = ev->dev;   // switch once the current connection is down (on_conn)
            s_switching = true;
            if (s_state != ST_DISCONNECTING) {
                disconnect();
            }
        } else {
            use_peer(&ev->dev);
            connect();
        }
        break;
    }
}

static void tick(int *stats_s, uint32_t *last_bytes)
{
    switch (s_state) {
    case ST_CONNECTING:
        if (++s_wait_s >= CONNECT_TIMEOUT) {
            retry_later("no answer to connect");
        }
        break;
    case ST_WAIT:
        if (!want_speaker()) {
            s_state = ST_IDLE;
        } else if (++s_wait_s >= RETRY_S && !s_scanning) {   // paging during a scan would slow both down
            connect();
        }
        break;
    case ST_DISCONNECTING:
        if (++s_wait_s >= CONNECT_TIMEOUT) {   // the stack never confirmed: act as if it had
            ESP_LOGW(TAG, "disconnect not confirmed in %d s", CONNECT_TIMEOUT);
            on_conn(&(ev_t){.type = EV_CONN, .a = ESP_A2D_CONNECTION_STATE_DISCONNECTED});
        }
        break;
    case ST_CONNECTED:
        if (s_media == MEDIA_IDLE) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        }
        break;
    case ST_IDLE:
        if (want_speaker()) {
            connect();
        }
        break;
    }
    if (++*stats_s >= STATS_EVERY_S) {
        uint32_t now = s_cb_bytes;
        if (s_media == MEDIA_STARTED) {
            chip_link_status_t st;
            bt_status(&st);
            ESP_LOGI(TAG, "pulled %u B/s (expect %u); buffer %u ms, underruns %u, lost %u, dropped %u",
                     (unsigned)((now - *last_bytes) / *stats_s), SAMPLE_RATE * 4,
                     (unsigned)(st.buffered * 1000 / SAMPLE_RATE), (unsigned)st.underruns, (unsigned)st.lost,
                     (unsigned)s_ring.dropped);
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
    char addr[18];
    load_settings();
    publish_peer(false);
    if (s_have_peer) {
        ESP_LOGI(TAG, "speaker %s \"%s\", output %s; %u device(s) remembered", bda_str(s_peer.addr, addr),
                 s_peer.name, s_on ? "on" : "off", (unsigned)s_known_n);
    } else {
        ESP_LOGI(TAG, "no speaker chosen yet (choose one on the S3's speaker page)");
    }
    s_state = ST_IDLE;   // the first tick connects if wanted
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
    audio_ring_init(&s_ring, s_ring_buf, CHIP_LINK_AUDIO_CAPACITY, CHIP_LINK_AUDIO_PREBUFFER);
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
