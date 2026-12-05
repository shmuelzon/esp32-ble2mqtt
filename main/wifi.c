#include "wifi.h"
#include <esp_eap_client.h>
#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <arpa/inet.h>
#include <inttypes.h>
#include <string.h>

static const char *TAG = "WiFi";

/* Reconnection back-off: the first few attempts are immediate, after that we
 * back off exponentially (with jitter) so a struggling AP isn't hammered by us
 * and the rest of the (IoT) clients all retrying at the same time */
#define RECONNECT_IMMEDIATE_ATTEMPTS 3
#define RECONNECT_MAX_DELAY_MS (30 * 1000)
#define RECONNECT_JITTER_MS 1000
/* Network watchdog */
#define WATCHDOG_INTERVAL_MS (10 * 1000)
#define WATCHDOG_NO_IP_TIMEOUT_US (60 * 1000000LL) /* Associated, no DHCP */
#define WATCHDOG_DRIVER_RESTART_US (5 * 60 * 1000000LL)
#define WATCHDOG_REBOOT_US (30 * 60 * 1000000LL)
/* Roaming: the station picks an AP when connecting and never reconsiders, so
 * it can get stuck on a far AP (e.g. after APs restart). If the signal stays
 * low, look for a better AP, at most every ROAM_CHECK_INTERVAL. The decision
 * is relative (ROAM_MIN_IMPROVEMENT_DB), so an RSSI offset doesn't matter */
#define ROAM_RSSI_THRESHOLD -80
#define ROAM_MIN_IMPROVEMENT_DB 8
#define ROAM_CHECK_INTERVAL_US (10 * 60 * 1000000LL)
#define MAX_TX_POWER 78

static wifi_on_connected_cb_t on_connected_cb = NULL;
static wifi_on_disconnected_cb_t on_disconnected_cb = NULL;
static char *wifi_hostname = NULL;
static esp_netif_t *wifi_netif = NULL;
static esp_timer_handle_t reconnect_timer = NULL;
static esp_timer_handle_t watchdog_timer = NULL;
static esp_timer_handle_t roam_timer = NULL;
static volatile int should_reconnect = 0;
static volatile int is_associated = 0, has_ip = 0, driver_restarted = 0;
static volatile int scanning = 0, roam_scanning = 0;
/* Roaming: the AP we're leaving for, and whether the next connection attempt
 * is locked to it */
static uint8_t roam_target_bssid[6];
static volatile int roam_pending = 0, roam_target_set = 0;

static void sta_bssid_lock(const uint8_t *bssid, uint8_t channel);
static volatile int64_t associated_since = 0, ip_lost_since = 0;
static uint32_t consecutive_failures = 0;
static wifi_stats_t stats;

void wifi_set_on_connected_cb(wifi_on_connected_cb_t cb)
{
    on_connected_cb = cb;
}

void wifi_set_on_disconnected_cb(wifi_on_disconnected_cb_t cb)
{
    on_disconnected_cb = cb;
}

uint8_t *wifi_mac_get(void)
{
    static uint8_t mac[6] = {};

    if (!mac[0])
        esp_wifi_get_mac(WIFI_IF_STA, mac);

    return mac;
}

void wifi_hostname_set(const char *hostname)
{
    if (wifi_hostname)
        free(wifi_hostname);
    wifi_hostname = strdup(hostname);
}

int8_t wifi_rssi_get(void)
{
    wifi_ap_record_t ap_info;

    if (esp_wifi_sta_get_ap_info(&ap_info) != ESP_OK)
        return 0;

    return ap_info.rssi;
}

/* Notify the application we lost connectivity, only if it was told we had it.
 * Every failed (re)connection attempt generates a disconnection event, we don't
 * want to tear down everything on top of the network for each one */
static void ip_lost(void)
{
    if (!has_ip)
        return;

    has_ip = 0;
    ip_lost_since = esp_timer_get_time();
    driver_restarted = 0;
    if (on_disconnected_cb)
        on_disconnected_cb();
}

