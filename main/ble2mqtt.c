#include "config.h"
#include "broadcasters.h"
#include "ble.h"
#include "ble_utils.h"
#include "eth.h"
#include "ha_discovery.h"
#include "httpd.h"
#include "log.h"
#include "mqtt.h"
#include "ota.h"
#include "resolve.h"
#include "wifi.h"
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <mdns.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <inttypes.h>
#include <stdarg.h>
#include <string.h>

#define MAX_TOPIC_LEN 256
static const char *TAG = "BLE2MQTT";

/* How often uptime and diagnostics are published */
#define HEARTBEAT_INTERVAL_SEC 30
/* Reboot if we couldn't (re)connect to the MQTT broker for this long, even
 * though the network seems to be up. Rebooting is a cheap, last resort fix */
#define MQTT_DOWN_REBOOT_US (30 * 60 * 1000000LL)
/* The event queue is drained by a single task. Producers are the BLE stack,
 * the MQTT client task, the network event loop and timers, none of which may
 * be blocked indefinitely: the MQTT task holds the client's lock while calling
 * us, so blocking it on a full queue while our task waits for that same lock
 * (e.g. when publishing) is a deadlock. And a blocked event loop never handles
 * WiFi reconnections. So never wait forever, and keep scan results (which can
 * come in bursts) from taking the last free slots */
#define EVENT_QUEUE_LEN 32
#define EVENT_QUEUE_LOW_PRIO_MIN_FREE 16
#define EVENT_POST_TIMEOUT_MS 5000
/* Application level rollback, for devices whose bootloader doesn't support it
 * (or wasn't built with it): if we crash this many times in a row before ever
 * connecting to MQTT, boot the other OTA partition */
#define BOOT_CRASH_ROLLBACK_THRESHOLD 3
#define BOOT_CRASH_MAGIC 0x43525348 /* "CRSH" */

typedef struct {
    mac_addr_t mac;
    ble_uuid_t service;
    ble_uuid_t characteristic;
    uint8_t index;
} mqtt_ctx_t;

static uint8_t *device_mac_get(void)
{
    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        return eth_mac_get();
    case NETWORK_TYPE_WIFI:
    default:
        return wifi_mac_get();
    }
}

static const char *device_name_get(void)
{
    static const char *name = NULL;
    uint8_t *mac;

    if (name)
        return name;

    if ((name = config_network_hostname_get()))
        return name;

    mac = device_mac_get();
    name = malloc(14);
    sprintf((char *)name, "BLE2MQTT-%02X%02X", mac[4], mac[5]);

    return name;
}

/* Event queue statistics, for diagnostics */
static uint32_t events_dropped = 0;
static UBaseType_t event_queue_min_free = EVENT_QUEUE_LEN;
/* For the last resort reboot if the MQTT broker stays unreachable */
static int64_t mqtt_down_since = 0;
static uint8_t network_configured = 0;
/* Survive software, panic and watchdog resets */
static RTC_NOINIT_ATTR uint32_t boot_crash_magic, boot_crash_count;

static void boot_crash_check(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    const esp_partition_t *other;
    esp_app_desc_t desc;

    /* Only count crashes, not e.g. our own reboots when the network is down */
    if (boot_crash_magic != BOOT_CRASH_MAGIC ||
        (reason != ESP_RST_PANIC && reason != ESP_RST_INT_WDT &&
        reason != ESP_RST_TASK_WDT && reason != ESP_RST_WDT))
    {
        boot_crash_magic = BOOT_CRASH_MAGIC;
        boot_crash_count = 0;
        return;
    }

    if (++boot_crash_count < BOOT_CRASH_ROLLBACK_THRESHOLD)
    {
        ESP_LOGW(TAG, "Crashed %" PRIu32 " time(s) in a row before connecting",
            boot_crash_count);
        return;
    }

    boot_crash_count = 0;
    other = esp_ota_get_next_update_partition(NULL);
    if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK)
    {
        ESP_LOGE(TAG, "Crashing repeatedly but no other app to roll back to");
        return;
    }

    ESP_LOGE(TAG, "Crashed %d times in a row before connecting, rolling back "
        "to %s (%s)", BOOT_CRASH_ROLLBACK_THRESHOLD, desc.version,
        other->label);
    if (esp_ota_set_boot_partition(other) == ESP_OK)
        esp_restart();
    ESP_LOGE(TAG, "Failed rolling back");
}

static const char *reset_reason_str(void)
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON: return "PowerOn";
    case ESP_RST_EXT: return "External";
    case ESP_RST_SW: return "Software";
    case ESP_RST_PANIC: return "Panic";
    case ESP_RST_INT_WDT: return "InterruptWatchdog";
    case ESP_RST_TASK_WDT: return "TaskWatchdog";
    case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_DEEPSLEEP: return "DeepSleep";
    case ESP_RST_BROWNOUT: return "Brownout";
    case ESP_RST_SDIO: return "SDIO";
    default: return "Unknown";
    }
}

/* Bookkeeping functions */
/* The device's current IP address, "" if it has none */
static void ip_address_get(char *buf, size_t size)
{
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_ip_info_t ip_info = {};

    if (!netif || esp_netif_get_ip_info(netif, &ip_info) != ESP_OK ||
        !ip_info.ip.addr)
    {
        *buf = '\0';
        return;
    }

    snprintf(buf, size, IPSTR, IP2STR(&ip_info.ip));
}

/* The diagnostics JSON fields (without the enclosing braces). Only uses thread
 * safe functions, it's also called from the HTTP server's task */
static int diagnostics_fields_get(char *buf, size_t size)
{
    wifi_ap_record_t ap = {};
    wifi_stats_t wifi_stats = {};
    char ip[16];

    ip_address_get(ip, sizeof(ip));

    if (config_network_type_get() == NETWORK_TYPE_WIFI)
    {
        esp_wifi_sta_get_ap_info(&ap);
        wifi_stats_get(&wifi_stats);
    }

    return snprintf(buf, size, "\"uptime\":%" PRId64 ",\"ip\":\"%s\","
        "\"free_heap\":%" PRIu32 ",\"min_free_heap\":%" PRIu32 ","
        "\"largest_free_block\":%u,\"rssi\":%d,\"channel\":%u,"
        "\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
        "\"wifi_disconnects\":%" PRIu32 ",\"wifi_last_reason\":%u,"
        "\"wifi_dhcp_timeouts\":%" PRIu32 ",\"wifi_driver_restarts\":%" PRIu32
        ",\"wifi_roams\":%" PRIu32 ",\"mqtt_queued\":%u,"
        "\"mqtt_dropped\":%" PRIu32 ",\"events_dropped\":%" PRIu32 ","
        "\"event_queue_min_free\":%u,\"reset_reason\":\"%s\"",
        esp_timer_get_time() / 1000000, ip, esp_get_free_heap_size(),
        esp_get_minimum_free_heap_size(),
        heap_caps_get_largest_free_block(MALLOC_CAP_8BIT), ap.rssi, ap.primary,
        ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4],
        ap.bssid[5], wifi_stats.disconnects, wifi_stats.last_reason,
        wifi_stats.dhcp_timeouts, wifi_stats.driver_restarts, wifi_stats.roams,
        mqtt_queued_publications_get(), mqtt_dropped_publications_get(),
        events_dropped, (unsigned)event_queue_min_free, reset_reason_str());
}

