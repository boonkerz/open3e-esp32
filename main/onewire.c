#include "onewire.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ds18b20.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "onewire_bus.h"
#include "onewire_device.h"

#include "app_config.h"
#include "mqtt_pub.h"

static const char *TAG = "onewire";

/* A pin without probes is searched again this often, so plugging one in
 * later needs no settings save. */
#define RESCAN_MS 60000u
/* DS18B20 family code, the low byte of the ROM address. */
#define FAMILY_DS18B20 0x28

typedef struct {
    bool                    on;
    contact_cfg_t           cfg;
    onewire_bus_handle_t    bus;
    ds18b20_device_handle_t dev[ONEWIRE_MAX_PROBES];
    onewire_probe_t         probe[ONEWIRE_MAX_PROBES];
    int                     n;
    uint32_t                next_ms;    /* next reading */
    uint32_t                scanned_ms; /* last search */
} pin_t;

static pin_t             s_pin[CONTACT_COUNT];
static SemaphoreHandle_t s_lock;
static TaskHandle_t      s_task;
static volatile bool     s_reload = true;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void publish_pin(int i)
{
    pin_t *p = &s_pin[i];
    if (!p->on || !mqtt_pub_connected()) {
        return;
    }
    mqtt_cfg_t mq;
    mqtt_cfg_get(&mq);
    for (int k = 0; k < p->n; k++) {
        char sub[CONTACT_NAME_MAX * 2 + 32];
        contact_ow_topic(&p->cfg, i, p->probe[k].rom, p->n, sub, sizeof(sub));
        char topic[CFG_TOPIC_MAX + sizeof(sub) + 2];
        snprintf(topic, sizeof(topic), "%s/%s", mq.base_topic, sub);
        char val[16];
        if (p->probe[k].valid) {
            snprintf(val, sizeof(val), "%.2f", (double)p->probe[k].temp_c);
        } else {
            snprintf(val, sizeof(val), "-");
        }
        mqtt_pub_raw(topic, val, true);
    }
}

void onewire_publish(void)
{
    if (!s_lock) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < CONTACT_COUNT; i++) {
        publish_pin(i);
    }
    xSemaphoreGive(s_lock);
}

int onewire_probes(int idx, onewire_probe_t *out, int max)
{
    if (idx < 0 || idx >= CONTACT_COUNT || !s_lock) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_pin[idx].on ? s_pin[idx].n : 0;
    if (n > max) {
        n = max;
    }
    memcpy(out, s_pin[idx].probe, (size_t)n * sizeof(*out));
    xSemaphoreGive(s_lock);
    return n;
}

static void close_pin(pin_t *p)
{
    for (int k = 0; k < p->n; k++) {
        if (p->dev[k]) {
            ds18b20_del_device(p->dev[k]);
            p->dev[k] = NULL;
        }
    }
    p->n = 0;
    if (p->bus) {
        onewire_bus_del(p->bus);
        p->bus = NULL;
    }
    p->on = false;
}

/* Find the probes; sorted by address, so the list does not depend on the
 * order of the search. True when the set differs from before. */
static bool search(int i)
{
    pin_t *p = &s_pin[i];
    uint64_t before[ONEWIRE_MAX_PROBES];
    int had = p->n;
    for (int k = 0; k < had; k++) {
        before[k] = p->probe[k].rom;
        if (p->dev[k]) {
            ds18b20_del_device(p->dev[k]);
            p->dev[k] = NULL;
        }
    }
    p->n = 0;
    p->scanned_ms = now_ms();

    onewire_device_iter_handle_t iter = NULL;
    if (onewire_new_device_iter(p->bus, &iter) != ESP_OK) {
        return had != 0;
    }
    onewire_device_t dev;
    while (p->n < ONEWIRE_MAX_PROBES && onewire_device_iter_get_next(iter, &dev) == ESP_OK) {
        if ((dev.address & 0xFF) != FAMILY_DS18B20) {
            ESP_LOGW(TAG, "GPIO%d: %016" PRIX64 " is not a DS18B20, ignored",
                     CONTACT_PINS[i], dev.address);
            continue;
        }
        ds18b20_config_t dc = {};
        ds18b20_device_handle_t h = NULL;
        if (ds18b20_new_device_from_enumeration(&dev, &dc, &h) != ESP_OK) {
            continue;
        }
        ds18b20_set_resolution(h, DS18B20_RESOLUTION_12B);
        /* insertion sort by address, device handle alongside */
        int k = p->n;
        while (k > 0 && p->probe[k - 1].rom > dev.address) {
            p->probe[k] = p->probe[k - 1];
            p->dev[k] = p->dev[k - 1];
            k--;
        }
        p->probe[k] = (onewire_probe_t){ .rom = dev.address, .valid = false };
        p->dev[k] = h;
        p->n++;
    }
    onewire_del_device_iter(iter);

    ESP_LOGI(TAG, "GPIO%d: %d DS18B20 found", CONTACT_PINS[i], p->n);
    if (p->n != had) {
        return true;
    }
    for (int k = 0; k < had; k++) {
        if (before[k] != p->probe[k].rom) {
            return true;
        }
    }
    return false;
}

