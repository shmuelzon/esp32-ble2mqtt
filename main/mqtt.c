#include "mqtt.h"
#include "resolve.h"
#include <esp_err.h>
#include <esp_log.h>
#include <mqtt_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>

/* Constants */
static const char *TAG = "MQTT";
/* Publications queued while disconnected are kept in RAM, don't let a long
 * outage eat all of the (scarce) memory */
#define MAX_QUEUED_PUBLICATIONS 32
/* Detect a dead broker connection (e.g. half-open TCP after a WiFi stall)
 * within ~45 seconds instead of the default ~3 minutes */
#define KEEPALIVE_SEC 30

/* Types */
typedef struct mqtt_subscription_t {
    struct mqtt_subscription_t *next;
    char *topic;
    mqtt_on_message_received_cb_t cb;
    void *ctx;
    mqtt_free_ctx_cb_t free_cb;
} mqtt_subscription_t;

typedef struct mqtt_publications_t {
    struct mqtt_publications_t *next;
    char *topic;
    uint8_t *payload;
    size_t len;
    int qos;
    uint8_t retained;
} mqtt_publications_t;

/* Internal state */
static esp_mqtt_client_handle_t mqtt_handle = NULL;
static mqtt_subscription_t *subscription_list = NULL;
static mqtt_publications_t *publications_list = NULL;
static uint8_t is_connected = 0;
static size_t num_queued_publications = 0;
static uint32_t dropped_publications = 0;
/* The subscription and publication lists are accessed both from the MQTT task
 * (incoming messages, (dis)connection events) and from the application's task.
 * Never call esp_mqtt_client_*() while holding this lock: the MQTT task holds
 * the client's own lock while it calls us, so that would be an ABBA deadlock */
static SemaphoreHandle_t lists_lock = NULL;

#define LISTS_LOCK() xSemaphoreTakeRecursive(lists_lock, portMAX_DELAY)
#define LISTS_UNLOCK() xSemaphoreGiveRecursive(lists_lock)

/* Callback functions */
static mqtt_on_connected_cb_t on_connected_cb = NULL;
static mqtt_on_disconnected_cb_t on_disconnected_cb = NULL;

void mqtt_set_on_connected_cb(mqtt_on_connected_cb_t cb)
{
    on_connected_cb = cb;
}

void mqtt_set_on_disconnected_cb(mqtt_on_disconnected_cb_t cb)
{
    on_disconnected_cb = cb;
}

static mqtt_subscription_t *mqtt_subscription_add(mqtt_subscription_t **list,
    const char *topic, mqtt_on_message_received_cb_t cb, void *ctx,
    mqtt_free_ctx_cb_t free_cb)
{
    mqtt_subscription_t *sub, **cur;

    sub = malloc(sizeof(*sub));
    sub->next = NULL;
    sub->topic = strdup(topic);
    sub->cb = cb;
    sub->ctx = ctx;
    sub->free_cb = free_cb;

    for (cur = list; *cur; cur = &(*cur)->next);
    *cur = sub;

    return sub;
}

static void mqtt_subscription_free(mqtt_subscription_t *mqtt_subscription)
{
    if (mqtt_subscription->ctx && mqtt_subscription->free_cb)
        mqtt_subscription->free_cb(mqtt_subscription->ctx);
    free(mqtt_subscription->topic);
    free(mqtt_subscription);
}

static void mqtt_subscriptions_free(mqtt_subscription_t **list)
{
    mqtt_subscription_t *cur, **head = list;

    while (*list)
    {
        cur = *list;
        *list = cur->next;
        mqtt_subscription_free(cur);
    }
    *head = NULL;
}

static void mqtt_subscription_remove(mqtt_subscription_t **list,
    const char *topic)
{
    mqtt_subscription_t **cur, *tmp;

    for (cur = list; *cur; cur = &(*cur)->next)
    {
        if (!strcmp((*cur)->topic, topic))
            break;
    }

    if (!*cur)
        return;

    tmp = *cur;
    *cur = (*cur)->next;
    mqtt_subscription_free(tmp);
}

static void mqtt_publication_free(mqtt_publications_t *mqtt_publication);

