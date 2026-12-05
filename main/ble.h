#ifndef BLE_H
#define BLE_H

#include "broadcasters.h"
#include "ble_utils.h"
#include <stddef.h>
#include <stdint.h>

/* Constants */
#define CHAR_PROP_BROADCAST (1 << 0)
#define CHAR_PROP_READ      (1 << 1)
#define CHAR_PROP_WRITE_NR  (1 << 2)
#define CHAR_PROP_WRITE     (1 << 3)
#define CHAR_PROP_NOTIFY    (1 << 4)
#define CHAR_PROP_INDICATE  (1 << 5)
#define CHAR_PROP_AUTH      (1 << 6)
#define CHAR_PROP_EXT_PROP  (1 << 7)

/* Types */
typedef struct {
    char name[32];
    mac_addr_t mac;
    bool connected;
    int8_t rssi;
    const char *broadcaster;
    uint32_t last_seen; /* Uptime, in seconds */
    uint16_t characteristics; /* Number discovered (connected devices) */
} ble_dev_t;

/* Characteristic information, for the web UI */
typedef void (*ble_on_characteristic_info_cb_t)(void *ctx,
    ble_uuid_t service_uuid, ble_uuid_t characteristic_uuid, uint8_t index,
    uint8_t properties, const char *value, uint32_t value_time);

/* Event callback types */
typedef void (*ble_on_broadcaster_discovered_cb_t)(mac_addr_t mac,
    uint8_t *adv_data, size_t adv_data_len, int rssi, broadcaster_ops_t *ops);
typedef void (*ble_on_device_discovered_cb_t)(mac_addr_t mac, int rssi);
typedef void (*ble_on_device_connected_cb_t)(mac_addr_t mac);
typedef void (*ble_on_device_disconnected_cb_t)(mac_addr_t mac);
typedef void (*ble_on_device_services_discovered_cb_t)(mac_addr_t mac);
typedef void (*ble_on_device_characteristic_found_cb_t)(mac_addr_t mac,
    ble_uuid_t service_uuid, ble_uuid_t characteristic_uuid, uint8_t index,
    uint8_t properties);
typedef void (*ble_on_device_characteristic_value_cb_t)(mac_addr_t mac,
    ble_uuid_t service, ble_uuid_t characteristic, uint8_t index,
    uint8_t *value, size_t value_len);
typedef uint32_t (*ble_on_passkey_requested_cb_t)(mac_addr_t mac);

/* Event handlers */
void ble_set_on_broadcaster_discovered_cb(
    ble_on_broadcaster_discovered_cb_t cb);
void ble_set_on_device_discovered_cb(ble_on_device_discovered_cb_t cb);
void ble_set_on_device_connected_cb(ble_on_device_connected_cb_t cb);
void ble_set_on_device_disconnected_cb(ble_on_device_disconnected_cb_t cb);
void ble_set_on_device_services_discovered_cb(
    ble_on_device_services_discovered_cb_t cb);
void ble_set_on_device_characteristic_value_cb(
    ble_on_device_characteristic_value_cb_t cb);
void ble_set_on_passkey_requested_cb(ble_on_passkey_requested_cb_t cb);

/* BLE Operations */
void ble_clear_bonding_info(void);

int ble_scan_start(void);
int ble_scan_stop(void);

int ble_connect(mac_addr_t mac);
int ble_disconnect(mac_addr_t mac);
int ble_disconnect_all(void);

int ble_services_scan(mac_addr_t mac);
int ble_foreach_characteristic(mac_addr_t mac,
    ble_on_device_characteristic_found_cb_t cb);

int ble_characteristic_read(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index);
int ble_characteristic_write(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, const uint8_t *value,
    size_t value_len);
int ble_characteristic_notify_register(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index);
int ble_characteristic_notify_unregister(mac_addr_t mac,
    ble_uuid_t service_uuid, ble_uuid_t characteristic_uuid, uint8_t index);

/* Management */
ble_dev_t *ble_devices_list_get(size_t *number_of_devices);
void ble_devices_list_free(ble_dev_t *devices);
/* Iterate a device's discovered characteristics without triggering a GATT
 * discovery. Called with the device list locked, keep the callback short */
int ble_foreach_characteristic_info(mac_addr_t mac,
    ble_on_characteristic_info_cb_t cb, void *ctx);
/* Remember the last (formatted) value of a characteristic */
int ble_characteristic_value_cache(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, const char *value);

/* Name of the task holding the devices lock, or NULL. For the task watchdog's
 * ISR */
const char *ble_lock_holder_get_from_isr(void);

int ble_initialize(void);

#endif
