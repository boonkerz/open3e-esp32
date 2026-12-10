#include "app_config.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "cfg";

/* cJSON allocates from PSRAM.
 *
 * Its nodes are small -- around 64 bytes -- and CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL
 * sends everything below 16 KiB to internal RAM, so a parse tree is built
 * entirely out of the pool the Wi-Fi stack and the web server share. Restoring
 * a backup meant roughly 250 KiB of nodes for the scan result alone, on a chip
 * with about 320 KiB of internal RAM in total: the parse simply failed.
 *
 * Nothing here is latency critical, and memory from heap_caps_malloc is freed
 * with the ordinary free(). */
static void *json_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(sz);   /* boards without PSRAM keep working */
}

static void json_free(void *p)
{
    free(p);
}
static const char *NS = "open3e";
static bool fs_ok;

/* Defaults chosen to match open3e's own so an existing broker setup, Home
 * Assistant template or MQTT subscription keeps working unchanged. */
static const mqtt_cfg_t MQTT_DEFAULTS = {
    .port = 1883,
    .base_topic = "open3e",
    .format = "{didName}",
    .cmnd_topic = "open3e/cmnd",
    .ha_prefix = "homeassistant",
    .ha_discovery = true,
};

bool app_config_init(void)
{
    cJSON_Hooks hooks = { .malloc_fn = json_malloc, .free_fn = json_free };
    cJSON_InitHooks(&hooks);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs init failed: %s", esp_err_to_name(err));
        return false;
    }

    esp_vfs_littlefs_conf_t conf = {
        .base_path = CFG_MOUNT,
        .partition_label = "storage",
        .format_if_mount_failed = true,
        .dont_mount = false,
    };
    err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "littlefs mount failed: %s", esp_err_to_name(err));
        return false;
    }
    /* A file upload lands under a temporary name and is renamed at the end.
     * If the device died in between, the leftover sits there holding its
     * space, with the database up to 1.7 MB of a 4 MiB partition. */
    static const char *const dirs[] = { CFG_MOUNT, CFG_WWW_DIR };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        DIR *d = opendir(dirs[i]);
        if (!d) {
            continue;
        }
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            size_t n = strlen(e->d_name);
            if (n > 3 && strcmp(e->d_name + n - 3, ".up") == 0) {
                char path[sizeof(CFG_WWW_DIR) + sizeof(e->d_name) + 1];
                snprintf(path, sizeof(path), "%s/%s", dirs[i], e->d_name);
                ESP_LOGW(TAG, "removing interrupted upload %s", path);
                remove(path);
            }
        }
        closedir(d);
    }
    size_t total = 0, used = 0;
    if (esp_littlefs_info(conf.partition_label, &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "littlefs: %u KiB used of %u KiB",
                 (unsigned)(used / 1024), (unsigned)(total / 1024));
    }
    fs_ok = true;
    return true;
}

bool app_config_fs_mounted(void) { return fs_ok; }

bool app_config_fs_remount(void)
{
    /* No formatting here: a partition that does not mount after an image was
     * written to it is a failed write, and formatting would turn "try again"
     * into "everything is gone, including the database". */
    esp_vfs_littlefs_conf_t conf = {
        .base_path = CFG_MOUNT,
        .partition_label = "storage",
        .format_if_mount_failed = false,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "littlefs remount failed: %s", esp_err_to_name(err));
        fs_ok = false;
        return false;
    }
    fs_ok = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* NVS helpers                                                          */

static void nvs_get_str_or(nvs_handle_t h, const char *key, char *out,
                           size_t out_sz, const char *dflt)
{
    size_t len = out_sz;
    if (nvs_get_str(h, key, out, &len) != ESP_OK) {
        snprintf(out, out_sz, "%s", dflt ? dflt : "");
    }
}

static uint8_t nvs_get_u8_or(nvs_handle_t h, const char *key, uint8_t dflt)
{
    uint8_t v;
    return nvs_get_u8(h, key, &v) == ESP_OK ? v : dflt;
}