static void diagnostics_publish(void)
{
    char topic[MAX_TOPIC_LEN];
    char buf[512];
    int len;

    buf[0] = '{';
    len = 1 + diagnostics_fields_get(buf + 1, sizeof(buf) - 2);
    if (len >= sizeof(buf) - 1)
        return;
    buf[len++] = '}';

    snprintf(topic, MAX_TOPIC_LEN, "%s/Diagnostics", device_name_get());
    mqtt_publish(topic, (uint8_t *)buf, len, 0, 0);
}

/* HTTP server's /status, called from its task */
static char *httpd_status_get(const char *arg)
{
    char *buf = malloc(768);
    int len;

    if (!buf)
        return NULL;

    len = snprintf(buf, 768, "{\"version\":\"%s\",\"hostname\":\"%s\","
        "\"network\":\"%s\",\"mqtt_connected\":%s,", BLE2MQTT_VER,
        device_name_get(),
        config_network_type_get() == NETWORK_TYPE_ETH ? "eth" : "wifi",
        mqtt_is_connected() ? "true" : "false");
    len += diagnostics_fields_get(buf + len, 768 - len - 1);
    if (len >= 767)
    {
        free(buf);
        return NULL;
    }
    buf[len++] = '}';
    buf[len] = '\0';

    return buf;
}

static void heartbeat(void)
{
    int64_t now = esp_timer_get_time();

    /* Only publish diagnostics when connected, we don't want them queued */
    if (mqtt_is_connected())
        diagnostics_publish();

    /* Last resort: we may be stuck in a state no other mechanism recovers */
    if (!network_configured || mqtt_is_connected())
        mqtt_down_since = 0;
    else if (!mqtt_down_since)
        mqtt_down_since = now;
    else if (now - mqtt_down_since > MQTT_DOWN_REBOOT_US)
    {
        ESP_LOGE(TAG, "Not connected to MQTT for %llds, rebooting",
            (now - mqtt_down_since) / 1000000);
        esp_restart();
    }
}

static void self_publish(void)
{
    char topic[MAX_TOPIC_LEN];
    char *payload;

    /* Current status */
    payload = "Online";
    snprintf(topic, MAX_TOPIC_LEN, "%s/Status", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* App version */
    payload = BLE2MQTT_VER;
    snprintf(topic, MAX_TOPIC_LEN, "%s/Version", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* Config version */
    payload = config_version_get();
    snprintf(topic, MAX_TOPIC_LEN, "%s/ConfigVersion", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* The previous boot's last log lines, once per boot */
    static uint8_t prev_log_published = 0;
    if (!prev_log_published)
    {
        size_t len;
        char *log = log_previous_boot_get(&len);

        prev_log_published = 1;
        if (log)
        {
            snprintf(topic, MAX_TOPIC_LEN, "%s/PreviousBootLog",
                device_name_get());
            mqtt_publish(topic, (uint8_t *)log, len, config_mqtt_qos_get(),
                config_mqtt_retained_get());
            free(log);
        }
    }

    diagnostics_publish();
}

/* OTA functions */
static void ota_on_completed(ota_type_t type, ota_err_t err)
{
    ESP_LOGI(TAG, "Update completed: %s", ota_err_to_str(err));

    /* All done, restart */
    if (err == OTA_ERR_SUCCESS)
        esp_restart();
    else
        ble_scan_start();
}

static void _ota_on_completed(ota_type_t type, ota_err_t err);

static void ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx)
{
    char *url = malloc(len + 1);
    ota_type_t type = (ota_type_t)ctx;
    ota_err_t err;

    memcpy(url, payload, len);
    url[len] = '\0';
    ESP_LOGI(TAG, "Starting %s update from %s",
        type == OTA_TYPE_FIRMWARE ? "firmware" : "configuration", url);

    if ((err = ota_download(type, url, _ota_on_completed)) != OTA_ERR_SUCCESS)
        ESP_LOGE(TAG, "Failed updating: %s", ota_err_to_str(err));

    ble_disconnect_all();
    ble_scan_stop();
    free(url);
}

static void _ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx);

static void ota_subscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    /* Register for both a specific topic for this device and a general one */
    snprintf(topic, MAX_TOPIC_LEN, "%s/OTA/Firmware", device_name_get());
    mqtt_subscribe(topic, 0, _ota_on_mqtt, (void *)OTA_TYPE_FIRMWARE, NULL);
    mqtt_subscribe("BLE2MQTT/OTA/Firmware", 0, _ota_on_mqtt,
        (void *)OTA_TYPE_FIRMWARE, NULL);

    snprintf(topic, MAX_TOPIC_LEN, "%s/OTA/Config", device_name_get());
    mqtt_subscribe(topic, 0, _ota_on_mqtt, (void *)OTA_TYPE_CONFIG, NULL);
    mqtt_subscribe("BLE2MQTT/OTA/Config", 0, _ota_on_mqtt,
        (void *)OTA_TYPE_CONFIG, NULL);
}

static void ota_unsubscribe(void)
{
    char topic[27];

    sprintf(topic, "%s/OTA/Firmware", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("BLE2MQTT/OTA/Firmware");

    sprintf(topic, "%s/OTA/Config", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("BLE2MQTT/OTA/Config");
}

/* Management functions */
static void management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    if (len != 4 || strncmp((char *)payload, "true", len))
        return;

    esp_restart();
}

static void _management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx);
static void _ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx);

static void management_subscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    snprintf(topic, MAX_TOPIC_LEN, "%s/Restart", device_name_get());
    mqtt_subscribe(topic, 0, _management_on_restart_mqtt, NULL, NULL);
    mqtt_subscribe("BLE2MQTT/Restart", 0, _management_on_restart_mqtt, NULL,
        NULL);

    /* Re-publish everything when Home Assistant (re)starts */
    if (config_mqtt_ha_discovery_get())
    {
        snprintf(topic, MAX_TOPIC_LEN, "%s" HA_STATUS_TOPIC_SUFFIX,
            config_mqtt_ha_prefix_get());
        mqtt_subscribe(topic, 0, _ha_on_status_mqtt, NULL, NULL);
    }
}

static void management_unsubscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    snprintf(topic, MAX_TOPIC_LEN, "%s/Restart", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("BLE2MQTT/Restart");

    if (config_mqtt_ha_discovery_get())
    {
        snprintf(topic, MAX_TOPIC_LEN, "%s" HA_STATUS_TOPIC_SUFFIX,
            config_mqtt_ha_prefix_get());
        mqtt_unsubscribe(topic);
    }
}