/* Start a connection attempt. Every so often (and on start), scan first and
 * log what we see, to help tell RF issues from AP issues */
static void connect_attempt(void)
{
    wifi_scan_config_t scan = { .show_hidden = false };

    if (consecutive_failures % 10 == 0 &&
        esp_wifi_scan_start(&scan, false) == ESP_OK)
    {
        scanning = 1;
        return;
    }

    esp_wifi_connect();
}

static void scan_log(void)
{
    uint16_t i, num = 0;
    wifi_ap_record_t *aps;

    esp_wifi_scan_get_ap_num(&num);
    if (num > 20)
        num = 20;
    if (!(aps = calloc(num ? num : 1, sizeof(*aps))))
    {
        esp_wifi_clear_ap_list();
        return;
    }
    esp_wifi_scan_get_ap_records(&num, aps);
    ESP_LOGI(TAG, "Scan found %u APs", num);
    for (i = 0; i < num; i++)
    {
        ESP_LOGI(TAG, "  %-24.24s " MACSTR " ch %2d RSSI %4d auth %d",
            (char *)aps[i].ssid, MAC2STR(aps[i].bssid), aps[i].primary,
            aps[i].rssi, aps[i].authmode);
    }
    free(aps);
}

static void schedule_reconnect(void)
{
    uint32_t delay_ms = 0, n;

    if (!should_reconnect)
        return;

    n = consecutive_failures++;
    if (n >= RECONNECT_IMMEDIATE_ATTEMPTS)
    {
        n -= RECONNECT_IMMEDIATE_ATTEMPTS;
        delay_ms = n >= 5 ? RECONNECT_MAX_DELAY_MS : 1000U << n;
        if (delay_ms > RECONNECT_MAX_DELAY_MS)
            delay_ms = RECONNECT_MAX_DELAY_MS;
        delay_ms += esp_random() % RECONNECT_JITTER_MS;
    }

    if (!delay_ms)
    {
        connect_attempt();
        return;
    }

    ESP_LOGI(TAG, "Reconnecting in %" PRIu32 "ms (attempt %" PRIu32 ")",
        delay_ms, consecutive_failures);
    esp_timer_stop(reconnect_timer);
    esp_timer_start_once(reconnect_timer, (uint64_t)delay_ms * 1000);
}

static void reconnect_timer_cb(void *arg)
{
    if (should_reconnect && !is_associated)
        connect_attempt();
}

static void watchdog_timer_cb(void *arg)
{
    int64_t now = esp_timer_get_time();
    int64_t down_for = now - ip_lost_since;

    if (!should_reconnect || has_ip)
        return;

    /* Associated but DHCP never completed (seen with an overloaded network),
     * force a fresh association rather than waiting forever */
    if (is_associated && now - associated_since > WATCHDOG_NO_IP_TIMEOUT_US)
    {
        ESP_LOGW(TAG, "Associated for %llds without an IP address, "
            "reassociating", (now - associated_since) / 1000000);
        stats.dhcp_timeouts++;
        associated_since = now;
        esp_wifi_disconnect();
        return;
    }

    if (down_for > WATCHDOG_REBOOT_US)
    {
        ESP_LOGE(TAG, "Network down for %llds, rebooting", down_for / 1000000);
        esp_restart();
    }

    /* Some failure modes are only recovered by restarting the WiFi driver */
    if (down_for > WATCHDOG_DRIVER_RESTART_US && !driver_restarted)
    {
        ESP_LOGW(TAG, "Network down for %llds, restarting WiFi driver",
            down_for / 1000000);
        driver_restarted = 1;
        stats.driver_restarts++;
        esp_timer_stop(reconnect_timer);
        esp_wifi_stop();
        is_associated = 0;
        scanning = roam_scanning = 0;
        if (roam_pending || roam_target_set)
        {
            roam_pending = roam_target_set = 0;
            sta_bssid_lock(NULL, 0);
        }
        consecutive_failures = 0;
        /* WIFI_EVENT_STA_START will kick off a new connection */
        esp_wifi_start();
        /* This doesn't survive a driver stop/start */
        esp_wifi_set_max_tx_power(MAX_TX_POWER);
    }
}

