#include "ha_discovery.h"
#include "config.h"
#include "mqtt.h"
#include <esp_log.h>
#include <sdkconfig.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Constants */
static const char *TAG = "HA";
#define PAYLOAD_SIZE 1024
#define TOPIC_SIZE 128
/* Diagnostics are published every 30 seconds, mark the sensors as unavailable
 * if several are missed (e.g. the device hangs while its MQTT connection is
 * still up, so the broker doesn't publish its last will) */
#define EXPIRE_AFTER_SEC 150

typedef struct {
    const char *component; /* NULL: sensor */
    const char *key; /* Unique ID suffix */
    const char *name;
    const char *topic; /* Relative to the device name */
    const char *value_template;
    const char *unit;
    const char *device_class;
    const char *state_class;
    const char *icon;
    int8_t precision; /* Suggested display precision, 0: default */
    uint8_t enabled; /* Noisy entities (and their history) are opt-in */
    uint8_t expires; /* Updated periodically (part of the diagnostics) */
    uint8_t wifi_only;
} ha_entity_t;

/* Only generally useful information. The Diagnostics topic holds more details,
 * mostly useful for debugging */
static const ha_entity_t entities[] = {
    { .key = "version", .name = "Version", .topic = "Version",
      .icon = "mdi:tag-outline", .enabled = 1 },
    /* The configuration's hash, shortened like a git commit ID */
    { .key = "config_version", .name = "Configuration version",
      .topic = "ConfigVersion", .value_template = "{{ value[-7:] }}",
      .icon = "mdi:file-cog-outline", .enabled = 1 },
    { .key = "ip_address", .name = "IP address", .topic = "Diagnostics",
      .value_template = "{{ value_json.ip }}", .icon = "mdi:ip-network",
      .enabled = 1, .expires = 1 },
    { .key = "reset_reason", .name = "Reset reason", .topic = "Diagnostics",
      .value_template = "{{ value_json.reset_reason }}",
      .icon = "mdi:restart-alert", .enabled = 1, .expires = 1 },
    /* In days, rounded down to the hour so it only changes once an hour.
     * Duration sensors in days are shown as e.g. "2d 3h", given enough
     * precision to tell the hours apart */
    { .key = "uptime", .name = "Uptime", .topic = "Diagnostics",
      .value_template =
        "{{ ((value_json.uptime // 3600 + 0.01) / 24) | round(5) }}",
      .unit = "d", .device_class = "duration", .precision = 4, .expires = 1 },
    { .key = "free_memory", .name = "Free memory", .topic = "Diagnostics",
      .value_template = "{{ (value_json.free_heap / 1024) | round(1) }}",
      .unit = "KiB", .device_class = "data_size", .state_class = "measurement",
      .precision = 1, .expires = 1 },
    { .key = "wifi_signal", .name = "WiFi signal", .topic = "Diagnostics",
      .value_template = "{{ value_json.rssi }}", .unit = "dBm",
      .device_class = "signal_strength", .state_class = "measurement",
      .expires = 1, .wifi_only = 1 },
    { .key = "wifi_disconnects", .name = "WiFi disconnections",
      .topic = "Diagnostics",
      .value_template = "{{ value_json.wifi_disconnects }}",
      .state_class = "total_increasing", .icon = "mdi:wifi-off", .expires = 1,
      .wifi_only = 1 },
    { .component = "button", .key = "restart", .name = "Restart",
      .topic = "Restart", .device_class = "restart", .enabled = 1 },
};

typedef struct {
    char *buf;
    size_t len;
    uint8_t overflow;
} payload_t;

static void payload_printf(payload_t *p, const char *fmt, ...)
{
    va_list args;
    int n;

    if (p->overflow)
        return;

    va_start(args, fmt);
    n = vsnprintf(p->buf + p->len, PAYLOAD_SIZE - p->len, fmt, args);
    va_end(args);

    if (n < 0 || n >= PAYLOAD_SIZE - p->len)
        p->overflow = 1;
    else
        p->len += n;
}