/* Home Assistant functions */
static void ha_discovery(void)
{
    char ip[16];

    ip_address_get(ip, sizeof(ip));
    ha_discovery_publish(device_name_get(), device_mac_get(), ip,
        config_network_type_get() == NETWORK_TYPE_WIFI);
}

static void ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    if (len != 6 || strncmp((char *)payload, "online", len))
        return;

    ESP_LOGI(TAG, "Home Assistant started, re-publishing");
    ha_discovery();
    self_publish();
}

static void cleanup(void)
{
    ble_disconnect_all();
    ble_scan_stop();
    ota_unsubscribe();
    management_unsubscribe();
}

/* Network callback functions */
static void network_on_connected(void)
{
    char status_topic[MAX_TOPIC_LEN];

    log_start(config_log_host_get(), config_log_port_get());
    ESP_LOGI(TAG, "Connected to the network, connecting to MQTT");
    snprintf(status_topic, MAX_TOPIC_LEN, "%s/Status", device_name_get());

    mqtt_connect(config_mqtt_host_get(), config_mqtt_port_get(),
        config_mqtt_client_id_get(), config_mqtt_username_get(),
        config_mqtt_password_get(), config_mqtt_ssl_get(),
        config_mqtt_server_cert_get(), config_mqtt_client_cert_get(),
        config_mqtt_client_key_get(), status_topic, "Offline",
        config_mqtt_qos_get(), config_mqtt_retained_get());
}

static void network_on_disconnected(void)
{
    log_stop();
    ESP_LOGI(TAG, "Disconnected from the network, stopping MQTT");
    mqtt_disconnect();
    /* We don't get notified when manually stopping MQTT */
    cleanup();
}

/* MQTT callback functions */
static void mqtt_on_connected(void)
{
    ESP_LOGI(TAG, "Connected to MQTT, scanning for BLE devices");
    /* We're healthy enough to be updated remotely */
    boot_crash_count = 0;
    ha_discovery();
    self_publish();
    ota_subscribe();
    management_subscribe();
    ble_scan_start();
}

static void mqtt_on_disconnected(void)
{
    static uint8_t num_disconnections = 0;

    ESP_LOGI(TAG, "Disconnected from MQTT, stopping BLE");
    cleanup();

    if (++num_disconnections % 3 == 0)
    {
        ESP_LOGI(TAG,
            "Failed connecting to MQTT 3 times, reconnecting to the network");
        wifi_reconnect();
    }
}

/* BLE functions */
static void ble_on_mqtt_connected_cb(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    char new_topic[MAX_TOPIC_LEN];

    if (len == 4 && !strncmp((char *)payload, "true", len))
        return;

    /* Someone published our device is disconnected, set them straight */
    snprintf(new_topic, MAX_TOPIC_LEN, "%s%s/Connected",
        config_mqtt_prefix_get(), (char *)ctx);
    mqtt_publish(new_topic, (uint8_t *)"true", 4, config_mqtt_qos_get(),
        config_mqtt_retained_get());
}

static void _ble_on_mqtt_connected_cb(const char *topic, const uint8_t *payload,
    size_t len, void *ctx);

static void ble_publish_connected(mac_addr_t mac, uint8_t is_connected)
{
    char topic[MAX_TOPIC_LEN];

    snprintf(topic, MAX_TOPIC_LEN, "%s" MAC_FMT "/Connected",
        config_mqtt_prefix_get(), MAC_PARAM(mac));

    if (!is_connected)
        mqtt_unsubscribe(topic);

    mqtt_publish(topic, (uint8_t *)(is_connected ? "true" : "false"),
        is_connected ? 4 : 5, config_mqtt_qos_get(),
        config_mqtt_retained_get());

    if (is_connected)
    {
        const char *device_name = device_name_get();

        /* Subscribe for other devices claiming this device is disconnected */
        mqtt_subscribe(topic, config_mqtt_qos_get(), _ble_on_mqtt_connected_cb,
            strdup(mactoa(mac)), free);
        /* We are now the owner of this device */
        snprintf(topic, MAX_TOPIC_LEN, "%s" MAC_FMT "/Owner",
            config_mqtt_prefix_get(), MAC_PARAM(mac));
        mqtt_publish(topic, (uint8_t *)device_name, strlen(device_name),
            config_mqtt_qos_get(), config_mqtt_retained_get());
    }
}

static mqtt_ctx_t *ble_ctx_gen(mac_addr_t mac, ble_uuid_t service,
    ble_uuid_t characteristic, uint8_t index)
{
    mqtt_ctx_t *ctx = malloc(sizeof(mqtt_ctx_t));

    memcpy(ctx->mac, mac, sizeof(mac_addr_t));
    memcpy(ctx->service, service, sizeof(ble_uuid_t));
    memcpy(ctx->characteristic, characteristic, sizeof(ble_uuid_t));
    ctx->index = index;

    return ctx;
}

/* BLE callback functions */
static void ble_on_broadcaster_metadata(char *name, char *val, void *ctx)
{
    char topic[MAX_TOPIC_LEN];

    sprintf(topic, "%s/%s/%s", device_name_get(), (char *)ctx, name);
    /* Broadcaster topics shouldn't be retained */
    mqtt_publish(topic, (uint8_t *)val, strlen(val), config_mqtt_qos_get(), 0);
}

static void ble_on_broadcaster_discovered(mac_addr_t mac, uint8_t *adv_data,
    size_t adv_data_len, int rssi, broadcaster_ops_t *ops)
{
    char *mac_str = strdup(mactoa(mac));
    char rssi_str[6];
    ESP_LOGI(TAG, "Discovered %s broadcaster", ops->name);

    ble_on_broadcaster_metadata("Type", ops->name, mac_str);
    sprintf(rssi_str, "%d", rssi);
    ble_on_broadcaster_metadata("RSSI", rssi_str, mac_str);
    ops->metadata_get(adv_data, adv_data_len, rssi, ble_on_broadcaster_metadata,
        mac_str);

    free(mac_str);
}

static void ble_on_device_discovered(mac_addr_t mac, int rssi)
{
    uint8_t connect = config_ble_should_connect(mactoa(mac));

    ESP_LOGI(TAG, "Discovered BLE device: " MAC_FMT " (RSSI: %d), %sconnecting",
        MAC_PARAM(mac), rssi, connect ? "" : "not ");

    if (!connect)
        return;

    ble_connect(mac);
}

static void ble_on_device_connected(mac_addr_t mac)
{
    ESP_LOGI(TAG, "Connected to device: " MAC_FMT ", scanning",
        MAC_PARAM(mac));
    ble_publish_connected(mac, 1);
    ble_services_scan(mac);
}

static char *ble_topic_suffix(char *base, uint8_t is_get)
{
    static char topic[MAX_TOPIC_LEN];

    sprintf(topic, "%s%s", base, is_get ? config_mqtt_get_suffix_get() :
        config_mqtt_set_suffix_get());

    return topic;
}

