#include "ble.h"
#include "broadcasters.h"
#include <esp_bt.h>
#include <esp_bt_main.h>
#include <esp_gap_ble_api.h>
#include <esp_gattc_api.h>
#include <esp_gatt_defs.h>
#include <esp_gatt_common_api.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#include <freertos/semphr.h>
#include <endian.h>
#include <string.h>

/* Constants */
#define INVALID_HANDLE 0

static const char *TAG = "BLE";
static esp_ble_scan_params_t ble_scan_params = {
    .scan_type = BLE_SCAN_TYPE_ACTIVE,
    .own_addr_type = BLE_ADDR_TYPE_RANDOM,
    .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
    /* Scan interval. This is defined as the time interval from
     * when the Controller started its last LE scan until it begins the
     * subsequent LE scan.
     * Range: 0x0004 to 0x4000 Default: 0x0010 (10 ms)
     * Time = N * 0.625 msec
     * Time Range: 2.5 msec to 10.24 seconds
     */
    .scan_interval = 0x80, /* 128 * 0.625ms = 80ms */
    /* Scan window. The duration of the LE scan. LE_Scan_Window shall be
     * less than or equal to LE_Scan_Interval
     * Range: 0x0004 to 0x4000 Default: 0x0010 (10 ms)
     * Time = N * 0.625 msec
     * Time Range: 2.5 msec to 10240 msec
     */
    .scan_window = 0x10, /* 16 * 0.625ms = 10ms */
};

/* Types */
typedef enum {
    BLE_OPERATION_TYPE_CONNECT,
    BLE_OPERATION_TYPE_READ,
    BLE_OPERATION_TYPE_WRITE,
    BLE_OPERATION_TYPE_WRITE_NR,
    BLE_OPERATION_TYPE_WRITE_CHAR,
} ble_operation_type_t;

typedef struct ble_operation_t {
    struct ble_operation_t *next;
    ble_operation_type_t type;
    ble_device_t *device;
    ble_characteristic_t *characteristic;
    size_t len;
    uint8_t *value;
} ble_operation_t;

/* Internal state */
static uint8_t scan_requested = 0;
static esp_gatt_if_t g_gattc_if = ESP_GATT_IF_NONE;
static ble_device_t *devices_list = NULL;
/* Accessed from the BLE stack's task, the timer task and the application's
 * task, protected by devices_list_semaphore (operations point at devices) */
static ble_operation_t *operation_queue = NULL;
static TimerHandle_t purge_device_list_timer = NULL;
static SemaphoreHandle_t devices_list_semaphore = NULL;

/* Callback functions */
static ble_on_broadcaster_discovered_cb_t on_broadcaster_discovered_cb = NULL;
static ble_on_device_discovered_cb_t on_device_discovered_cb = NULL;
static ble_on_device_connected_cb_t on_device_connected_cb = NULL;
static ble_on_device_disconnected_cb_t on_device_disconnected_cb = NULL;
static ble_on_device_services_discovered_cb_t
    on_device_services_discovered_cb = NULL;
static ble_on_device_characteristic_value_cb_t
    on_device_characteristic_value_cb = NULL;
static ble_on_passkey_requested_cb_t on_passkey_requested_cb = NULL;

void ble_set_on_broadcaster_discovered_cb(ble_on_broadcaster_discovered_cb_t cb)
{
    on_broadcaster_discovered_cb = cb;
}

void ble_set_on_device_discovered_cb(ble_on_device_discovered_cb_t cb)
{
    on_device_discovered_cb = cb;
}

void ble_set_on_device_connected_cb(ble_on_device_connected_cb_t cb)
{
    on_device_connected_cb = cb;
}

void ble_set_on_device_disconnected_cb(ble_on_device_disconnected_cb_t cb)
{
    on_device_disconnected_cb = cb;
}

void ble_set_on_device_services_discovered_cb(
    ble_on_device_services_discovered_cb_t cb)
{
    on_device_services_discovered_cb = cb;
}

void ble_set_on_device_characteristic_value_cb(
    ble_on_device_characteristic_value_cb_t cb)
{
    on_device_characteristic_value_cb = cb;
}

void ble_set_on_passkey_requested_cb(ble_on_passkey_requested_cb_t cb)
{
    on_passkey_requested_cb = cb;
}

/* BLE Queue */
static void ble_operation_remove_by_type(ble_operation_t **queue,
    ble_operation_type_t type)
{
    ble_operation_t *tmp, **cur = queue;

    while (*cur)
    {
        if ((*cur)->type == type)
        {
            tmp = *cur;
            *cur = (*cur)->next;
            if (tmp->len)
                free(tmp->value);
            free(tmp);
        }
        else
            cur = &(*cur)->next;
    }
}