/* Optional string field, values must not need JSON escaping */
static void payload_field(payload_t *p, const char *key, const char *value)
{
    if (value)
        payload_printf(p, ",\"%s\":\"%s\"", key, value);
}

int ha_discovery_publish(const char *device_name, const uint8_t *mac,
    const char *ip, uint8_t wifi)
{
    const char *prefix = config_mqtt_ha_prefix_get();
    char node_id[24], topic[TOPIC_SIZE];
    payload_t p = {};
    size_t i;
    int ret = 0;

    if (!config_mqtt_ha_discovery_get())
        return 0;

    if (!(p.buf = malloc(PAYLOAD_SIZE)))
        return -1;

    /* Unique and stable, even if the host name changes */
    snprintf(node_id, sizeof(node_id), "ble2mqtt_%02x%02x%02x%02x%02x%02x",
        mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    for (i = 0; i < sizeof(entities) / sizeof(entities[0]); i++)
    {
        const ha_entity_t *e = &entities[i];
        const char *component = e->component ? : "sensor";

        if (e->wifi_only && !wifi)
            continue;

        p.len = 0;
        p.overflow = 0;
        /* Abbreviated keys, see Home Assistant's MQTT discovery documentation.
         * Entity IDs are derived from the device and entity names, e.g.
         * sensor.ble2mqtt_xxxx_free_memory */
        payload_printf(&p, "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\"", e->name,
            node_id, e->key);
        if (e->component && !strcmp(e->component, "button"))
        {
            payload_printf(&p, ",\"cmd_t\":\"%s/%s\",\"pl_prs\":\"true\","
                "\"ent_cat\":\"config\"", device_name, e->topic);
        }
        else
        {
            payload_printf(&p, ",\"stat_t\":\"%s/%s\","
                "\"ent_cat\":\"diagnostic\"", device_name, e->topic);
        }
        payload_field(&p, "val_tpl", e->value_template);
        payload_field(&p, "unit_of_meas", e->unit);
        payload_field(&p, "dev_cla", e->device_class);
        payload_field(&p, "stat_cla", e->state_class);
        payload_field(&p, "ic", e->icon);
        if (e->precision)
            payload_printf(&p, ",\"sug_dsp_prc\":%d", e->precision);
        if (!e->enabled)
            payload_printf(&p, ",\"en\":false");
        if (e->expires)
            payload_printf(&p, ",\"exp_aft\":%d", EXPIRE_AFTER_SEC);
        payload_printf(&p, ",\"avty_t\":\"%s/Status\",\"pl_avail\":\"Online\","
            "\"pl_not_avail\":\"Offline\"", device_name);
        payload_printf(&p, ",\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\","
            "\"mf\":\"BLE2MQTT\",\"mdl\":\"%s\",\"sw\":\"%s\","
            "\"cns\":[[\"mac\",\"%02x:%02x:%02x:%02x:%02x:%02x\"]]",
            node_id, device_name, CONFIG_IDF_TARGET, BLE2MQTT_VER, mac[0],
            mac[1], mac[2], mac[3], mac[4], mac[5]);
        /* The web interface, by address as mDNS isn't always resolvable */
        if (ip && *ip)
            payload_printf(&p, ",\"cu\":\"http://%s/\"", ip);
        payload_printf(&p, "}");
        payload_printf(&p, ",\"o\":{\"name\":\"BLE2MQTT\",\"sw\":\"%s\","
            "\"url\":\"https://github.com/shmuelzon/esp32-ble2mqtt\"}}",
            BLE2MQTT_VER);

        if (p.overflow)
        {
            ESP_LOGE(TAG, "Discovery message for %s is too long", e->key);
            ret = -1;
            continue;
        }

        snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", prefix, component,
            node_id, e->key);
        /* Always retained, so Home Assistant finds us after it restarts */
        if (mqtt_publish(topic, (uint8_t *)p.buf, p.len, config_mqtt_qos_get(),
            1))
        {
            ret = -1;
        }
    }

    free(p.buf);
    return ret;
}