static char *ble_topic(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index)
{
    static char topic[MAX_TOPIC_LEN];
    int i = 0;

    i += snprintf(topic + i, MAX_TOPIC_LEN, "%s" MAC_FMT "/%s",
        config_mqtt_prefix_get(), MAC_PARAM(mac),
        ble_service_name_get(service_uuid));
    i += snprintf(topic + i, MAX_TOPIC_LEN - i, "/%s",
        ble_characteristic_name_get(characteristic_uuid));

    if (index > 0)
        i += snprintf(topic + i, MAX_TOPIC_LEN - i, "_%u", index);

    return topic;
}

static void ble_on_device_disconnected(mac_addr_t mac)
{
    char topic[MAX_TOPIC_LEN];

    ESP_LOGI(TAG, "Disconnected from device: " MAC_FMT, MAC_PARAM(mac));
    ble_publish_connected(mac, 0);
    snprintf(topic, MAX_TOPIC_LEN, "%s" MAC_FMT "/",
        config_mqtt_prefix_get(), MAC_PARAM(mac));
    mqtt_unsubscribe_topic_prefix(topic);
}

static void ble_on_mqtt_get(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    ESP_LOGD(TAG, "Got read request: %s", topic);
    mqtt_ctx_t *data = (mqtt_ctx_t *)ctx;

    ble_characteristic_read(data->mac, data->service, data->characteristic,
        data->index);
}

static void ble_on_mqtt_set(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    ESP_LOGD(TAG, "Got write request: %s, len: %u", topic, len);
    mqtt_ctx_t *data = (mqtt_ctx_t *)ctx;
    size_t buf_len;
    uint8_t *buf = atochar(data->characteristic, (const char *)payload,
        len, &buf_len);

    ble_characteristic_write(data->mac, data->service, data->characteristic,
        data->index, buf, buf_len);

    /* Issue a read request to get latest value */
    ble_characteristic_read(data->mac, data->service, data->characteristic,
        data->index);
}

static void _ble_on_mqtt_get(const char *topic, const uint8_t *payload,
    size_t len, void *ctx);
static void _ble_on_mqtt_set(const char *topic, const uint8_t *payload,
    size_t len, void *ctx);

static void ble_on_characteristic_found(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, uint8_t properties)
{
    ESP_LOGD(TAG, "Found new characteristic: service: " UUID_FMT
      ", characteristic: " UUID_FMT ", index: %u, properties: 0x%x",
      UUID_PARAM(service_uuid), UUID_PARAM(characteristic_uuid), index,
      properties);
    char *topic;

    if (!config_ble_service_should_include(uuidtoa(service_uuid)) ||
        !config_ble_characteristic_should_include(uuidtoa(characteristic_uuid)))
    {
        return;
    }

    topic = ble_topic(mac, service_uuid, characteristic_uuid, index);

    /* Characteristic is readable */
    if (properties & CHAR_PROP_READ)
    {
        mqtt_subscribe(ble_topic_suffix(topic, 1), config_mqtt_qos_get(),
            _ble_on_mqtt_get, ble_ctx_gen(mac, service_uuid,
            characteristic_uuid, index), free);
        ble_characteristic_read(mac, service_uuid, characteristic_uuid, index);
    }

    /* Characteristic is writable */
    if (properties & (CHAR_PROP_WRITE | CHAR_PROP_WRITE_NR))
    {
        mqtt_subscribe(ble_topic_suffix(topic, 0), config_mqtt_qos_get(),
            _ble_on_mqtt_set, ble_ctx_gen(mac, service_uuid,
            characteristic_uuid, index), free);
    }

    /* Characteristic can notify / indicate on changes */
    if (properties & (CHAR_PROP_NOTIFY | CHAR_PROP_INDICATE) &&
        config_ble_characteristic_should_subscribe(uuidtoa(characteristic_uuid)))
    {
        ESP_LOGI(TAG, "Register Notify characteristic: " UUID_FMT ".",
            UUID_PARAM(characteristic_uuid));
        ble_characteristic_notify_register(mac, service_uuid,
            characteristic_uuid, index);
    }
}

static void ble_on_device_services_discovered(mac_addr_t mac)
{
    ESP_LOGD(TAG, "Services discovered on device: " MAC_FMT, MAC_PARAM(mac));
    ble_foreach_characteristic(mac, ble_on_characteristic_found);
}

static void ble_on_device_characteristic_value(mac_addr_t mac,
    ble_uuid_t service, ble_uuid_t characteristic, uint8_t index,
    uint8_t *value, size_t value_len)
{
    char *topic = ble_topic(mac, service, characteristic, index);
    char *payload = chartoa(characteristic, value, value_len);
    size_t payload_len = strlen(payload);

    ESP_LOGI(TAG, "Publishing: %s = %s", topic, payload);
    mqtt_publish(topic, (uint8_t *)payload, payload_len, config_mqtt_qos_get(),
        config_mqtt_retained_get());
    /* For the web UI */
    ble_characteristic_value_cache(mac, service, characteristic, index,
        payload);
}

static uint32_t ble_on_passkey_requested(mac_addr_t mac)
{
    char *s = mactoa(mac);
    uint32_t passkey = config_ble_passkey_get(s);

    ESP_LOGI(TAG, "Initiating pairing with %s using the passkey %" PRIu32, s,
        passkey);

    return passkey;
}

/* BLE2MQTT Task and event callbacks */
typedef enum {
    EVENT_TYPE_HEARTBEAT_TIMER,
    EVENT_TYPE_NETWORK_CONNECTED,
    EVENT_TYPE_NETWORK_DISCONNECTED,
    EVENT_TYPE_OTA_MQTT,
    EVENT_TYPE_OTA_COMPLETED,
    EVENT_TYPE_MANAGEMENT_RESTART_MQTT,
    EVENT_TYPE_MQTT_CONNECTED,
    EVENT_TYPE_MQTT_DISCONNECTED,
    EVENT_TYPE_BLE_BROADCASTER_DISCOVERED,
    EVENT_TYPE_BLE_DEVICE_DISCOVERED,
    EVENT_TYPE_BLE_DEVICE_CONNECTED,
    EVENT_TYPE_BLE_DEVICE_DISCONNECTED,
    EVENT_TYPE_BLE_DEVICE_SERVICES_DISCOVERED,
    EVENT_TYPE_BLE_DEVICE_CHARACTERISTIC_VALUE,
    EVENT_TYPE_BLE_MQTT_CONNECTED,
    EVENT_TYPE_BLE_MQTT_GET,
    EVENT_TYPE_BLE_MQTT_SET,
    EVENT_TYPE_HTTPD_BLE_REQUEST,
    EVENT_TYPE_HA_STATUS_MQTT,
} event_type_t;