static uint16_t nvs_get_u16_or(nvs_handle_t h, const char *key, uint16_t dflt)
{
    uint16_t v;
    return nvs_get_u16(h, key, &v) == ESP_OK ? v : dflt;
}

/* ------------------------------------------------------------------ */
/* Wi-Fi                                                               */

void wifi_cfg_get(wifi_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        snprintf(out->hostname, sizeof(out->hostname), "open3e");
        snprintf(out->ap_pass, sizeof(out->ap_pass), "open3e-setup");
        return;
    }
    nvs_get_str_or(h, "wifi_ssid", out->ssid, sizeof(out->ssid), "");
    nvs_get_str_or(h, "wifi_pass", out->pass, sizeof(out->pass), "");
    nvs_get_str_or(h, "hostname", out->hostname, sizeof(out->hostname), "open3e");
    nvs_get_str_or(h, "ap_pass", out->ap_pass, sizeof(out->ap_pass), "open3e-setup");
    nvs_close(h);
}

bool wifi_cfg_set(const wifi_cfg_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_str(h, "wifi_ssid", in->ssid);
    nvs_set_str(h, "wifi_pass", in->pass);
    nvs_set_str(h, "hostname", in->hostname[0] ? in->hostname : "open3e");
    nvs_set_str(h, "ap_pass", in->ap_pass[0] ? in->ap_pass : "open3e-setup");
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool wifi_cfg_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_erase_key(h, "wifi_ssid");
    nvs_erase_key(h, "wifi_pass");
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool wifi_cfg_present(void)
{
    wifi_cfg_t c;
    wifi_cfg_get(&c);
    return c.ssid[0] != '\0';
}

/* ------------------------------------------------------------------ */
/* MQTT                                                                */

void mqtt_cfg_get(mqtt_cfg_t *out)
{
    *out = MQTT_DEFAULTS;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    nvs_get_str_or(h, "mq_host", out->host, sizeof(out->host), "");
    out->port = nvs_get_u16_or(h, "mq_port", MQTT_DEFAULTS.port);
    nvs_get_str_or(h, "mq_user", out->user, sizeof(out->user), "");
    nvs_get_str_or(h, "mq_pass", out->pass, sizeof(out->pass), "");
    nvs_get_str_or(h, "mq_base", out->base_topic, sizeof(out->base_topic),
                   MQTT_DEFAULTS.base_topic);
    nvs_get_str_or(h, "mq_fmt", out->format, sizeof(out->format), MQTT_DEFAULTS.format);
    nvs_get_str_or(h, "mq_cmnd", out->cmnd_topic, sizeof(out->cmnd_topic),
                   MQTT_DEFAULTS.cmnd_topic);
    /* A default only covers a missing key, not a key holding "". A stored
     * empty value would otherwise stay empty forever, and it disables both the
     * command listener and every Home Assistant control -- so heal it on the
     * way out rather than waiting for someone to save the settings again. */
    if (!out->cmnd_topic[0]) {
        /* Both fields are the same width, so the base has to be clipped to
         * leave room for the suffix rather than relying on truncation. */
        snprintf(out->cmnd_topic, sizeof(out->cmnd_topic), "%.*s/cmnd",
                 (int)(sizeof(out->cmnd_topic) - sizeof("/cmnd")),
                 out->base_topic[0] ? out->base_topic : "open3e");
    }
    nvs_get_str_or(h, "ha_prefix", out->ha_prefix, sizeof(out->ha_prefix),
                   MQTT_DEFAULTS.ha_prefix);
    out->enabled = nvs_get_u8_or(h, "mq_on", 0) != 0;
    out->ha_discovery = nvs_get_u8_or(h, "ha_on", 1) != 0;
    out->ha_per_ecu = nvs_get_u8_or(h, "ha_ecu", 0) != 0;
    nvs_close(h);
}

bool mqtt_cfg_set(const mqtt_cfg_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_str(h, "mq_host", in->host);
    nvs_set_u16(h, "mq_port", in->port ? in->port : 1883);
    nvs_set_str(h, "mq_user", in->user);
    nvs_set_str(h, "mq_pass", in->pass);
    nvs_set_str(h, "mq_base", in->base_topic[0] ? in->base_topic : "open3e");
    nvs_set_str(h, "mq_fmt", in->format[0] ? in->format : "{didName}");
    /* Every other string here falls back when left blank; this one did not,
     * and an empty command topic disables both the command listener and every
     * Home Assistant control -- silently, because nothing publishes an error
     * for a feature that simply never appears. Derived from the base topic so
     * two gateways on one broker do not share a channel. */
    char cmnd[CFG_TOPIC_MAX + 8];
    if (in->cmnd_topic[0]) {
        snprintf(cmnd, sizeof(cmnd), "%s", in->cmnd_topic);
    } else {
        snprintf(cmnd, sizeof(cmnd), "%s/cmnd",
                 in->base_topic[0] ? in->base_topic : "open3e");
    }
    nvs_set_str(h, "mq_cmnd", cmnd);
    nvs_set_str(h, "ha_prefix", in->ha_prefix[0] ? in->ha_prefix : "homeassistant");
    nvs_set_u8(h, "mq_on", in->enabled ? 1 : 0);
    nvs_set_u8(h, "ha_on", in->ha_discovery ? 1 : 0);
    nvs_set_u8(h, "ha_ecu", in->ha_per_ecu ? 1 : 0);
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/* WireGuard                                                           */

/* The netmask installs the connected route for the tunnel subnet, which is
 * enough for a broker and an admin client in that subnet. `default_route`
 * additionally sends everything outside the local LAN through the tunnel;
 * it is only needed for clients in other remote networks or arbitrary
 * destinations. 255.255.255.0 matching the usual wg0 network (10.x.x.0/24)
 * is the useful default. */
static const wg_cfg_t WG_DEFAULTS = {
    .port = 51820,
    .netmask = "255.255.255.0",
    .keepalive = 25,
    /* Off: the connected route is enough for broker and client in the tunnel
     * subnet, and a default route into a tunnel that is down stalls NTP and
     * every other outbound connection until the key expires. */
    .default_route = false,
};

void wg_cfg_get(wg_cfg_t *out)
{
    *out = WG_DEFAULTS;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    out->enabled = nvs_get_u8_or(h, "wg_on", 0) != 0;
    nvs_get_str_or(h, "wg_priv", out->private_key, sizeof(out->private_key), "");
    nvs_get_str_or(h, "wg_pub", out->public_key, sizeof(out->public_key), "");
    nvs_get_str_or(h, "wg_psk", out->preshared_key, sizeof(out->preshared_key), "");
    nvs_get_str_or(h, "wg_ep", out->endpoint, sizeof(out->endpoint), "");
    out->port = nvs_get_u16_or(h, "wg_port", WG_DEFAULTS.port);
    nvs_get_str_or(h, "wg_addr", out->address, sizeof(out->address), "");
    nvs_get_str_or(h, "wg_mask", out->netmask, sizeof(out->netmask),
                   WG_DEFAULTS.netmask);
    out->keepalive = nvs_get_u16_or(h, "wg_ka", WG_DEFAULTS.keepalive);
    out->default_route = nvs_get_u8_or(h, "wg_def", 0) != 0;
    nvs_close(h);
}

bool wg_cfg_set(const wg_cfg_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_u8(h, "wg_on", in->enabled ? 1 : 0);
    nvs_set_str(h, "wg_priv", in->private_key);
    nvs_set_str(h, "wg_pub", in->public_key);
    nvs_set_str(h, "wg_psk", in->preshared_key);
    nvs_set_str(h, "wg_ep", in->endpoint);
    nvs_set_u16(h, "wg_port", in->port ? in->port : WG_DEFAULTS.port);
    nvs_set_str(h, "wg_addr", in->address);
    nvs_set_str(h, "wg_mask", in->netmask[0] ? in->netmask : WG_DEFAULTS.netmask);
    nvs_set_u16(h, "wg_ka", in->keepalive);
    nvs_set_u8(h, "wg_def", in->default_route ? 1 : 0);
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool wg_cfg_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    static const char *keys[] = {
        "wg_on", "wg_priv", "wg_pub", "wg_psk", "wg_ep",
        "wg_port", "wg_addr", "wg_mask", "wg_ka", "wg_def",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        nvs_erase_key(h, keys[i]);
    }
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/* System                                                              */

void sys_cfg_get(sys_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    nvs_handle_t h;
    /* Central European time with DST: open3e's O3EUtc and O3EDateTime codecs
     * render local time, and a German heating installation is the common case. */
    const char *tz_default = "CET-1CEST,M3.5.0,M10.5.0/3";
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        snprintf(out->tz, sizeof(out->tz), "%s", tz_default);
        snprintf(out->collect_canids, sizeof(out->collect_canids), "0x451,0x441");
        for (int i = 0; i < CONTACT_COUNT; i++) {
            out->contact[i].release_ms = CONTACT_RELEASE_MS;
            out->contact[i].ow_interval_s = CONTACT_OW_INTERVAL_S;
        }
        out->knx.port = KNX_PORT;
        return;
    }
    out->write_enabled = nvs_get_u8_or(h, "wr_on", 0) != 0;
    out->raw_write_enabled = nvs_get_u8_or(h, "raw_wr_on", 0) != 0;
    out->em380_enabled = nvs_get_u8_or(h, "em380_on", 0) != 0;
    out->bus_guard_off = nvs_get_u8_or(h, "guard_off", 0) != 0;
    out->collect_enabled = nvs_get_u8_or(h, "coll_on", 0) != 0;
    nvs_get_str_or(h, "coll_ids", out->collect_canids, sizeof(out->collect_canids),
                   "0x451,0x441");
    nvs_get_str_or(h, "raw_ids", out->raw_canids, sizeof(out->raw_canids), "");
    nvs_get_str_or(h, "tz", out->tz, sizeof(out->tz), tz_default);
    out->https_enabled = nvs_get_u8_or(h, "https_on", 0) != 0;
    out->grid_ecu = (uint16_t)nvs_get_u16_or(h, "grid_ecu", 0);
    out->grid_watts = (uint16_t)nvs_get_u16_or(h, "grid_w", 2000);
    out->grid_minutes = (uint16_t)nvs_get_u16_or(h, "grid_min", 15);
    out->can_sample_permill = (uint16_t)nvs_get_u16_or(h, "can_sp", 0);
    out->can_sjw = nvs_get_u8_or(h, "can_sjw", 0);
    for (int i = 0; i < CONTACT_COUNT; i++) {
        char k[16];
        snprintf(k, sizeof(k), "c%d_on", i);
        out->contact[i].enabled = nvs_get_u8_or(h, k, 0) != 0;
        snprintf(k, sizeof(k), "c%d_name", i);
        nvs_get_str_or(h, k, out->contact[i].name,
                       sizeof(out->contact[i].name), "");
        snprintf(k, sizeof(k), "c%d_cls", i);
        nvs_get_str_or(h, k, out->contact[i].device_class,
                       sizeof(out->contact[i].device_class), "");
        snprintf(k, sizeof(k), "c%d_wire", i);
        out->contact[i].wire = nvs_get_u8_or(h, k, CONTACT_TO_GND) == CONTACT_TO_3V3
                                   ? CONTACT_TO_3V3 : CONTACT_TO_GND;
        snprintf(k, sizeof(k), "c%d_rel", i);
        out->contact[i].release_ms = nvs_get_u16_or(h, k, CONTACT_RELEASE_MS);
        snprintf(k, sizeof(k), "c%d_ga", i);
        nvs_get_str_or(h, k, out->contact[i].knx_ga,
                       sizeof(out->contact[i].knx_ga), "");
        snprintf(k, sizeof(k), "c%d_mode", i);
        uint8_t mode = nvs_get_u8_or(h, k, CONTACT_MODE_INPUT);
        out->contact[i].mode = mode == CONTACT_MODE_OUTPUT ? CONTACT_MODE_OUTPUT
                             : mode == CONTACT_MODE_ONEWIRE ? CONTACT_MODE_ONEWIRE
                             : CONTACT_MODE_INPUT;
        snprintf(k, sizeof(k), "c%d_owi", i);
        out->contact[i].ow_interval_s = nvs_get_u16_or(h, k, CONTACT_OW_INTERVAL_S);
        snprintf(k, sizeof(k), "c%d_alow", i);
        out->contact[i].active_low = nvs_get_u8_or(h, k, 0) != 0;
    }
    out->knx.enabled = nvs_get_u8_or(h, "knx_on", 0) != 0;
    out->knx.mode = nvs_get_u8_or(h, "knx_mode", KNX_MODE_TUNNELLING)
                        == KNX_MODE_ROUTING ? KNX_MODE_ROUTING : KNX_MODE_TUNNELLING;
    nvs_get_str_or(h, "knx_gw", out->knx.gateway, sizeof(out->knx.gateway), "");
    out->knx.port = nvs_get_u16_or(h, "knx_port", KNX_PORT);
    nvs_get_str_or(h, "knx_src", out->knx.source, sizeof(out->knx.source), "");
    nvs_close(h);
}

bool sys_cfg_set(const sys_cfg_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_u8(h, "wr_on", in->write_enabled ? 1 : 0);
    nvs_set_u8(h, "raw_wr_on", in->raw_write_enabled ? 1 : 0);
    nvs_set_u8(h, "em380_on", in->em380_enabled ? 1 : 0);
    nvs_set_u8(h, "guard_off", in->bus_guard_off ? 1 : 0);
    nvs_set_u8(h, "coll_on", in->collect_enabled ? 1 : 0);
    nvs_set_str(h, "coll_ids",
                in->collect_canids[0] ? in->collect_canids : "0x451,0x441");
    nvs_set_str(h, "raw_ids", in->raw_canids);
    nvs_set_str(h, "tz", in->tz);
    nvs_set_u8(h, "https_on", in->https_enabled ? 1 : 0);
    nvs_set_u16(h, "grid_ecu", in->grid_ecu);
    nvs_set_u16(h, "grid_w", in->grid_watts ? in->grid_watts : 2000);
    nvs_set_u16(h, "grid_min", in->grid_minutes ? in->grid_minutes : 15);
    nvs_set_u16(h, "can_sp", in->can_sample_permill);
    nvs_set_u8(h, "can_sjw", in->can_sjw);
    for (int i = 0; i < CONTACT_COUNT; i++) {
        char k[16];
        snprintf(k, sizeof(k), "c%d_on", i);
        nvs_set_u8(h, k, in->contact[i].enabled ? 1 : 0);
        snprintf(k, sizeof(k), "c%d_name", i);
        nvs_set_str(h, k, in->contact[i].name);
        snprintf(k, sizeof(k), "c%d_cls", i);
        nvs_set_str(h, k, in->contact[i].device_class);
        snprintf(k, sizeof(k), "c%d_wire", i);
        nvs_set_u8(h, k, (uint8_t)in->contact[i].wire);
        snprintf(k, sizeof(k), "c%d_rel", i);
        nvs_set_u16(h, k, in->contact[i].release_ms ? in->contact[i].release_ms
                                                    : CONTACT_RELEASE_MS);
        snprintf(k, sizeof(k), "c%d_ga", i);
        nvs_set_str(h, k, in->contact[i].knx_ga);
        snprintf(k, sizeof(k), "c%d_mode", i);
        nvs_set_u8(h, k, (uint8_t)in->contact[i].mode);
        snprintf(k, sizeof(k), "c%d_owi", i);
        nvs_set_u16(h, k, in->contact[i].ow_interval_s ? in->contact[i].ow_interval_s
                                                        : CONTACT_OW_INTERVAL_S);
        snprintf(k, sizeof(k), "c%d_alow", i);
        nvs_set_u8(h, k, in->contact[i].active_low ? 1 : 0);
    }
    nvs_set_u8(h, "knx_on", in->knx.enabled ? 1 : 0);
    nvs_set_u8(h, "knx_mode", (uint8_t)in->knx.mode);
    nvs_set_str(h, "knx_gw", in->knx.gateway);
    nvs_set_u16(h, "knx_port", in->knx.port ? in->knx.port : KNX_PORT);
    nvs_set_str(h, "knx_src", in->knx.source);
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Web interface login                                                 */
/*
 * Defaults deliberately describe a device that has never been locked down:
 * login off, user "admin", no password. Enabling the login without a password
 * is refused by the caller, not silently turned into a bypass.
 */
static void auth_defaults(auth_cfg_t *out)
{
    memset(out, 0, sizeof(*out));
    snprintf(out->user, sizeof(out->user), "admin");
    out->api_protected = true;
}

void auth_cfg_get(auth_cfg_t *out)
{
    auth_defaults(out);

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    out->enabled = nvs_get_u8_or(h, "auth_on", 0) != 0;
    out->api_protected = nvs_get_u8_or(h, "auth_api", 1) != 0;
    nvs_get_str_or(h, "auth_user", out->user, sizeof(out->user), "admin");
    if (!out->user[0]) {
        snprintf(out->user, sizeof(out->user), "admin");
    }

    size_t salt_len = sizeof(out->salt);
    size_t hash_len = sizeof(out->hash);
    bool salt_ok = nvs_get_blob(h, "auth_salt", out->salt, &salt_len) == ESP_OK &&
                   salt_len == sizeof(out->salt);
    bool hash_ok = nvs_get_blob(h, "auth_hash", out->hash, &hash_len) == ESP_OK &&
                   hash_len == sizeof(out->hash);
    out->have_hash = salt_ok && hash_ok;
    nvs_close(h);
}

bool auth_cfg_set(const auth_cfg_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_set_u8(h, "auth_on", in->enabled ? 1 : 0);
    nvs_set_u8(h, "auth_api", in->api_protected ? 1 : 0);
    nvs_set_str(h, "auth_user", in->user[0] ? in->user : "admin");
    if (in->have_hash) {
        nvs_set_blob(h, "auth_salt", in->salt, sizeof(in->salt));
        nvs_set_blob(h, "auth_hash", in->hash, sizeof(in->hash));
    } else {
        nvs_erase_key(h, "auth_salt");
        nvs_erase_key(h, "auth_hash");
    }
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool auth_cfg_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    static const char *keys[] = {
        "auth_on", "auth_api", "auth_user", "auth_salt", "auth_hash",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        nvs_erase_key(h, keys[i]);
    }
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

/* ------------------------------------------------------------------ */
/* TLS certificate                                                     */

bool web_cert_get(web_cert_t *out)
{
    memset(out, 0, sizeof(*out));

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t cert_len = sizeof(out->cert);
    size_t key_len = sizeof(out->key);
    bool ok = nvs_get_blob(h, "https_cert", out->cert, &cert_len) == ESP_OK &&
              cert_len > 1 && cert_len <= sizeof(out->cert) &&
              nvs_get_blob(h, "https_key", out->key, &key_len) == ESP_OK &&
              key_len > 1 && key_len <= sizeof(out->key);
    nvs_close(h);
    if (!ok) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    /* Both blobs are stored with their terminating NUL; make sure a corrupt
     * block cannot make the TLS layer read past the buffer. */
    out->cert[sizeof(out->cert) - 1] = '\0';
    out->key[sizeof(out->key) - 1] = '\0';
    return true;
}

bool web_cert_set(const web_cert_t *in)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    size_t cert_len = strnlen(in->cert, sizeof(in->cert));
    size_t key_len = strnlen(in->key, sizeof(in->key));
    if (cert_len >= sizeof(in->cert)) {
        cert_len = sizeof(in->cert) - 1;
    }
    if (key_len >= sizeof(in->key)) {
        key_len = sizeof(in->key) - 1;
    }
    nvs_set_blob(h, "https_cert", in->cert, cert_len + 1);
    nvs_set_blob(h, "https_key", in->key, key_len + 1);
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool web_cert_clear(void)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    nvs_erase_key(h, "https_cert");
    nvs_erase_key(h, "https_key");
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool sel_is_em380(const struct cJSON *entry)
{
    const cJSON *t = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, "type");
    return cJSON_IsString(t) && t->valuestring && strcmp(t->valuestring, "em380") == 0;
}

bool sel_is_datapoint(const struct cJSON *entry)
{
    /* A datapoint is anything that is not another known kind and actually
     * carries the two fields the poller needs. Checking for the fields rather
     * than only for the absence of a type keeps a malformed entry from
     * reaching code that would dereference them. */
    if (sel_is_em380(entry)) {
        return false;
    }
    const cJSON *e = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, "ecu");
    const cJSON *d = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, "did");
    return cJSON_IsNumber(e) && cJSON_IsNumber(d);
}

bool sel_enabled(const struct cJSON *entry)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, "enabled");
    return !cJSON_IsBool(v) || cJSON_IsTrue(v);
}