static void ble_operation_remove_by_mac(ble_operation_t **queue,
    mac_addr_t mac)
{
    ble_operation_t *tmp, **cur = queue;

    while (*cur)
    {
        if (ble_mac_equal((*cur)->device->mac, mac))
        {
            tmp = *cur;
            *cur = (*cur)->next;
            if (tmp->len)
                free(tmp->value);
            free(tmp);
        }
        else
            cur = &(*cur)->next;
    }
}

/* What performing an operation needs, copied while holding the lock. The
 * esp_ble_*() functions post to the BLE stack's task and block while its queue
 * is full, so they must not be called with devices_list_semaphore held: the
 * stack's task takes it in its callbacks, it would stop draining its queue and
 * neither would ever continue */
typedef struct {
    ble_operation_type_t type;
    mac_addr_t mac;
    esp_ble_addr_type_t addr_type;
    uint16_t conn_id;
    uint16_t handle;
    size_t len;
    uint8_t *value;
} ble_operation_args_t;

static void ble_operation_perform(ble_operation_args_t *op)
{
    switch (op->type)
    {
    case BLE_OPERATION_TYPE_CONNECT:
        /* Stop scanning while attempting to connect */
        esp_ble_gap_stop_scanning();
        esp_ble_gattc_open(g_gattc_if, op->mac, op->addr_type, true);
        break;
    case BLE_OPERATION_TYPE_READ:
        esp_ble_gattc_read_char(g_gattc_if, op->conn_id, op->handle,
            ESP_GATT_AUTH_REQ_NONE);
        break;
    case BLE_OPERATION_TYPE_WRITE:
        esp_ble_gattc_write_char(g_gattc_if, op->conn_id, op->handle, op->len,
            op->value, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        break;
    case BLE_OPERATION_TYPE_WRITE_NR:
        esp_ble_gattc_write_char(g_gattc_if, op->conn_id, op->handle, op->len,
            op->value, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
        break;
    case BLE_OPERATION_TYPE_WRITE_CHAR:
        esp_ble_gattc_write_char_descr(g_gattc_if, op->conn_id, op->handle,
            op->len, op->value, ESP_GATT_WRITE_TYPE_RSP,
            ESP_GATT_AUTH_REQ_NONE);
        break;
    }
}

static void ble_operation_dequeue(ble_operation_t **queue)
{
    ble_operation_t *operation;
    ble_operation_args_t op;

    do
    {
        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

        /* Queue is empty, nothing to do */
        if (!(operation = *queue))
        {
            xSemaphoreGiveRecursive(devices_list_semaphore);
            return;
        }

        *queue = operation->next;
        ESP_LOGD(TAG, "Dequeue: type: %d, device: " MAC_FMT ", char: " UUID_FMT
            ", len: %u, val: %p", operation->type,
            MAC_PARAM(operation->device->mac),
            UUID_PARAM(operation->characteristic->uuid), operation->len,
            operation->value);

        /* The device may be removed once the lock is released */
        op.type = operation->type;
        memcpy(op.mac, operation->device->mac, sizeof(op.mac));
        op.addr_type = operation->device->addr_type;
        op.conn_id = operation->device->conn_id;
        op.handle = operation->type == BLE_OPERATION_TYPE_WRITE_CHAR ?
            operation->characteristic->client_config_handle :
            operation->characteristic->handle;
        op.len = operation->len;
        op.value = operation->value;
        free(operation);

        xSemaphoreGiveRecursive(devices_list_semaphore);

        ble_operation_perform(&op);
        if (op.len)
            free(op.value);
    /* Enabling notifications doesn't wait for a response, perform the next */
    } while (op.type == BLE_OPERATION_TYPE_WRITE_CHAR);
}

static void ble_queue_timer_cb(TimerHandle_t xTimer)
{
    ESP_LOGD(TAG, "Queue timer expired");
    ble_operation_dequeue(&operation_queue);
}

static void ble_operation_enqueue(ble_operation_t **queue,
    ble_operation_type_t type, ble_device_t *device,
    ble_characteristic_t *characteristic, size_t len, const uint8_t *value)
{
    static TimerHandle_t timer = NULL;
    static ble_characteristic_t null_characteristic;
    ble_operation_t **iter, *operation = malloc(sizeof(*operation));

    operation->next = NULL;
    operation->type = type;
    operation->device = device;
    operation->characteristic = characteristic ? : &null_characteristic;
    operation->len = len;
    if (len)
    {
        operation->value = malloc(len);
        memcpy(operation->value, value, len);
    }
    else
        operation->value = NULL;

    ESP_LOGD(TAG, "Enqueue: type: %d, device: " MAC_FMT ", char: " UUID_FMT ", "
        "len: %u, val: %p", operation->type, MAC_PARAM(operation->device->mac),
        UUID_PARAM(operation->characteristic->uuid), operation->len,
        operation->value);

    for (iter = queue; *iter; iter = &(*iter)->next);
    *iter = operation;

    /* Create timer */
    if (timer == NULL)
    {
        timer = xTimerCreate("ble_queue", pdMS_TO_TICKS(500), pdFALSE, NULL,
            ble_queue_timer_cb);
    }

    /* First item in queue or timer is already running, reset timer */
    if (!(*queue)->next || xTimerIsTimerActive(timer))
        xTimerReset(timer, 0);
}

void ble_clear_bonding_info(void)
{
    int i, dev_num = esp_ble_get_bond_device_num();

    esp_ble_bond_dev_t *dev_list = (esp_ble_bond_dev_t *)malloc(
        sizeof(esp_ble_bond_dev_t) * dev_num);

    esp_ble_get_bond_device_list(&dev_num, dev_list);
    for (i = 0; i < dev_num; i++)
        esp_ble_remove_bond_device(dev_list[i].bd_addr);

    /* Block until all bonding information is removed */
    while (esp_ble_get_bond_device_num())
        vTaskDelay(500 / portTICK_PERIOD_MS);

    free(dev_list);
}

int ble_scan_start(void)
{
    ESP_LOGD(TAG, "Starting BLE scan");
    if (scan_requested)
        return 0;

    scan_requested = 1;
    return esp_ble_gap_start_scanning(-1);
}

int ble_scan_stop(void)
{
    ESP_LOGD(TAG, "Stopping BLE scan");
    if (!scan_requested)
        return 0;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);
    ble_operation_remove_by_type(&operation_queue, BLE_OPERATION_TYPE_CONNECT);
    xSemaphoreGiveRecursive(devices_list_semaphore);

    scan_requested = 0;
    return esp_ble_gap_stop_scanning();
}

int ble_connect(mac_addr_t mac)
{
    ble_device_t *device;
    int ret = -1;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(device = ble_device_find_by_mac(devices_list, mac)))
        goto Exit;

    ble_operation_enqueue(&operation_queue, BLE_OPERATION_TYPE_CONNECT, device,
        NULL, 0, NULL);

    ret = 0;

Exit:
    xSemaphoreGiveRecursive(devices_list_semaphore);
    return ret;
}