static mqtt_publications_t *mqtt_publication_add(mqtt_publications_t **list,
    const char *topic, uint8_t *payload, size_t len, int qos, uint8_t retained)
{
    mqtt_publications_t *pub, **cur;

    /* Drop the oldest publication (at the tail) if the queue is full */
    if (num_queued_publications >= MAX_QUEUED_PUBLICATIONS)
    {
        for (cur = list; *cur && (*cur)->next; cur = &(*cur)->next);
        if (*cur)
        {
            ESP_LOGW(TAG, "Publication queue full, dropping %s",
                (*cur)->topic);
            mqtt_publication_free(*cur);
            *cur = NULL;
            num_queued_publications--;
            dropped_publications++;
        }
    }

    if (!(pub = malloc(sizeof(*pub))))
        return NULL;
    pub->topic = strdup(topic);
    pub->payload = malloc(len ? len : 1);
    if (!pub->topic || !pub->payload)
    {
        free(pub->topic);
        free(pub->payload);
        free(pub);
        dropped_publications++;
        return NULL;
    }
    memcpy(pub->payload, payload, len);
    pub->len = len;
    pub->qos = qos;
    pub->retained = retained;

    pub->next = *list;
    *list = pub;
    num_queued_publications++;

    return pub;
}

static void mqtt_publication_free(mqtt_publications_t *mqtt_publication)
{
    free(mqtt_publication->topic);
    free(mqtt_publication->payload);
    free(mqtt_publication);
}

static void mqtt_publications_free(mqtt_publications_t **list)
{
    mqtt_publications_t *cur, **head = list;

    while (*list)
    {
        cur = *list;
        *list = cur->next;
        mqtt_publication_free(cur);
    }
    *head = NULL;
}

/* Publish (oldest first, so retained topics end up with the latest value) and
 * free a detached list of queued publications. The queue is newest-first */
static void mqtt_publications_publish(mqtt_publications_t *list)
{
    mqtt_publications_t *reversed = NULL, *next;

    for (; list; list = next)
    {
        next = list->next;
        list->next = reversed;
        reversed = list;
    }

    for (list = reversed; list; list = list->next)
    {
        ESP_LOGI(TAG, "Publishing from queue: %s = %.*s", list->topic,
            list->len, list->payload);
        /* With a length of 0 the client uses strlen(), unless it's NULL */
        esp_mqtt_client_publish(mqtt_handle, list->topic,
            list->len ? (char *)list->payload : NULL, list->len, list->qos,
            list->retained);
    }

    mqtt_publications_free(&reversed);
}

int mqtt_subscribe(const char *topic, int qos, mqtt_on_message_received_cb_t cb,
    void *ctx, mqtt_free_ctx_cb_t free_cb)
{
    if (!is_connected)
        return -1;

    ESP_LOGD(TAG, "Subscribing to %s", topic);
    if (esp_mqtt_client_subscribe_single(mqtt_handle, topic, qos) < 0)
    {
        ESP_LOGE(TAG, "Failed subscribing to %s", topic);
        return -1;
    }

    LISTS_LOCK();
    mqtt_subscription_add(&subscription_list, topic, cb, ctx, free_cb);
    LISTS_UNLOCK();
    return 0;
}

int mqtt_unsubscribe_topic_prefix(const char *topic_prefix)
{
    mqtt_subscription_t *tmp, *removed = NULL, **cur = &subscription_list;
    size_t prefix_len = strlen(topic_prefix);

    ESP_LOGD(TAG, "Unsubscribing topics with %s prefix", topic_prefix);

    /* Detach matching subscriptions under the lock, unsubscribe without it */
    LISTS_LOCK();
    while (*cur)
    {
        tmp = *cur;
        if (strncmp(topic_prefix, (*cur)->topic, prefix_len))
        {
            cur = &(*cur)->next;
            continue;
        }
        *cur = (*cur)->next;
        tmp->next = removed;
        removed = tmp;
    }
    LISTS_UNLOCK();

    while (removed)
    {
        tmp = removed;
        removed = removed->next;
        ESP_LOGD(TAG, "Unsubscribing from %s", tmp->topic);
        if (is_connected)
            esp_mqtt_client_unsubscribe(mqtt_handle, tmp->topic);
        mqtt_subscription_free(tmp);
    }

    return 0;
}

int mqtt_unsubscribe(const char *topic)
{
    ESP_LOGD(TAG, "Unsubscribing from %s", topic);
    LISTS_LOCK();
    mqtt_subscription_remove(&subscription_list, topic);
    LISTS_UNLOCK();

    if (!is_connected)
        return 0;

    return esp_mqtt_client_unsubscribe(mqtt_handle, topic);
}