uint16_t sel_u16(const struct cJSON *entry, const char *key, uint16_t dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, key);
    return cJSON_IsNumber(v) ? (uint16_t)v->valuedouble : dflt;
}

uint32_t sel_u32(const struct cJSON *entry, const char *key, uint32_t dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, key);
    return cJSON_IsNumber(v) ? (uint32_t)v->valuedouble : dflt;
}

const char *sel_str(const struct cJSON *entry, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, key);
    return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
}

bool sel_bool(const struct cJSON *entry, const char *key, bool dflt)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive((const cJSON *)entry, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : dflt;
}

/* ------------------------------------------------------------------ */
/* JSON files                                                           */

char *app_config_read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        buf = NULL;
    }
    if (buf) {
        buf[n] = '\0';
    }
    fclose(f);
    return buf;
}

static void temp_name(const char *path, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s.tmp", path);
}

FILE *app_config_begin_write(const char *path)
{
    char tmp[160];
    temp_name(path, tmp, sizeof(tmp));
    return fopen(tmp, "wb");
}

bool app_config_commit_write(const char *path, FILE *f)
{
    char tmp[160];
    temp_name(path, tmp, sizeof(tmp));

    bool ok = f && fclose(f) == 0;
    if (!ok) {
        remove(tmp);
        return false;
    }
    remove(path);
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return false;
    }
    return true;
}