int ble_disconnect(mac_addr_t mac)
{
    ble_device_t *dev;
    uint16_t conn_id;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(dev = ble_device_find_by_mac(devices_list, mac)))
    {
        xSemaphoreGiveRecursive(devices_list_semaphore);
        return -1;
    }

    /* Remove queued requests for this device */
    ble_operation_remove_by_mac(&operation_queue, dev->mac);
    conn_id = dev->conn_id;

    xSemaphoreGiveRecursive(devices_list_semaphore);

    /* Not connected, nothing to close */
    if (conn_id == 0xffff)
        return 0;

    return esp_ble_gattc_close(g_gattc_if, conn_id);
}

int ble_disconnect_all(void)
{
    ble_device_t *dev;
    uint16_t conn_ids[CONFIG_BT_ACL_CONNECTIONS];
    size_t i, count = 0;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    /* All queued requests are for cached devices */
    while (operation_queue)
    {
        ble_operation_remove_by_mac(&operation_queue,
            operation_queue->device->mac);
    }

    /* The list holds every device seen recently, only close the connected ones.
     * Closing them all floods the BLE stack's queue */
    for (dev = devices_list; dev && count < CONFIG_BT_ACL_CONNECTIONS;
        dev = dev->next)
    {
        if (dev->conn_id != 0xffff)
            conn_ids[count++] = dev->conn_id;
    }

    xSemaphoreGiveRecursive(devices_list_semaphore);

    for (i = 0; i < count; i++)
        esp_ble_gattc_close(g_gattc_if, conn_ids[i]);

    return 0;
}

int ble_services_scan(mac_addr_t mac)
{
    ble_device_t *dev;
    uint16_t conn_id;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(dev = ble_device_find_by_mac(devices_list, mac)))
    {
        xSemaphoreGiveRecursive(devices_list_semaphore);
        return -1;
    }
    conn_id = dev->conn_id;

    xSemaphoreGiveRecursive(devices_list_semaphore);

    return esp_ble_gattc_search_service(g_gattc_if, conn_id, NULL);
}

static void esp_uuid_to_bt_uuid(esp_bt_uuid_t esp, ble_uuid_t bt)
{
    /* Bluetooth SIG Base UUID */
    static uint8_t base_uuid[16] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00, 0x00,
        0x80, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

    if (esp.len == ESP_UUID_LEN_128)
        memcpy(bt, &esp.uuid, esp.len);
    else
    {
        memcpy(bt, base_uuid, sizeof(base_uuid));
        memcpy(&bt[12], &esp.uuid, esp.len);
    }
}