typedef struct {
    event_type_t type;
    union {
        struct {
            ota_type_t type;
            ota_err_t err;
        } ota_completed;
        struct {
            char *topic;
            uint8_t *payload;
            size_t len;
            void *ctx;
        } mqtt_message;
        struct {
            mac_addr_t mac;
            uint8_t *adv_data;
            size_t adv_data_len;
            int rssi;
            broadcaster_ops_t *ops;
        } ble_broadcaster_discovered;
        struct {
            mac_addr_t mac;
            int rssi;
        } ble_device_discovered;
        struct {
            mac_addr_t mac;
        } ble_device_connected;
        struct {
            mac_addr_t mac;
        } ble_device_disconnected;
        struct {
            mac_addr_t mac;
        } ble_device_services_discovered;
        struct {
            mac_addr_t mac;
            ble_uuid_t service;
            ble_uuid_t characteristic;
            uint8_t index;
            uint8_t *value;
            size_t value_len;
        } ble_device_characteristic_value;
        struct {
            uint32_t seq;
            uint8_t has_mac; /* Device details, otherwise the device list */
            mac_addr_t mac;
        } httpd_ble_request;
    };
} event_t;

static QueueHandle_t event_queue;

static void event_free(event_t *event)
{
    switch (event->type)
    {
    case EVENT_TYPE_OTA_MQTT:
    case EVENT_TYPE_MANAGEMENT_RESTART_MQTT:
    case EVENT_TYPE_BLE_MQTT_CONNECTED:
    case EVENT_TYPE_BLE_MQTT_GET:
    case EVENT_TYPE_BLE_MQTT_SET:
    case EVENT_TYPE_HA_STATUS_MQTT:
        free(event->mqtt_message.topic);
        free(event->mqtt_message.payload);
        break;
    case EVENT_TYPE_BLE_BROADCASTER_DISCOVERED:
        free(event->ble_broadcaster_discovered.adv_data);
        break;
    case EVENT_TYPE_BLE_DEVICE_CHARACTERISTIC_VALUE:
        free(event->ble_device_characteristic_value.value);
        break;
    default:
        break;
    }

    free(event);
}

typedef enum {
    EVENT_PRIO_LOW, /* May be dropped if the queue is getting full */
    EVENT_PRIO_NORMAL,
} event_prio_t;

/* Queue an event for the BLE2MQTT task, never blocking indefinitely (see
 * EVENT_QUEUE_LEN). Takes ownership of the event */
static void event_post(event_t *event, event_prio_t prio)
{
    UBaseType_t free_slots;

    if (!event)
        return;

    free_slots = uxQueueSpacesAvailable(event_queue);
    if (free_slots < event_queue_min_free)
        event_queue_min_free = free_slots;

    if (prio == EVENT_PRIO_LOW && free_slots < EVENT_QUEUE_LOW_PRIO_MIN_FREE)
        goto drop;

    if (xQueueSend(event_queue, &event, prio == EVENT_PRIO_LOW ? 0 :
        pdMS_TO_TICKS(EVENT_POST_TIMEOUT_MS)) == pdTRUE)
    {
        return;
    }

    /* Don't log low priority drops, there may be a lot of them */
    if (prio != EVENT_PRIO_LOW)
        ESP_LOGE(TAG, "Event queue is full, dropping event %d", event->type);

drop:
    events_dropped++;
    event_free(event);
}

/* Web UI: the BLE information is collected in the BLE2MQTT task, as the helper
 * functions involved (names, topics, value formatting) aren't thread safe. The
 * HTTP server's task posts a request and waits (bounded) for the response */
#define HTTPD_BLE_RESPONSE_TIMEOUT_MS 5000
#define JSON_MAX_LEN (16 * 1024)
/* Values may change between measuring and writing (see json_t) */
#define JSON_SLACK 256

/* Memory is scarce: the JSON is generated twice, first only to measure its
 * size (buf == NULL), then into a buffer allocated once. Growing a buffer
 * instead would temporarily need about twice the memory */
typedef struct {
    char *buf;
    size_t len, size;
    uint8_t failed;
} json_t;

typedef struct {
    uint32_t seq;
    char *json;
} httpd_ble_response_t;

static QueueHandle_t httpd_ble_responses;
static uint32_t httpd_ble_seq;

static void json_append(json_t *j, const char *s, size_t n)
{
    if (j->failed)
        return;

    /* Measuring pass */
    if (!j->buf)
    {
        j->len += n;
        return;
    }

    if (j->len + n + 1 > j->size)
    {
        j->failed = 1;
        return;
    }
    memcpy(j->buf + j->len, s, n);
    j->len += n;
    j->buf[j->len] = '\0';
}

/* After a measuring pass, allocate the buffer and rewind for the real one */
static int json_alloc(json_t *j)
{
    if (j->failed || j->len + JSON_SLACK > JSON_MAX_LEN)
        return -1;

    j->size = j->len + JSON_SLACK;
    if (!(j->buf = malloc(j->size)))
        return -1;
    j->len = 0;
    j->buf[0] = '\0';

    return 0;
}

static void json_raw(json_t *j, const char *s)
{
    json_append(j, s, strlen(s));
}

static void json_printf(json_t *j, const char *fmt, ...)
{
    char buf[128];
    va_list args;
    int n;

    va_start(args, fmt);
    n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n > 0)
        json_append(j, buf, n < sizeof(buf) ? n : sizeof(buf) - 1);
}

/* A quoted, escaped JSON string, or null */
static void json_string(json_t *j, const char *s)
{
    char esc[8];

    if (!s)
    {
        json_raw(j, "null");
        return;
    }

    json_raw(j, "\"");
    for (; *s; s++)
    {
        unsigned char c = *s;

        if (c == '"' || c == '\\')
        {
            esc[0] = '\\';
            esc[1] = c;
            json_append(j, esc, 2);
        }
        else if (c < 0x20)
        {
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            json_raw(j, esc);
        }
        else
            json_append(j, (char *)&c, 1);
    }
    json_raw(j, "\"");
}

static void json_device_list(json_t *j, ble_dev_t *devices, size_t count)
{
    size_t i;
    uint32_t now = esp_timer_get_time() / 1000000;
    char mac[18];

    json_raw(j, "[");
    for (i = 0; i < count; i++)
    {
        snprintf(mac, sizeof(mac), MAC_FMT, MAC_PARAM(devices[i].mac));
        json_raw(j, i ? ",{\"mac\":" : "{\"mac\":");
        json_string(j, mac);
        json_raw(j, ",\"name\":");
        json_string(j, *devices[i].name ? devices[i].name : NULL);
        json_printf(j, ",\"connected\":%s,\"whitelisted\":%s,\"rssi\":%d,"
            "\"seen\":%" PRIu32 ",\"characteristics\":%u,\"broadcaster\":",
            devices[i].connected ? "true" : "false",
            config_ble_should_connect(mac) ? "true" : "false",
            devices[i].rssi,
            devices[i].last_seen ? now - devices[i].last_seen : 0,
            devices[i].characteristics);
        json_string(j, devices[i].broadcaster);
        json_raw(j, "}");
    }
    json_raw(j, "]");
}

typedef struct {
    json_t *j;
    mac_addr_t mac;
    ble_uuid_t last_service;
    uint8_t services;
    uint32_t now;
} json_device_ctx_t;

