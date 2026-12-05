#ifndef HTTPD_H
#define HTTPD_H

#include "ota.h"

/* Event callback types */
typedef void (*httpd_on_ota_completed_cb_t)(ota_type_t type, ota_err_t err);
/* Returns a malloc()ed JSON string (or NULL on failure), arg may be NULL */
typedef char *(*httpd_json_cb_t)(const char *arg);

/* Event handlers */
void httpd_set_on_ota_completed_cb(httpd_on_ota_completed_cb_t cb);
/* Content providers */
void httpd_set_status_cb(httpd_json_cb_t cb);
void httpd_set_ble_devices_cb(httpd_json_cb_t cb);
void httpd_set_ble_device_cb(httpd_json_cb_t cb); /* arg: MAC address */

int httpd_initialize(void);

#endif