static void ble_update_cache(ble_device_t *dev)
{
    esp_gattc_db_elem_t *db;
    ble_service_t *service = NULL;
    ble_characteristic_t *characteristic = NULL;
    ble_uuid_t service_uuid, characteristic_uuid;
    uint16_t count, i;

    if (!dev)
        return;

    /* Get GATT DB Size */
    if (esp_ble_gattc_get_attr_count(g_gattc_if, dev->conn_id, ESP_GATT_DB_ALL,
        0, UINT16_MAX, INVALID_HANDLE, &count))
    {
        return;
    }

    /* Get GATT DB */
    db = malloc(sizeof(*db) * count);
    if (esp_ble_gattc_get_db(g_gattc_if, dev->conn_id, 0, UINT16_MAX, db,
        &count))
    {
        free(db);
        return;
    }

    /* Find all characteristics and cache them */
    for (i = 0; i < count; i++)
    {
        if (db[i].type == ESP_GATT_DB_PRIMARY_SERVICE)
        {
            esp_uuid_to_bt_uuid(db[i].uuid, service_uuid);
            service = ble_device_service_add(dev, service_uuid);
        }
        else if (db[i].type == ESP_GATT_DB_CHARACTERISTIC)
        {
            esp_uuid_to_bt_uuid(db[i].uuid, characteristic_uuid);

            uint8_t index = 0;

            for (ble_characteristic_t *cur = service->characteristics;
                cur != NULL; cur = cur->next)
            {
                if (ble_uuid_equal(cur->uuid, characteristic_uuid))
                    index++;
            }

            characteristic = ble_device_characteristic_add(service,
                characteristic_uuid, index, db[i].attribute_handle,
                db[i].properties);
        }
        else if (db[i].type == ESP_GATT_DB_DESCRIPTOR &&
            db[i].uuid.len == ESP_UUID_LEN_16 &&
            db[i].uuid.uuid.uuid16 == ESP_GATT_UUID_CHAR_CLIENT_CONFIG)
        {
            characteristic->client_config_handle = db[i].attribute_handle;
        }
    }
    free(db);
}

int ble_foreach_characteristic(mac_addr_t mac,
    ble_on_device_characteristic_found_cb_t cb)
{
    ble_device_t *dev;
    ble_service_t *service;
    ble_characteristic_t *characteristic;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(dev = ble_device_find_by_mac(devices_list, mac)))
    {
        xSemaphoreGiveRecursive(devices_list_semaphore);
        return -1;
    }

    /* If services list is empty, try to update it */
    if (!dev->services)
        ble_update_cache(dev);

    for (service = dev->services; service; service = service->next)
    {
        for (characteristic = service->characteristics; characteristic;
            characteristic = characteristic->next)
        {
            cb(mac, service->uuid, characteristic->uuid,
                characteristic->index, characteristic->properties);
        }
    }

    xSemaphoreGiveRecursive(devices_list_semaphore);
    return 0;
}

int ble_characteristic_read(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index)
{
    ble_device_t *device;
    ble_service_t *service;
    ble_characteristic_t *characteristic;
    int ret = -1;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(device = ble_device_find_by_mac(devices_list, mac)))
        goto Exit;

    if (!(service = ble_device_service_find(device, service_uuid)))
        goto Exit;

    if (!(characteristic = ble_device_characteristic_find_by_uuid(service,
        characteristic_uuid, index)))
    {
        goto Exit;
    }

    if (!(characteristic->properties & CHAR_PROP_READ))
        goto Exit;

    ble_operation_enqueue(&operation_queue, BLE_OPERATION_TYPE_READ, device,
        characteristic, 0, NULL);

    ret = 0;
Exit:
    xSemaphoreGiveRecursive(devices_list_semaphore);
    return ret;
}

int ble_characteristic_write(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, const uint8_t *value,
    size_t value_len)
{
    ble_device_t *device;
    ble_service_t *service;
    ble_characteristic_t *characteristic;
    int ret = -1;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(device = ble_device_find_by_mac(devices_list, mac)))
        goto Exit;

    if (!(service = ble_device_service_find(device, service_uuid)))
        goto Exit;

    if (!(characteristic = ble_device_characteristic_find_by_uuid(service,
        characteristic_uuid, index)))
    {
        goto Exit;
    }

    if (!(characteristic->properties & (CHAR_PROP_WRITE | CHAR_PROP_WRITE_NR)))
        goto Exit;

    ble_operation_enqueue(&operation_queue,
        characteristic->properties & CHAR_PROP_WRITE ?
        BLE_OPERATION_TYPE_WRITE : BLE_OPERATION_TYPE_WRITE_NR, device,
        characteristic, value_len, value);

    ret = 0;
Exit:
    xSemaphoreGiveRecursive(devices_list_semaphore);
    return ret;
}