static void json_characteristic(void *arg, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, uint8_t properties,
    const char *value, uint32_t value_time)
{
    json_device_ctx_t *ctx = arg;
    json_t *j = ctx->j;
    uint8_t included =
        config_ble_service_should_include(uuidtoa(service_uuid)) &&
        config_ble_characteristic_should_include(uuidtoa(characteristic_uuid));
    uint8_t first_char = 0;

    /* Characteristics are iterated service by service */
    if (!ctx->services || memcmp(ctx->last_service, service_uuid,
        sizeof(ble_uuid_t)))
    {
        if (ctx->services)
            json_raw(j, "]},");
        json_raw(j, "{\"uuid\":");
        json_string(j, uuidtoa(service_uuid));
        json_raw(j, ",\"name\":");
        json_string(j, ble_service_name_get(service_uuid));
        json_raw(j, ",\"characteristics\":[");
        memcpy(ctx->last_service, service_uuid, sizeof(ble_uuid_t));
        ctx->services++;
        first_char = 1;
    }

    json_raw(j, first_char ? "{\"uuid\":" : ",{\"uuid\":");
    json_string(j, uuidtoa(characteristic_uuid));
    json_raw(j, ",\"name\":");
    json_string(j, ble_characteristic_name_get(characteristic_uuid));
    json_printf(j, ",\"index\":%u,\"properties\":%u,\"included\":%s",
        index, properties, included ? "true" : "false");
    json_raw(j, ",\"topic\":");
    json_string(j, included ? ble_topic(ctx->mac, service_uuid,
        characteristic_uuid, index) : NULL);
    json_raw(j, ",\"value\":");
    json_string(j, value);
    if (value)
        json_printf(j, ",\"age\":%" PRIu32, ctx->now - value_time);
    json_raw(j, "}");
}

static void json_device(json_t *j, mac_addr_t mac)
{
    json_device_ctx_t ctx = { .j = j, .now = esp_timer_get_time() / 1000000 };
    char mac_str[18];

    memcpy(ctx.mac, mac, sizeof(mac_addr_t));
    snprintf(mac_str, sizeof(mac_str), MAC_FMT, MAC_PARAM(mac));
    json_raw(j, "{\"mac\":");
    json_string(j, mac_str);
    json_raw(j, ",\"services\":[");
    if (ble_foreach_characteristic_info(mac, json_characteristic, &ctx))
    {
        j->failed = 1;
        return;
    }
    if (ctx.services)
        json_raw(j, "]}");
    json_raw(j, "]}");
}

static void httpd_ble_request_handle(uint32_t seq, uint8_t *mac)
{
    json_t j = {};
    httpd_ble_response_t response = { .seq = seq }, stale;
    ble_dev_t *devices = NULL;
    size_t count = 0;

    if (!mac)
        devices = ble_devices_list_get(&count);

    /* Measure, then write */
    for (int pass = 0; pass < 2; pass++)
    {
        if (pass && json_alloc(&j))
            j.failed = 1;
        if (j.failed)
            break;
        if (mac)
            json_device(&j, mac);
        else
            json_device_list(&j, devices, count);
    }
    if (devices)
        ble_devices_list_free(devices);

    if (j.failed)
    {
        free(j.buf);
        j.buf = NULL;
    }
    response.json = j.buf;

    /* A response nobody waited for (timed out) may still be queued */
    if (xQueueReceive(httpd_ble_responses, &stale, 0) == pdTRUE)
        free(stale.json);
    if (xQueueSend(httpd_ble_responses, &response, 0) != pdTRUE)
        free(response.json);
}

/* Called from the HTTP server's task (requests are handled one at a time) */
static char *httpd_ble_request(const char *mac_str)
{
    event_t *event;
    httpd_ble_response_t response;
    TickType_t deadline = xTaskGetTickCount() +
        pdMS_TO_TICKS(HTTPD_BLE_RESPONSE_TIMEOUT_MS);
    uint32_t seq = ++httpd_ble_seq;

    if (!(event = calloc(1, sizeof(*event))))
        return NULL;

    event->type = EVENT_TYPE_HTTPD_BLE_REQUEST;
    event->httpd_ble_request.seq = seq;
    if (mac_str)
    {
        if (atomac(mac_str, event->httpd_ble_request.mac))
        {
            free(event);
            return NULL;
        }
        event->httpd_ble_request.has_mac = 1;
    }
    event_post(event, EVENT_PRIO_NORMAL);

    while (1)
    {
        TickType_t now = xTaskGetTickCount();

        if (now >= deadline || xQueueReceive(httpd_ble_responses, &response,
            deadline - now) != pdTRUE)
        {
            ESP_LOGW(TAG, "Timed out waiting for BLE information");
            return NULL;
        }
        if (response.seq == seq)
            return response.json;
        /* A late response to an earlier (timed out) request */
        free(response.json);
    }
}

static char *httpd_ble_devices_get(const char *arg)
{
    return httpd_ble_request(NULL);
}

static char *httpd_ble_device_get(const char *mac)
{
    return httpd_ble_request(mac);
}