/* Lock the station's configuration to a specific AP, or release it so the
 * strongest AP is picked. Only called while disconnected */
static void sta_bssid_lock(const uint8_t *bssid, uint8_t channel)
{
    wifi_config_t config;

    if (esp_wifi_get_config(WIFI_IF_STA, &config) != ESP_OK)
        return;

    config.sta.bssid_set = bssid != NULL;
    if (bssid)
        memcpy(config.sta.bssid, bssid, sizeof(config.sta.bssid));
    config.sta.channel = channel;
    esp_wifi_set_config(WIFI_IF_STA, &config);
}

/* Called on every disconnection. Connecting picks the strongest AP, which is
 * usually the one we just left (its signal is measured right before
 * connecting), so a roam connects to the AP chosen by the scan specifically.
 * Any following disconnection, including failing to connect to it, releases
 * the lock */
static void roam_disconnected(void)
{
    if (roam_pending)
    {
        roam_pending = 0;
        roam_target_set = 1;
        /* Don't pin the channel: connecting with it set failed to find the
         * AP repeatedly (reason 201), while a full scan found it right after */
        sta_bssid_lock(roam_target_bssid, 0);
    }
    else if (roam_target_set)
    {
        roam_target_set = 0;
        /* Still had an IP, we did connect to it and lost it later */
        if (!has_ip)
        {
            ESP_LOGW(TAG, "Failed roaming to " MACSTR ", connecting to the "
                "strongest AP", MAC2STR(roam_target_bssid));
        }
        sta_bssid_lock(NULL, 0);
    }
}

/* (Re-)arm the low RSSI event, it only fires once per arming */
static void roam_arm(void)
{
    esp_wifi_set_rssi_threshold(ROAM_RSSI_THRESHOLD);
}

static void roam_timer_cb(void *arg)
{
    if (has_ip)
        roam_arm();
}

static void roam_check_start(void)
{
    wifi_scan_config_t scan = { .show_hidden = false };
    wifi_config_t config;

    if (!has_ip || roam_scanning || scanning)
        return;

    /* Only look for APs of our own SSID */
    if (esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK)
        scan.ssid = config.sta.ssid;

    ESP_LOGI(TAG, "Signal below %d dBm, looking for a better AP",
        ROAM_RSSI_THRESHOLD);
    if (esp_wifi_scan_start(&scan, false) == ESP_OK)
        roam_scanning = 1;
    else
        esp_timer_start_once(roam_timer, ROAM_CHECK_INTERVAL_US);
}

static void roam_check_done(void)
{
    wifi_ap_record_t current, *aps = NULL;
    uint16_t i, num = 0;
    int best = -1;

    roam_scanning = 0;
    /* Whatever we decide, check again later (if the signal is still low) */
    esp_timer_stop(roam_timer);
    esp_timer_start_once(roam_timer, ROAM_CHECK_INTERVAL_US);

    if (esp_wifi_scan_get_ap_num(&num) != ESP_OK || !num ||
        !(aps = calloc(num, sizeof(*aps))))
    {
        esp_wifi_clear_ap_list();
        return;
    }
    esp_wifi_scan_get_ap_records(&num, aps);

    if (!has_ip || esp_wifi_sta_get_ap_info(&current) != ESP_OK)
        goto out;

    for (i = 0; i < num; i++)
    {
        if (memcmp(aps[i].bssid, current.bssid, sizeof(current.bssid)) &&
            (best < 0 || aps[i].rssi > aps[best].rssi))
        {
            best = i;
        }
    }

    if (best < 0 || aps[best].rssi < current.rssi + ROAM_MIN_IMPROVEMENT_DB)
    {
        ESP_LOGI(TAG, "Staying on " MACSTR " (%d dBm), best alternative: "
            "%d dBm", MAC2STR(current.bssid), current.rssi,
            best < 0 ? 0 : aps[best].rssi);
        goto out;
    }

    ESP_LOGW(TAG, "Roaming from " MACSTR " (%d dBm) to " MACSTR " (%d dBm)",
        MAC2STR(current.bssid), current.rssi, MAC2STR(aps[best].bssid),
        aps[best].rssi);
    stats.roams++;
    memcpy(roam_target_bssid, aps[best].bssid, sizeof(roam_target_bssid));
    roam_pending = 1;
    /* Skip the reconnect back-off, the disconnection event locks the next
     * connection to the chosen AP */
    consecutive_failures = 0;
    esp_wifi_disconnect();

out:
    free(aps);
}