/* Must be called with devices_list_semaphore held */
static ble_characteristic_t *ble_characteristic_find(mac_addr_t mac,
    ble_uuid_t service_uuid, ble_uuid_t characteristic_uuid, uint8_t index,
    ble_device_t **device)
{
    ble_service_t *service;

    if (!(*device = ble_device_find_by_mac(devices_list, mac)))
        return NULL;

    if (!(service = ble_device_service_find(*device, service_uuid)))
        return NULL;

    return ble_device_characteristic_find_by_uuid(service, characteristic_uuid,
        index);
}

int ble_characteristic_notify_register(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index)
{
    uint16_t enable = htole16(0x1);
    ble_device_t *device;
    ble_characteristic_t *characteristic;
    uint16_t handle;
    int ret = -1;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(characteristic = ble_characteristic_find(mac, service_uuid,
        characteristic_uuid, index, &device)))
    {
        goto Exit;
    }

    if (!(characteristic->properties & (CHAR_PROP_NOTIFY | CHAR_PROP_INDICATE)))
        goto Exit;

    if (characteristic->client_config_handle == 0)
        goto Exit;

    if (characteristic->properties & CHAR_PROP_INDICATE)
        enable = htole16(0x2);
    handle = characteristic->handle;

    /* Don't call the BLE stack with the lock held (see ble_operation_args_t) */
    xSemaphoreGiveRecursive(devices_list_semaphore);
    if (esp_ble_gattc_register_for_notify(g_gattc_if, mac, handle))
    {
        ESP_LOGE(TAG, "Failed registring for notification for char " UUID_FMT,
            UUID_PARAM(characteristic_uuid));
        return -1;
    }
    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    /* The device may have disconnected in the meantime */
    if (!(characteristic = ble_characteristic_find(mac, service_uuid,
        characteristic_uuid, index, &device)))
    {
        goto Exit;
    }

    ble_operation_enqueue(&operation_queue, BLE_OPERATION_TYPE_WRITE_CHAR,
        device, characteristic, sizeof(enable), (uint8_t *)&enable);

    ret = 0;
Exit:
    xSemaphoreGiveRecursive(devices_list_semaphore);
    return ret;
}

int ble_characteristic_notify_unregister(mac_addr_t mac,
    ble_uuid_t service_uuid, ble_uuid_t characteristic_uuid, uint8_t index)
{
    ble_device_t *device;
    ble_characteristic_t *characteristic;
    uint16_t handle;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(characteristic = ble_characteristic_find(mac, service_uuid,
        characteristic_uuid, index, &device)))
    {
        xSemaphoreGiveRecursive(devices_list_semaphore);
        return -1;
    }
    handle = characteristic->handle;

    xSemaphoreGiveRecursive(devices_list_semaphore);

    return esp_ble_gattc_unregister_for_notify(g_gattc_if, mac, handle);
}

/* Management */
ble_dev_t *ble_devices_list_get(size_t *number_of_devices)
{
    ble_device_t *iter;
    ble_dev_t *devices;
    size_t i, count = 0;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    for (iter = devices_list; iter; iter = iter->next)
        count++;

    devices = malloc(sizeof(*devices) * count);
    for (iter = devices_list, i = 0; iter; iter = iter->next, i++)
    {
        ble_service_t *service;
        ble_characteristic_t *characteristic;

        strlcpy(devices[i].name, iter->name ? : "", sizeof(devices[i].name));
        memcpy(devices[i].mac, iter->mac, sizeof(mac_addr_t));
        devices[i].connected = iter->conn_id != 0xffff;
        devices[i].rssi = iter->rssi;
        devices[i].broadcaster = iter->broadcaster;
        devices[i].last_seen = iter->last_seen;
        devices[i].characteristics = 0;
        for (service = iter->services; service; service = service->next)
        {
            for (characteristic = service->characteristics; characteristic;
                characteristic = characteristic->next)
            {
                devices[i].characteristics++;
            }
        }
    }

    xSemaphoreGiveRecursive(devices_list_semaphore);

    *number_of_devices = count;
    return devices;
}

void ble_devices_list_free(ble_dev_t *devices)
{
    free(devices);
}

int ble_foreach_characteristic_info(mac_addr_t mac,
    ble_on_characteristic_info_cb_t cb, void *ctx)
{
    ble_device_t *dev;
    ble_service_t *service;
    ble_characteristic_t *characteristic;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if (!(dev = ble_device_find_by_mac(devices_list, mac)))
    {
        xSemaphoreGiveRecursive(devices_list_semaphore);
        return -1;
    }

    for (service = dev->services; service; service = service->next)
    {
        for (characteristic = service->characteristics; characteristic;
            characteristic = characteristic->next)
        {
            cb(ctx, service->uuid, characteristic->uuid, characteristic->index,
                characteristic->properties, characteristic->value,
                characteristic->value_time);
        }
    }

    xSemaphoreGiveRecursive(devices_list_semaphore);
    return 0;
}

