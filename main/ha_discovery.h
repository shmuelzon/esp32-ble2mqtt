#ifndef HA_DISCOVERY_H
#define HA_DISCOVERY_H

#include <stdint.h>

/* Topic Home Assistant publishes its status ("online") to when it starts */
#define HA_STATUS_TOPIC_SUFFIX "/status"

/* Publish (retained) Home Assistant MQTT discovery messages for the bridge's
 * own entities: diagnostics sensors (read from <device_name>/Diagnostics) and a
 * restart button. mac is the device's network MAC address, used for stable
 * unique IDs, ip (may be empty) for the device's configuration URL. WiFi
 * specific sensors are only published if wifi is set */
int ha_discovery_publish(const char *device_name, const uint8_t *mac,
    const char *ip, uint8_t wifi);

#endif