/* Under the lock: the settings are copied, buses opened and searched. */
static bool apply_cfg(void)
{
    sys_cfg_t sys;
    sys_cfg_get(&sys);
    bool changed = false;
    for (int i = 0; i < CONTACT_COUNT; i++) {
        pin_t *p = &s_pin[i];
        const contact_cfg_t *c = &sys.contact[i];
        bool want = c->enabled && c->mode == CONTACT_MODE_ONEWIRE;
        if (p->on && (!want || strcmp(p->cfg.name, c->name) != 0)) {
            changed = true;    /* gone, or the topics move with the name */
        }
        close_pin(p);
        p->cfg = *c;
        if (p->cfg.ow_interval_s < CONTACT_OW_INTERVAL_MIN) {
            p->cfg.ow_interval_s = CONTACT_OW_INTERVAL_MIN;
        } else if (p->cfg.ow_interval_s > CONTACT_OW_INTERVAL_MAX) {
            p->cfg.ow_interval_s = CONTACT_OW_INTERVAL_MAX;
        }
        if (!want) {
            continue;
        }
        /* The internal pull-up as a fallback; a 4.7 kOhm resistor to 3V3 is
         * what makes a longer lead work. */
        onewire_bus_config_t bc = {
            .bus_gpio_num = CONTACT_PINS[i],
            .flags = { .en_pull_up = 1 },
        };
        onewire_bus_rmt_config_t rc = { .max_rx_bytes = 10 };
        esp_err_t e = onewire_new_bus_rmt(&bc, &rc, &p->bus);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "GPIO%d: no 1-Wire bus: %s", CONTACT_PINS[i], esp_err_to_name(e));
            p->bus = NULL;
            continue;
        }
        p->on = true;
        search(i);
        changed = true;
        p->next_ms = now_ms();
    }
    return changed;
}

static void read_pin(int i)
{
    pin_t *p = &s_pin[i];
    if (!p->n) {
        return;
    }
    /* One conversion for all probes on the pin; this waits 800 ms, without
     * the lock -- only this task touches the bus and the device handles,
     * the lock is for the readings others look at. */
    bool ok = ds18b20_trigger_temperature_conversion_for_all(p->bus) == ESP_OK;
    float t[ONEWIRE_MAX_PROBES];
    bool v[ONEWIRE_MAX_PROBES];
    for (int k = 0; k < p->n; k++) {
        t[k] = 0;
        v[k] = ok && ds18b20_get_temperature(p->dev[k], &t[k]) == ESP_OK
               /* 85.0 is the power-on value: a probe that lost its supply
                * during the conversion, not a temperature. */
               && t[k] != 85.0f && t[k] > -55.5f && t[k] < 125.5f;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int k = 0; k < p->n; k++) {
        p->probe[k].valid = v[k];
        if (v[k]) {
            p->probe[k].temp_c = t[k];
        }
    }
    publish_pin(i);
    xSemaphoreGive(s_lock);
}

static void onewire_task(void *arg)
{
    (void)arg;
    for (;;) {
        bool announce = false;
        if (s_reload) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_reload = false;
            announce = apply_cfg();
            xSemaphoreGive(s_lock);
        }
        uint32_t t = now_ms();
        for (int i = 0; i < CONTACT_COUNT; i++) {
            pin_t *p = &s_pin[i];
            if (!p->on) {
                continue;
            }
            if (!p->n && t - p->scanned_ms >= RESCAN_MS) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                announce |= search(i);
                xSemaphoreGive(s_lock);
            }
            if ((int32_t)(t - p->next_ms) >= 0) {
                p->next_ms = t + (uint32_t)p->cfg.ow_interval_s * 1000u;
                read_pin(i);
            }
        }
        /* New or vanished probes: their sensors in Home Assistant follow. */
        if (announce) {
            mqtt_pub_announce_discovery();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void onewire_start(void)
{
    s_reload = true;
    if (s_task) {
        return;
    }
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "no lock");
        return;
    }
    /* Started even when no pin is in 1-Wire mode: it then idles once a
     * second, and switching a pin over in the web UI needs no reboot. */
    if (xTaskCreate(onewire_task, "onewire", 4096, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "could not start the 1-Wire task");
    }
}