int ble_characteristic_value_cache(mac_addr_t mac, ble_uuid_t service_uuid,
    ble_uuid_t characteristic_uuid, uint8_t index, const char *value)
{
    /* Values are only shown in the web UI, don't waste memory on long ones */
    const size_t max_len = 64;
    ble_device_t *dev;
    ble_service_t *service;
    ble_characteristic_t *characteristic;
    int ret = -1;

    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

    if ((dev = ble_device_find_by_mac(devices_list, mac)) &&
        (service = ble_device_service_find(dev, service_uuid)) &&
        (characteristic = ble_device_characteristic_find_by_uuid(service,
        characteristic_uuid, index)))
    {
        free(characteristic->value);
        characteristic->value = strndup(value, max_len);
        characteristic->value_time = esp_timer_get_time() / 1000000;
        ret = 0;
    }

    xSemaphoreGiveRecursive(devices_list_semaphore);
    return ret;
}

static char *ble_device_name_get(uint8_t *adv_data)
{
    static char name[32];
    uint8_t len;
    uint8_t *data;

    if (!(data = esp_ble_resolve_adv_data(adv_data, ESP_BLE_AD_TYPE_NAME_CMPL,
        &len)))
    {
        if (!(data = esp_ble_resolve_adv_data(adv_data,
            ESP_BLE_AD_TYPE_NAME_SHORT, &len)))
        {
            return NULL;
        }
    }

    strncpy(name, (char *)data, len);
    name[len] = '\0';
    return name;
}

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    ESP_LOGD(TAG, "Received GAP event %d (%s)", event, gap_event_to_str(event));

    switch (event)
    {
    case ESP_GAP_BLE_SET_LOCAL_PRIVACY_COMPLETE_EVT:
        if (param->local_privacy_cmpl.status != ESP_BT_STATUS_SUCCESS)
        {
            ESP_LOGE(TAG, "Configuring local privacy failed, status: 0x%x",
                param->local_privacy_cmpl.status);
            break;
        }
        ESP_ERROR_CHECK(esp_ble_gap_set_scan_params(&ble_scan_params));
        break;
    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status != ESP_BT_STATUS_SUCCESS)
        {
            ESP_LOGE(TAG, "Scanning starting failed, status: 0x%x",
                param->scan_start_cmpl.status);
        }
        break;
    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        if (param->scan_stop_cmpl.status != ESP_BT_STATUS_SUCCESS)
        {
            ESP_LOGE(TAG, "Scanning stopping failed, status: 0x%x",
                param->scan_stop_cmpl.status);
        }
        break;
    case ESP_GAP_BLE_SCAN_RESULT_EVT:
    {
        ble_device_t *device;
        char *name;

        /* If scan was stopped before this device was found, ignore it */
        if (!scan_requested)
            break;

        if (param->scan_rst.search_evt != ESP_GAP_SEARCH_INQ_RES_EVT)
            break;

        /* Check if this device is a broadcaster. The buffer holds the
         * advertisement followed by the scan response, the parsers look at
         * both, so whoever copies it must copy both */
        size_t adv_len = param->scan_rst.adv_data_len +
            param->scan_rst.scan_rsp_len;
        broadcaster_ops_t *broadcaster_ops = broadcaster_ops_get(
            param->scan_rst.ble_adv, adv_len);
        if (broadcaster_ops && on_broadcaster_discovered_cb)
        {
            on_broadcaster_discovered_cb(param->scan_rst.bda,
                param->scan_rst.ble_adv, adv_len, param->scan_rst.rssi,
                broadcaster_ops);
        }

        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

        name = ble_device_name_get(param->scan_rst.ble_adv);
        device = ble_device_find_by_mac(devices_list, param->scan_rst.bda);

        /* Device already discovered */
        if (device)
        {
            /* Update name, if none was available */
            if (!device->name && name)
                ble_device_update_name(device, name);
            device->rssi = param->scan_rst.rssi;
            device->last_seen = esp_timer_get_time() / 1000000;

            xSemaphoreGiveRecursive(devices_list_semaphore);
            break;
        }

        /* Cache device information */
        name = ble_device_name_get(param->scan_rst.ble_adv);
        device = ble_device_add(&devices_list, name, param->scan_rst.bda,
            param->scan_rst.ble_addr_type, 0xffff);
        device->rssi = param->scan_rst.rssi;
        device->last_seen = esp_timer_get_time() / 1000000;
        device->broadcaster = broadcaster_ops ? broadcaster_ops->name : NULL;

        xSemaphoreGiveRecursive(devices_list_semaphore);

        /* Notify app only on newly connected devices */
        if(on_device_discovered_cb)
            on_device_discovered_cb(param->scan_rst.bda, param->scan_rst.rssi);

        break;
    }
    case ESP_GAP_BLE_SEC_REQ_EVT:
        esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
        break;
    case ESP_GAP_BLE_PASSKEY_REQ_EVT:
        esp_ble_passkey_reply(param->ble_security.ble_req.bd_addr, true,
            on_passkey_requested_cb ?
            on_passkey_requested_cb(param->ble_security.ble_req.bd_addr) : 0);
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
    {
        ble_device_t *device;

        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

        if ((device = ble_device_find_by_mac(devices_list,
            param->ble_security.auth_cmpl.bd_addr)))
        {
            device->is_authenticating = 0;
        }

        xSemaphoreGiveRecursive(devices_list_semaphore);

        if (!param->ble_security.auth_cmpl.success)
        {
            ESP_LOGE(TAG, "Authentication failed, status: 0x%x",
                param->ble_security.auth_cmpl.fail_reason);
        }
        break;
    }
    default:
        ESP_LOGD(TAG, "GAP event %d wasn't handled", event);
        break;
    }
}