static void ble2mqtt_handle_event(event_t *event)
{
    switch (event->type)
    {
    case EVENT_TYPE_HEARTBEAT_TIMER:
        heartbeat();
        break;
    case EVENT_TYPE_NETWORK_CONNECTED:
        network_on_connected();
        break;
    case EVENT_TYPE_NETWORK_DISCONNECTED:
        network_on_disconnected();
        break;
    case EVENT_TYPE_OTA_MQTT:
        ota_on_mqtt(event->mqtt_message.topic, event->mqtt_message.payload,
            event->mqtt_message.len, event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_OTA_COMPLETED:
        ota_on_completed(event->ota_completed.type, event->ota_completed.err);
        break;
    case EVENT_TYPE_MANAGEMENT_RESTART_MQTT:
        management_on_restart_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_MQTT_CONNECTED:
        mqtt_on_connected();
        break;
    case EVENT_TYPE_MQTT_DISCONNECTED:
        mqtt_on_disconnected();
        break;
    case EVENT_TYPE_BLE_BROADCASTER_DISCOVERED:
        ble_on_broadcaster_discovered(event->ble_broadcaster_discovered.mac,
            event->ble_broadcaster_discovered.adv_data,
            event->ble_broadcaster_discovered.adv_data_len,
            event->ble_broadcaster_discovered.rssi,
            event->ble_broadcaster_discovered.ops);
        break;
    case EVENT_TYPE_BLE_DEVICE_DISCOVERED:
        ble_on_device_discovered(event->ble_device_discovered.mac,
            event->ble_device_discovered.rssi);
        break;
    case EVENT_TYPE_BLE_DEVICE_CONNECTED:
        ble_on_device_connected(event->ble_device_connected.mac);
        break;
    case EVENT_TYPE_BLE_DEVICE_DISCONNECTED:
        ble_on_device_disconnected(event->ble_device_disconnected.mac);
        break;
    case EVENT_TYPE_BLE_DEVICE_SERVICES_DISCOVERED:
        ble_on_device_services_discovered(
            event->ble_device_services_discovered.mac);
        break;
    case EVENT_TYPE_BLE_DEVICE_CHARACTERISTIC_VALUE:
        ble_on_device_characteristic_value(
            event->ble_device_characteristic_value.mac,
            event->ble_device_characteristic_value.service,
            event->ble_device_characteristic_value.characteristic,
            event->ble_device_characteristic_value.index,
            event->ble_device_characteristic_value.value,
            event->ble_device_characteristic_value.value_len);
        break;
    case EVENT_TYPE_BLE_MQTT_CONNECTED:
        ble_on_mqtt_connected_cb(event->mqtt_message.topic, event->mqtt_message.payload,
            event->mqtt_message.len, event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_BLE_MQTT_GET:
        ble_on_mqtt_get(event->mqtt_message.topic, event->mqtt_message.payload,
            event->mqtt_message.len, event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_BLE_MQTT_SET:
        ble_on_mqtt_set(event->mqtt_message.topic, event->mqtt_message.payload,
            event->mqtt_message.len, event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_HTTPD_BLE_REQUEST:
        httpd_ble_request_handle(event->httpd_ble_request.seq,
            event->httpd_ble_request.has_mac ? event->httpd_ble_request.mac :
            NULL);
        break;
    case EVENT_TYPE_HA_STATUS_MQTT:
        ha_on_status_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    }

    event_free(event);
}

/* What the ble2mqtt task is busy with, reported if the task watchdog fires */
#define NO_EVENT UINT32_MAX
static volatile uint32_t current_event = NO_EVENT;
static volatile int64_t current_event_since = 0;

/* Called from the task watchdog's ISR, right after it printed which tasks are
 * stuck. Everything printed here ends up in the previous boot's log */
void esp_task_wdt_isr_user_handler(void)
{
    uint32_t event = current_event;

    if (event != NO_EVENT)
    {
        esp_rom_printf("ble2mqtt task handling event %u for %ums\n",
            (unsigned)event,
            (unsigned)((esp_timer_get_time() - current_event_since) / 1000));
    }
    else
        esp_rom_printf("ble2mqtt task idle\n");
    esp_rom_printf("Log lock timeouts: %u, free heap: %u, "
        "BLE lock held by: %s\n", (unsigned)log_lock_timeouts_get(),
        (unsigned)esp_get_free_heap_size(),
        ble_lock_holder_get_from_isr() ? : "none");
}

static void ble2mqtt_task(void *pvParameter)
{
    event_t *event;

    /* If this task ever gets stuck (e.g. a deadlock), the task watchdog
     * reboots us rather than leaving a zombie no one can reach */
    ESP_ERROR_CHECK(esp_task_wdt_add(NULL));

    while (1)
    {
        esp_task_wdt_reset();
        if (xQueueReceive(event_queue, &event, pdMS_TO_TICKS(1000)) != pdTRUE)
            continue;

        current_event_since = esp_timer_get_time();
        current_event = event->type;
        ble2mqtt_handle_event(event);
        current_event = NO_EVENT;
    }

    vTaskDelete(NULL);
}

static void heartbeat_timer_cb(TimerHandle_t xTimer)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_HEARTBEAT_TIMER;

    ESP_LOGD(TAG, "Queuing event HEARTBEAT_TIMER");
    event_post(event, EVENT_PRIO_LOW);
}

static int start_ble2mqtt_task(void)
{
    TimerHandle_t hb_timer;

    if (!(event_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(event_t *))))
        return -1;

    if (xTaskCreatePinnedToCore(ble2mqtt_task, "ble2mqtt_task", 4096, NULL, 5,
        NULL, CONFIG_BLE2MQTT_PINNED_TO_CORE) != pdPASS)
    {
        return -1;
    }


    hb_timer = xTimerCreate("heartbeat",
        pdMS_TO_TICKS(HEARTBEAT_INTERVAL_SEC * 1000), pdTRUE,
        NULL, heartbeat_timer_cb);
    xTimerStart(hb_timer, 0);

    return 0;
}

static void _mqtt_on_message(event_type_t type, const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    event_t *event = malloc(sizeof(*event));

    event->type = type;
    event->mqtt_message.topic = strdup(topic);
    event->mqtt_message.payload = malloc(len);
    memcpy(event->mqtt_message.payload, payload, len);
    event->mqtt_message.len = len;
    event->mqtt_message.ctx = ctx;

    ESP_LOGD(TAG, "Queuing event MQTT message %d (%s, %p, %u, %p)", type, topic,
        payload, len, ctx);
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _network_on_connected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_NETWORK_CONNECTED;

    ESP_LOGD(TAG, "Queuing event NETWORK_CONNECTED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _network_on_disconnected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_NETWORK_DISCONNECTED;

    ESP_LOGD(TAG, "Queuing event NETWORK_DISCONNECTED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_OTA_MQTT, topic, payload, len, ctx);
}

static void _ota_on_completed(ota_type_t type, ota_err_t err)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_OTA_COMPLETED;
    event->ota_completed.type = type;
    event->ota_completed.err = err;

    ESP_LOGD(TAG, "Queuing event HEARTBEAT_TIMER (%d, %d)", type, err);
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_MANAGEMENT_RESTART_MQTT, topic, payload, len,
        ctx);
}

static void _ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_HA_STATUS_MQTT, topic, payload, len, ctx);
}

