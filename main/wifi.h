#ifndef WIFI_H
#define WIFI_H

#include <stdint.h>

typedef enum {
    EAP_NONE,
    EAP_TLS,
    EAP_PEAP,
    EAP_TTLS
} eap_method_t;

typedef struct {
    uint32_t disconnects;
    uint32_t dhcp_timeouts;
    uint32_t driver_restarts;
    uint32_t roams;
    uint8_t last_reason;
} wifi_stats_t;

/* Event callback types */
typedef void (*wifi_on_connected_cb_t)(void);
typedef void (*wifi_on_disconnected_cb_t)(void);

eap_method_t wifi_eap_atomethod(const char *method);

/* Event handlers */
void wifi_set_on_connected_cb(wifi_on_connected_cb_t cb);
void wifi_set_on_disconnected_cb(wifi_on_disconnected_cb_t cb);

int wifi_initialize(void);
int wifi_start_ap(const char *ssid, const char *password);
int wifi_connect(const char *ssid, const char *password,
    eap_method_t eap_method, const char *eap_identity,
    const char *eap_username, const char *eap_password,
    const char *ca_cert, const char *client_cert, const char *client_key);
int wifi_reconnect(void);
int8_t wifi_rssi_get(void);
void wifi_stats_get(wifi_stats_t *stats);
uint8_t *wifi_mac_get(void);
void wifi_hostname_set(const char *hostname);

#endif