static void esp_gattc_cb(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
    esp_ble_gattc_cb_param_t *param)
{
    uint8_t need_dequeue = 0;

    ESP_LOGD(TAG, "Received GATTC event %d (%s), gattc_if %d", event,
        gattc_event_to_str(event), gattc_if);

    switch (event)
    {
    case ESP_GATTC_REG_EVT:
        /* Save the interface for later */
        g_gattc_if = gattc_if;
        break;
    case ESP_GATTC_OPEN_EVT:
    {
        ble_device_t *device;

        need_dequeue = 1;

        /* Resume scanning, if requested */
        if (scan_requested)
            esp_ble_gap_start_scanning(-1);

        if (param->open.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG, "Open failed, status = 0x%x", param->open.status);
            /* Remove device from cache */
            xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);
            ble_device_remove_by_mac(&devices_list, param->open.remote_bda);
            xSemaphoreGiveRecursive(devices_list_semaphore);
            break;
        }

        /* Save device connection ID */
        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);
        device = ble_device_find_by_mac(devices_list, param->open.remote_bda);
        device->conn_id = param->open.conn_id;
        xSemaphoreGiveRecursive(devices_list_semaphore);

        /* Configure MTU */
        ESP_ERROR_CHECK(esp_ble_gattc_send_mtu_req(gattc_if,
            param->open.conn_id));

        break;
    }
    case ESP_GATTC_CLOSE_EVT:
        ESP_LOGI(TAG, "Connection closed, reason = 0x%x", param->close.reason);
        /* Notify app that the device is disconnected */
        if (on_device_disconnected_cb)
            on_device_disconnected_cb(param->close.remote_bda);

        /* Remove queued requests for this device and the device itself from
         * the cache. Queued operations point at the device */
        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);
        ble_operation_remove_by_mac(&operation_queue, param->close.remote_bda);
        ble_device_remove_by_mac(&devices_list, param->close.remote_bda);
        xSemaphoreGiveRecursive(devices_list_semaphore);
        break;
    case ESP_GATTC_CFG_MTU_EVT:
        if (param->cfg_mtu.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG, "Configuring MTU failed, status = 0x%x",
            param->cfg_mtu.status);
        }

        /* Notify app that the device is connected */
        if (on_device_connected_cb)
        {
            ble_device_t *dev;

            xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

            if ((dev = ble_device_find_by_conn_id(devices_list,
                param->cfg_mtu.conn_id)))
            {
                on_device_connected_cb(dev->mac);
            }

            xSemaphoreGiveRecursive(devices_list_semaphore);
        }

        break;
    case ESP_GATTC_SEARCH_CMPL_EVT:
        if (param->search_cmpl.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG, "Searching services failed, status = 0x%x",
                param->search_cmpl.status);
            break;
        }

        /* Notify app that the services were discovered */
        if (on_device_services_discovered_cb)
        {
            ble_device_t *dev;

            xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

            if ((dev = ble_device_find_by_conn_id(devices_list,
                param->search_cmpl.conn_id)))
            {
                on_device_services_discovered_cb(dev->mac);
            }

            xSemaphoreGiveRecursive(devices_list_semaphore);
        }

        break;
    case ESP_GATTC_READ_CHAR_EVT:
    {
        ble_device_t *device;
        ble_service_t *service;
        ble_characteristic_t *characteristic;

        need_dequeue = 1;

        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

        if (!(device = ble_device_find_by_conn_id(devices_list,
            param->read.conn_id)))
        {
            xSemaphoreGiveRecursive(devices_list_semaphore);
            break;
        }

        if (param->read.status != ESP_GATT_OK)
        {
            /* Check if authentication/encryption is needed */
            if (param->read.status == ESP_GATT_INSUF_AUTHENTICATION ||
                param->read.status == ESP_GATT_INSUF_ENCRYPTION)
            {
                if (!device->is_authenticating)
                {
                    device->is_authenticating = 1;
                    esp_ble_set_encryption(device->mac,
                        ESP_BLE_SEC_ENCRYPT_MITM);
                }
                /* Try again */
                esp_ble_gattc_read_char(g_gattc_if, param->read.conn_id,
                        param->read.handle, ESP_GATT_AUTH_REQ_NONE);
                need_dequeue = 0;
            }
            else
            {
                ESP_LOGE(TAG, "Failed reading characteristic, status = 0x%x",
                        param->read.status);
            }
        }
        else if (!ble_device_info_get_by_conn_id_handle(devices_list,
            param->read.conn_id, param->read.handle, &device, &service,
            &characteristic) && on_device_characteristic_value_cb)
        {
            on_device_characteristic_value_cb(device->mac, service->uuid,
                characteristic->uuid, characteristic->index,
                param->read.value, param->read.value_len);
        }

        xSemaphoreGiveRecursive(devices_list_semaphore);
        break;
    }
    case ESP_GATTC_WRITE_CHAR_EVT:
        need_dequeue = 1;
        if (param->write.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG, "Failed writing characteristic, status = 0x%x",
                param->write.status);
        }
        break;
    case ESP_GATTC_WRITE_DESCR_EVT:
        if (param->write.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG,
                "Failed writing characteristic descriptor, status = 0x%x",
                param->write.status);
        }
        break;
    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
        if (param->reg_for_notify.status != ESP_GATT_OK)
        {
            ESP_LOGE(TAG, "Failed registering for notification, status = 0x%x",
                param->reg_for_notify.status);
        }
        break;
    case ESP_GATTC_NOTIFY_EVT:
    {
        ble_device_t *device;
        ble_service_t *service;
        ble_characteristic_t *characteristic;

        xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);

        if (!ble_device_info_get_by_conn_id_handle(devices_list,
            param->notify.conn_id, param->notify.handle, &device, &service,
            &characteristic) && on_device_characteristic_value_cb)
        {
            on_device_characteristic_value_cb(device->mac, service->uuid,
                characteristic->uuid, characteristic->index, param->notify.value,
                param->notify.value_len);
        }

        xSemaphoreGiveRecursive(devices_list_semaphore);
        break;
    }
    default:
        ESP_LOGD(TAG, "GATTC event %d wasn't handled", event);
        break;
    }

    if (need_dequeue)
        ble_operation_dequeue(&operation_queue);
}