static void event_handler(void* arg, esp_event_base_t event_base,
    int32_t event_id, void* event_data)
{
    if (event_base == WIFI_EVENT)
    {
        switch (event_id) {
        case WIFI_EVENT_STA_START:
            if (wifi_hostname)
                esp_netif_set_hostname(wifi_netif, wifi_hostname);
            if (should_reconnect)
                connect_attempt();
            break;
        case WIFI_EVENT_SCAN_DONE:
            if (roam_scanning)
            {
                roam_check_done();
                break;
            }
            if (!scanning)
                break;
            scanning = 0;
            scan_log();
            if (should_reconnect && !is_associated)
                esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_BSS_RSSI_LOW:
            roam_check_start();
            break;
        case WIFI_EVENT_STA_CONNECTED:
            {
                wifi_event_sta_connected_t *event = event_data;

                ESP_LOGI(TAG, "Associated with " MACSTR " (channel %d)",
                    MAC2STR(event->bssid), event->channel);
                is_associated = 1;
                associated_since = esp_timer_get_time();
                break;
            }
        case WIFI_EVENT_STA_DISCONNECTED:
            {
                wifi_event_sta_disconnected_t *event = event_data;

                ESP_LOGI(TAG, "Disconnected from " MACSTR ", reason %d, "
                    "RSSI %d", MAC2STR(event->bssid), event->reason,
                    event->rssi);
                is_associated = 0;
                stats.disconnects++;
                stats.last_reason = event->reason;
                roam_disconnected();
                ip_lost();
                schedule_reconnect();
                break;
            }
        default:
            ESP_LOGD(TAG, "Unhandled WiFi event (%" PRId32 ")", event_id);
            break;
        }
    }
    else if (event_base == IP_EVENT)
    {
        switch (event_id) {
        case IP_EVENT_STA_GOT_IP:
            {
                ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

                ESP_LOGI(TAG, "Got IP address: " IPSTR " (RSSI %d)",
                    IP2STR(&event->ip_info.ip), wifi_rssi_get());
                consecutive_failures = 0;
                if (has_ip)
                {
                    /* IP changed without losing the previous one, restart
                     * everything on top of the network */
                    ip_lost();
                }
                has_ip = 1;
                roam_arm();
                if (on_connected_cb)
                    on_connected_cb();
                break;
            }
        case IP_EVENT_STA_LOST_IP:
            /* E.g. DHCP lease renewal failed while still associated. Also
             * fired after a short association that never got an address */
            if (has_ip)
                ESP_LOGW(TAG, "Lost IP address");
            ip_lost();
            break;
        default:
            ESP_LOGD(TAG, "Unhandled IP event (%" PRId32 ")", event_id);
            break;
        }
    }
}

