#include "settings.h"

#include "esp_log.h"
#include "logic/controls.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";

#define NS          "player"
#define KEY_VOLUME  "volume"
#define KEY_TUNE    "tune_id"
#define KEY_POS     "pos_ms"
#define KEY_LIB     "lib_id"     // library (INDEX.BIN v5 ID) of the tune; missing or 0 = look in every library
#define KEY_SET     "set"        // 1 = the tune was playing as its set of two (pos_ms is then the set time)

void settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // The partition holds data in a layout this IDF can't use (e.g. from the factory firmware): start fresh.
        ESP_LOGW(TAG, "NVS: %s, erasing it", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
}

int32_t settings_volume(void)
{
    nvs_handle_t h;
    int32_t v = VOLUME_DEFAULT;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_i32(h, KEY_VOLUME, &v) != ESP_OK || !volume_valid(v)) {
            v = VOLUME_DEFAULT;
        }
        nvs_close(h);
    }
    return v;
}

bool settings_resume(uint32_t *tune_id, uint32_t *position_ms, bool *set, uint32_t *library_id)
{
    *library_id = 0;
    nvs_handle_t h;
    bool ok = false;
    uint8_t s = 0;   // missing (saved before sets existed) = single
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        ok = nvs_get_u32(h, KEY_TUNE, tune_id) == ESP_OK && nvs_get_u32(h, KEY_POS, position_ms) == ESP_OK;
        nvs_get_u8(h, KEY_SET, &s);
        nvs_get_u32(h, KEY_LIB, library_id);
        nvs_close(h);
    }
    *set = s != 0;
    return ok;
}

static void save(const char *what, esp_err_t (*write)(nvs_handle_t, uint32_t, uint32_t, uint32_t), uint32_t a,
                 uint32_t b, uint32_t c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = write(h, a, b, c);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "saving %s failed: %s", what, esp_err_to_name(err));
    }
}

static esp_err_t write_volume(nvs_handle_t h, uint32_t v, uint32_t unused_b, uint32_t unused_c)
{
    (void)unused_b;
    (void)unused_c;
    return nvs_set_i32(h, KEY_VOLUME, (int32_t)v);
}

static uint32_t s_resume_lib;   // the library write_resume writes (save() passes three numbers); LVGL task only

static esp_err_t write_resume(nvs_handle_t h, uint32_t id, uint32_t ms, uint32_t set)
{
    esp_err_t err = nvs_set_u32(h, KEY_TUNE, id);
    err = err == ESP_OK ? nvs_set_u32(h, KEY_LIB, s_resume_lib) : err;
    err = err == ESP_OK ? nvs_set_u32(h, KEY_POS, ms) : err;
    return err == ESP_OK ? nvs_set_u8(h, KEY_SET, set ? 1 : 0) : err;   // committed together (one nvs_commit)
}

void settings_save_volume(int32_t volume)
{
    save("volume", write_volume, (uint32_t)volume, 0, 0);
    ESP_LOGI(TAG, "volume %d saved", (int)volume);
}

void settings_save_resume(uint32_t tune_id, uint32_t position_ms, bool set, uint32_t library_id)
{
    s_resume_lib = library_id;
    save("resume", write_resume, tune_id, position_ms, set);
    ESP_LOGI(TAG, "resume point saved: tune %08x%s at %u ms (library %08x)", (unsigned)tune_id, set ? " (set)" : "",
             (unsigned)position_ms, (unsigned)library_id);
}

uint8_t settings_u8(const char *key, uint8_t fallback)
{
    nvs_handle_t h;
    uint8_t v = fallback;
    if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, key, &v) != ESP_OK) {
            v = fallback;
        }
        nvs_close(h);
    }
    return v;
}

static const char *s_u8_key;   // the key write_u8 writes (save() passes numbers only); LVGL task only

static esp_err_t write_u8(nvs_handle_t h, uint32_t v, uint32_t unused_b, uint32_t unused_c)
{
    (void)unused_b;
    (void)unused_c;
    return nvs_set_u8(h, s_u8_key, (uint8_t)v);
}

void settings_save_u8(const char *key, uint8_t value)
{
    s_u8_key = key;
    save(key, write_u8, value, 0, 0);
    ESP_LOGI(TAG, "%s = %u saved", key, (unsigned)value);
}