const char *ble_lock_holder_get_from_isr(void)
{
    TaskHandle_t holder;

    if (!devices_list_semaphore ||
        !(holder = xSemaphoreGetMutexHolderFromISR(devices_list_semaphore)))
    {
        return NULL;
    }

    return pcTaskGetName(holder);
}

static void ble_purge_device_list_timer_cb(TimerHandle_t xTimer)
{
    ESP_LOGD(TAG, "Purging stale non-connected devices");
    xSemaphoreTakeRecursive(devices_list_semaphore, portMAX_DELAY);
    ble_device_remove_stale(&devices_list, esp_timer_get_time() / 1000000,
        CONFIG_BLE2MQTT_DEVICE_PURGE_AGE);
    xSemaphoreGiveRecursive(devices_list_semaphore);
}

int ble_initialize(void)
{
    ESP_LOGD(TAG, "Initializing BLE client");

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    esp_bluedroid_config_t bluedroid_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bluedroid_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());
    ESP_ERROR_CHECK(esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_DEFAULT,
        ESP_PWR_LVL_P9));
    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_cb));
    ESP_ERROR_CHECK(esp_ble_gap_config_local_privacy(true));
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(esp_gattc_cb));
    ESP_ERROR_CHECK(esp_ble_gattc_app_register(0));
    ESP_ERROR_CHECK(esp_ble_gatt_set_local_mtu(200));
    /* Set security IO capability to KeyboardOnly */
    esp_ble_io_cap_t iocap = ESP_IO_CAP_IN;
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap,
        sizeof(iocap));

    if (!(purge_device_list_timer = xTimerCreate("purge_device_list_timer",
        pdMS_TO_TICKS(CONFIG_BLE2MQTT_DEVICE_PURGE_INTERVAL * 1000), pdTRUE,
        NULL, ble_purge_device_list_timer_cb)))
    {
        return -1;
    }

    if (!(devices_list_semaphore = xSemaphoreCreateRecursiveMutex()))
        return -1;

    xTimerStart(purge_device_list_timer, 0);

    return 0;
}