static void _mqtt_on_connected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_MQTT_CONNECTED;

    ESP_LOGD(TAG, "Queuing event MQTT_CONNECTED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _mqtt_on_disconnected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_MQTT_DISCONNECTED;

    ESP_LOGD(TAG, "Queuing event MQTT_DISCONNECTED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ble_on_broadcaster_discovered(mac_addr_t mac, uint8_t *adv_data,
    size_t adv_data_len, int rssi, broadcaster_ops_t *ops)
{
    event_t *event = malloc(sizeof(*event));

    if (!event)
        return;
    if (!(event->ble_broadcaster_discovered.adv_data = malloc(adv_data_len)))
    {
        free(event);
        return;
    }

    event->type = EVENT_TYPE_BLE_BROADCASTER_DISCOVERED;
    memcpy(event->ble_broadcaster_discovered.mac, mac, sizeof(mac_addr_t));
    memcpy(event->ble_broadcaster_discovered.adv_data, adv_data, adv_data_len);
    event->ble_broadcaster_discovered.adv_data_len = adv_data_len;
    event->ble_broadcaster_discovered.rssi = rssi;
    event->ble_broadcaster_discovered.ops = ops;

    ESP_LOGD(TAG, "Queuing event BLE_BROADCASTER_DISCOVERED (" MAC_FMT ", "
        "%p, %u, %d)", MAC_PARAM(mac), adv_data, adv_data_len, rssi);
    event_post(event, EVENT_PRIO_LOW);
}

static void _ble_on_device_discovered(mac_addr_t mac, int rssi)
{
    event_t *event = malloc(sizeof(*event));
    char mac_str[18];

    /* Not mactoa(), it's not thread safe and we're in the BLE stack's task */
    snprintf(mac_str, sizeof(mac_str), MAC_FMT, MAC_PARAM(mac));

    event->type = EVENT_TYPE_BLE_DEVICE_DISCOVERED;
    memcpy(event->ble_device_discovered.mac, mac, sizeof(mac_addr_t));
    event->ble_device_discovered.rssi = rssi;

    ESP_LOGD(TAG, "Queuing event BLE_DEVICE_DISCOVERED (" MAC_FMT ", %d)",
        MAC_PARAM(mac), rssi);
    event_post(event, config_ble_should_connect(mac_str) ? EVENT_PRIO_NORMAL :
        EVENT_PRIO_LOW);
}

static void _ble_on_device_connected(mac_addr_t mac)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_BLE_DEVICE_CONNECTED;
    memcpy(event->ble_device_connected.mac, mac, sizeof(mac_addr_t));

    ESP_LOGD(TAG, "Queuing event BLE_DEVICE_CONNECTED (" MAC_FMT ")",
        MAC_PARAM(mac));
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ble_on_device_disconnected(mac_addr_t mac)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_BLE_DEVICE_DISCONNECTED;
    memcpy(event->ble_device_disconnected.mac, mac, sizeof(mac_addr_t));

    ESP_LOGD(TAG, "Queuing event BLE_DEVICE_DISCONNECTED (" MAC_FMT ")",
        MAC_PARAM(mac));
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ble_on_device_services_discovered(mac_addr_t mac)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_BLE_DEVICE_SERVICES_DISCOVERED;
    memcpy(event->ble_device_services_discovered.mac, mac, sizeof(mac_addr_t));

    ESP_LOGD(TAG, "Queuing event BLE_DEVICE_SERVICES_DISCOVERED (" MAC_FMT ")",
        MAC_PARAM(mac));
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ble_on_device_characteristic_value(mac_addr_t mac,
    ble_uuid_t service, ble_uuid_t characteristic, uint8_t index,
    uint8_t *value, size_t value_len)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_BLE_DEVICE_CHARACTERISTIC_VALUE;
    memcpy(event->ble_device_characteristic_value.mac, mac, sizeof(mac_addr_t));
    memcpy(event->ble_device_characteristic_value.service, service,
        sizeof(ble_uuid_t));
    memcpy(event->ble_device_characteristic_value.characteristic,
        characteristic, sizeof(ble_uuid_t));
    event->ble_device_characteristic_value.value = malloc(value_len);
    memcpy(event->ble_device_characteristic_value.value, value, value_len);
    event->ble_device_characteristic_value.value_len = value_len;
    event->ble_device_characteristic_value.index = index;

    ESP_LOGD(TAG, "Queuing event BLE_DEVICE_CHARACTERISTIC_VALUE (" MAC_FMT ", "
        UUID_FMT ", %p, %u)", MAC_PARAM(mac), UUID_PARAM(characteristic), value,
        value_len);
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _ble_on_mqtt_connected_cb(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_BLE_MQTT_CONNECTED, topic, payload, len, ctx);
}

static void _ble_on_mqtt_get(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_BLE_MQTT_GET, topic, payload, len, ctx);
}

static void _ble_on_mqtt_set(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_BLE_MQTT_SET, topic, payload, len, ctx);
}

void app_main()
{
    int config_failed;

    /* Roll back to the previous firmware if this one keeps crashing */
    boot_crash_check();

    /* Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Version: %s", BLE2MQTT_VER);

    /* Init configuration */
    config_failed = config_initialize();

    /* Init remote logging */
    ESP_ERROR_CHECK(log_initialize());

    /* Init OTA */
    ESP_ERROR_CHECK(ota_initialize());

    /* Init Network */
    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        /* Init Ethernet */
        ESP_ERROR_CHECK(eth_initialize());
        eth_hostname_set(device_name_get());
        eth_set_on_connected_cb(_network_on_connected);
        eth_set_on_disconnected_cb(_network_on_disconnected);
        break;
    case NETWORK_TYPE_WIFI:
        /* Init Wi-Fi */
        ESP_ERROR_CHECK(wifi_initialize());
        wifi_hostname_set(device_name_get());
        wifi_set_on_connected_cb(_network_on_connected);
        wifi_set_on_disconnected_cb(_network_on_disconnected);
        break;
    }

    /* Init mDNS */
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set(device_name_get());

    /* Init name resolver */
    ESP_ERROR_CHECK(resolve_initialize());

    /* Init MQTT */
    ESP_ERROR_CHECK(mqtt_initialize());
    mqtt_set_on_connected_cb(_mqtt_on_connected);
    mqtt_set_on_disconnected_cb(_mqtt_on_disconnected);

    /* Init BLE */
    ESP_ERROR_CHECK(ble_initialize());
    ble_set_on_broadcaster_discovered_cb(_ble_on_broadcaster_discovered);
    ble_set_on_device_discovered_cb(_ble_on_device_discovered);
    ble_set_on_device_connected_cb(_ble_on_device_connected);
    ble_set_on_device_disconnected_cb(_ble_on_device_disconnected);
    ble_set_on_device_services_discovered_cb(
        _ble_on_device_services_discovered);
    ble_set_on_device_characteristic_value_cb(
        _ble_on_device_characteristic_value);
    ble_set_on_passkey_requested_cb(ble_on_passkey_requested);

    /* Init web server */
    ESP_ERROR_CHECK(httpd_initialize());
    httpd_set_on_ota_completed_cb(_ota_on_completed);
    httpd_ble_responses = xQueueCreate(1, sizeof(httpd_ble_response_t));
    httpd_set_status_cb(httpd_status_get);
    httpd_set_ble_devices_cb(httpd_ble_devices_get);
    httpd_set_ble_device_cb(httpd_ble_device_get);

    /* Start BLE2MQTT task */
    ESP_ERROR_CHECK(start_ble2mqtt_task());

    /* Failed to load configuration or it wasn't set, create access point. An
     * Ethernet configuration doesn't need (and doesn't initialize) WiFi */
    if (config_failed || (config_network_type_get() == NETWORK_TYPE_WIFI &&
        !strcmp(config_network_wifi_ssid_get() ? : "", "MY_SSID")))
    {
        wifi_start_ap(device_name_get(), NULL);
        return;
    }

    network_configured = 1;
    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        eth_connect(eth_phy_atophy(config_network_eth_phy_get()),
            config_network_eth_phy_power_pin_get());
        break;
    case NETWORK_TYPE_WIFI:
        /* Start by connecting to network */
        wifi_connect(config_network_wifi_ssid_get(), config_network_wifi_password_get(),
            wifi_eap_atomethod(config_eap_method_get()),
            config_eap_identity_get(),
            config_eap_username_get(), config_eap_password_get(),
            config_eap_ca_cert_get(), config_eap_client_cert_get(),
            config_eap_client_key_get());
        break;
    }
}