void app_config_abort_write(const char *path, FILE *f)
{
    char tmp[160];
    temp_name(path, tmp, sizeof(tmp));
    if (f) {
        fclose(f);
    }
    remove(tmp);
}

void app_config_fput_json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f);  break;
        case '\r': fputs("\\r", f);  break;
        case '\t': fputs("\\t", f);  break;
        default:
            if (*p < 0x20) {
                fprintf(f, "\\u%04x", *p);
            } else {
                fputc((char)*p, f);
            }
        }
    }
    fputc('"', f);
}

bool app_config_write_file(const char *path, const char *data, size_t len)
{
    /* Write to a temporary file and rename, so a power cut mid-save cannot
     * leave a half-written selection that the next boot fails to parse. */
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE *f = fopen(tmp, "wb");
    if (!f) {
        return false;
    }
    bool ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) {
        ok = false;
    }
    if (!ok) {
        remove(tmp);
        return false;
    }
    remove(path);
    return rename(tmp, path) == 0;
}

/* ------------------------------------------------------------------ */
/* Home Assistant discovery: what has been announced                    */

bool app_config_ha_ledger_get(uint8_t *out, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t got = len;
    bool ok = nvs_get_blob(h, "ha_ledger", out, &got) == ESP_OK && got == len;
    nvs_close(h);
    return ok;
}

bool app_config_ha_ledger_set(const uint8_t *in, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_set_blob(h, "ha_ledger", in, len) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}