eap_method_t wifi_eap_atomethod(const char *method)
{
    if (method == NULL)
        return EAP_NONE;

    struct {
        const char *name;
        int method;
    } *p, methods[] = {
        { "TLS", EAP_TLS },
        { "PEAP", EAP_PEAP },
        { "TTLS", EAP_TTLS },
        { NULL, EAP_NONE }
    };

    for (p = methods; p->name; p++)
    {
        if (!strcmp(p->name, method))
            break;
    }

    return p->method;
}

int wifi_start_ap(const char *ssid, const char *password)
{
    wifi_config_t wifi_config = { .ap = { .max_connection = 1 } };
    strncpy((char *)wifi_config.ap.ssid, ssid, 32);
    if (password)
    {
        strncpy((char *)wifi_config.sta.password, password, 64);
        wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    }
    else
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;

    wifi_netif = esp_netif_create_default_wifi_ap();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    return 0;
}

int wifi_connect(const char *ssid, const char *password,
    eap_method_t eap_method, const char *eap_identity,
    const char *eap_username, const char *eap_password,
    const char *ca_cert, const char *client_cert, const char *client_key)
{
    wifi_config_t wifi_config = {
        .sta = {
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
            .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
        }
    };
    strncpy((char *)wifi_config.sta.ssid, ssid, 32);
    if (password)
        strncpy((char *)wifi_config.sta.password, password, 64);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    if (eap_method)
    {
        if (ca_cert)
        {
            ESP_ERROR_CHECK(esp_eap_client_set_ca_cert((uint8_t *)ca_cert,
                strlen(ca_cert)));
        }
        if (client_cert)
        {
            ESP_ERROR_CHECK(esp_eap_client_set_certificate_and_key(
                (uint8_t *)client_cert, strlen(client_cert),
                (uint8_t *)client_key, client_key ? strlen(client_key) : 0,
                NULL, 0));
        }
        if (eap_identity)
        {
            ESP_ERROR_CHECK(esp_eap_client_set_identity((uint8_t *)eap_identity,
                strlen(eap_identity)));
        }
        if (eap_method == EAP_PEAP || eap_method == EAP_TTLS)
        {
            if (eap_username || eap_password)
            {
                ESP_ERROR_CHECK(esp_eap_client_set_username(
                    (uint8_t *)eap_username, strlen(eap_username)));
                ESP_ERROR_CHECK(esp_eap_client_set_password(
                    (uint8_t *)eap_password, strlen(eap_password)));
            }
            else
            {
                ESP_LOGE(TAG, "Username and password are required for "
                    "Tunneled TLS or Protected EAP");
            }
        }
        ESP_ERROR_CHECK(esp_wifi_sta_enterprise_enable());
    }
    ESP_LOGI(TAG, "Connecting to SSID %s", wifi_config.sta.ssid);
    should_reconnect = 1;
    ip_lost_since = esp_timer_get_time();
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(MAX_TX_POWER));
    /* Note: modem sleep can't be disabled (WIFI_PS_NONE) while BLE is enabled,
     * the coexistence scheme requires it */
    esp_timer_start_periodic(watchdog_timer, WATCHDOG_INTERVAL_MS * 1000);

    return 0;
}

int wifi_reconnect(void)
{
    return esp_wifi_disconnect();
}

void wifi_stats_get(wifi_stats_t *out)
{
    *out = stats;
}

int wifi_initialize(void)
{
    esp_timer_create_args_t reconnect_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    esp_timer_create_args_t watchdog_args = {
        .callback = watchdog_timer_cb,
        .name = "wifi_watchdog",
    };
    esp_timer_create_args_t roam_args = {
        .callback = roam_timer_cb,
        .name = "wifi_roam",
    };

    ESP_LOGD(TAG, "Initializing WiFi station");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL));

    ESP_ERROR_CHECK(esp_timer_create(&reconnect_args, &reconnect_timer));
    ESP_ERROR_CHECK(esp_timer_create(&watchdog_args, &watchdog_timer));
    ESP_ERROR_CHECK(esp_timer_create(&roam_args, &roam_timer));

    return 0;
}