int mqtt_publish(const char *topic, uint8_t *payload, size_t len, int qos,
    uint8_t retained)
{
    uint8_t connected;

    /* If we're currently not connected, queue publication. The check and the
     * queuing are atomic with respect to the connected event flushing it */
    LISTS_LOCK();
    if (!(connected = is_connected))
    {
        ESP_LOGD(TAG, "MQTT is disconnected, adding publication to queue...");
        mqtt_publication_add(&publications_list, topic, payload, len, qos,
            retained);
    }
    LISTS_UNLOCK();

    if (!connected)
        return 0;

    return esp_mqtt_client_publish(mqtt_handle, (char *)topic,
        (char *)payload, len, qos, retained) < 0;
}

static void mqtt_message_cb(const char *topic, size_t topic_len,
    uint8_t *payload, size_t len)
{
    mqtt_subscription_t *cur;

    ESP_LOGD(TAG, "Received: %.*s => %.*s (%d)\n", topic_len, topic, len,
        payload, (int)len);

    /* The callbacks only queue the message (bounded wait) for the app task */
    LISTS_LOCK();
    for (cur = subscription_list; cur; cur = cur->next)
    {
        /* TODO: Correctly match MQTT topics (i.e. support wildcards) */
        if (strncmp(cur->topic, topic, topic_len) ||
            cur->topic[topic_len] != '\0')
        {
            continue;
        }

        cur->cb(cur->topic, payload, len, cur->ctx);
    }
    LISTS_UNLOCK();
}

static void mqtt_event_cb(void *handler_args, esp_event_base_t base,
    int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;
    mqtt_publications_t *queued;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT client connected");
        LISTS_LOCK();
        is_connected = 1;
        queued = publications_list;
        publications_list = NULL;
        num_queued_publications = 0;
        LISTS_UNLOCK();
        mqtt_publications_publish(queued);
        if (on_connected_cb)
            on_connected_cb();
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "MQTT client disconnected");
        LISTS_LOCK();
        is_connected = 0;
        mqtt_subscriptions_free(&subscription_list);
        LISTS_UNLOCK();
        if (on_disconnected_cb)
            on_disconnected_cb();
        break;
    case MQTT_EVENT_DATA:
        mqtt_message_cb(event->topic, event->topic_len, (uint8_t *)event->data,
            event->data_len);
        break;
    default:
        break;
    }
}

int mqtt_connect(const char *host, uint16_t port, const char *client_id,
    const char *username, const char *password, uint8_t ssl,
    const char *server_cert, const char *client_cert, const char *client_key,
    const char *lwt_topic, const char *lwt_msg, uint8_t lwt_qos,
    uint8_t lwt_retain)
{
    esp_mqtt_client_config_t config = {
        .broker = {
            .address = {
                .hostname = resolve_host(host),
                .port = port,
                .transport =
                    ssl ? MQTT_TRANSPORT_OVER_SSL : MQTT_TRANSPORT_OVER_TCP,
            },
            .verification = {
                .certificate = server_cert,
            },
        },
        .credentials = {
            .client_id = client_id,
            .username = username,
            .authentication = {
                .password = password,
                .certificate = client_cert,
                .key = client_key,
            }
        },
        .session = {
            .keepalive = KEEPALIVE_SEC,
            .last_will = {
                .topic = lwt_topic,
                .msg = lwt_msg,
                .qos = lwt_qos,
                .retain = lwt_retain,
            },
        },
    };

    ESP_LOGI(TAG, "Connecting MQTT client");
    if (mqtt_handle)
        esp_mqtt_client_destroy(mqtt_handle);
    if (!(mqtt_handle = esp_mqtt_client_init(&config)))
        return -1;
    esp_mqtt_client_register_event(mqtt_handle, ESP_EVENT_ANY_ID, mqtt_event_cb,
        NULL);
    esp_mqtt_client_start(mqtt_handle);
    return 0;
}

int mqtt_disconnect(void)
{
    ESP_LOGI(TAG, "Disconnecting MQTT client");
    LISTS_LOCK();
    is_connected = 0;
    mqtt_subscriptions_free(&subscription_list);
    LISTS_UNLOCK();
    if (mqtt_handle)
        esp_mqtt_client_destroy(mqtt_handle);
    mqtt_handle = NULL;

    return 0;
}

uint8_t mqtt_is_connected(void)
{
    return is_connected;
}

size_t mqtt_queued_publications_get(void)
{
    return num_queued_publications;
}

uint32_t mqtt_dropped_publications_get(void)
{
    return dropped_publications;
}

int mqtt_initialize(void)
{
    ESP_LOGD(TAG, "Initializing MQTT client");
    if (!(lists_lock = xSemaphoreCreateRecursiveMutex()))
        return -1;

    return 0;
}
