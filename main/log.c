#include "log.h"
#include "resolve.h"
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Constants */
static const char *TAG = "Log";
#define LOG_RING_SIZE 3072
#define LOG_RING_MAGIC 0x4c4f4752 /* "LOGR" */
#define LOG_MAX_LINE 512

/* Log lines are always kept in a ring buffer so that:
 * - Lines logged while the network is down are sent once it's back up
 * - The last lines before an unexpected reset (panic, watchdog, ...) can be
 *   reported after rebooting
 * The rings live in RTC slow memory which survives software and watchdog
 * resets (but not power loss). One ring is written to in the current boot, the
 * other holds the previous boot's log */
typedef struct {
    uint32_t magic;
    uint32_t head; /* Total number of bytes written, wraps around */
    char buf[LOG_RING_SIZE];
} log_ring_t;

static RTC_NOINIT_ATTR log_ring_t rings[2];
static RTC_NOINIT_ATTR uint32_t rings_magic;
static RTC_NOINIT_ATTR uint32_t rings_current;

/* Internal state */
static vprintf_like_t orig_esp_log = NULL;
static SemaphoreHandle_t lock = NULL;
static log_ring_t *ring = NULL, *prev_ring = NULL;
static uint32_t sent_head = 0; /* Bytes of the current ring sent remotely */
static int prev_ring_sent = 0;
static int sock = -1;
static volatile uint32_t lock_timeouts = 0;
static struct sockaddr_in dst;

#define MIN(a, b) ((a) < (b) ? (a) : (b))

/* Oldest position still available in a ring */
static uint32_t ring_tail(log_ring_t *r)
{
    return r->head > LOG_RING_SIZE ? r->head - LOG_RING_SIZE : 0;
}

/* Oldest position of a complete line, skips a line partially overwritten */
static uint32_t ring_tail_line(log_ring_t *r)
{
    uint32_t pos = ring_tail(r);

    if (!pos)
        return pos;

    while (pos != r->head && r->buf[pos++ % LOG_RING_SIZE] != '\n');

    return pos;
}

static void ring_write(log_ring_t *r, const char *s, size_t len)
{
    static int in_escape = 0;

    for (; len; s++, len--)
    {
        /* Skip ANSI color sequences, they just waste space */
        if (*s == '\x1b')
        {
            in_escape = 1;
            continue;
        }
        if (in_escape)
        {
            if ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z'))
                in_escape = 0;
            continue;
        }
        r->buf[r->head++ % LOG_RING_SIZE] = *s;
    }
}

/* Early (ROM) prints bypass the logging library, most notably the task
 * watchdog's report of which tasks are stuck and what each CPU is running.
 * Capture them too, they're printed from an ISR so there's no locking */
static void IRAM_ATTR ring_putc(char c)
{
    static int in_escape = 0;
    log_ring_t *r = ring;

    if (!r)
        return;
    if (c == '\x1b')
    {
        in_escape = 1;
        return;
    }
    if (in_escape)
    {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))
            in_escape = 0;
        return;
    }
    r->buf[r->head++ % LOG_RING_SIZE] = c;
}

/* Copy the ring's content between the from and to (absolute) positions to a
 * linear buffer. Returns the number of bytes copied */
static size_t ring_read(log_ring_t *r, uint32_t from, uint32_t to, char *out,
    size_t out_len)
{
    size_t n = 0;

    /* Older data was already overwritten */
    if (to - from > LOG_RING_SIZE)
        from = to - LOG_RING_SIZE;

    for (; from != to && n < out_len; from++)
        out[n++] = r->buf[from % LOG_RING_SIZE];

    return n;
}

/* Only retry when replaying: a live log line may come from any task (e.g. the
 * BLE stack) and we don't want to slow it down while the network is stalled */
static int send_buf(const char *buf, size_t len, int retries)
{
    int ret;

    while ((ret = sendto(sock, buf, len, 0, (struct sockaddr *)&dst,
        sizeof(dst))) < 0 && (errno == ENOMEM || errno == EAGAIN) &&
        retries--)
    {
        /* Bursts (replays) may exhaust the network buffers, let them drain */
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    return ret;
}

/* Send part of a ring line by line, each line with the given prefix. Called
 * with the lock held */
static void ring_send(log_ring_t *r, uint32_t from, uint32_t to,
    const char *prefix)
{
    static char line[LOG_MAX_LINE];
    size_t prefix_len = strlen(prefix), n = prefix_len;
    char c;

    memcpy(line, prefix, prefix_len);
    for (; from != to; from++)
    {
        c = r->buf[from % LOG_RING_SIZE];
        line[n++] = c;
        if (c == '\n' || n == sizeof(line))
        {
            send_buf(line, n, 3);
            n = prefix_len;
        }
    }
    if (n > prefix_len)
        send_buf(line, n, 3);
}

static int log_vprintf(const char *fmt, va_list l)
{
    static char buf[2048];
    va_list l2;
    int ret;

    /* The lock can't be taken while the scheduler isn't running */
    if (lock && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING &&
        xSemaphoreTake(lock, pdMS_TO_TICKS(100)) == pdTRUE)
    {
        va_copy(l2, l);
        ret = vsnprintf(buf, sizeof(buf), fmt, l2);
        va_end(l2);

        if (ret > 0)
        {
            ret = MIN(ret, sizeof(buf) - 1);
            ring_write(ring, buf, ret);

            /* Send remote log */
            if (sock >= 0)
            {
                if (send_buf(buf, ret, 0) < 0)
                    printf("Failed sending remote log: %d\n", errno);
                sent_head = ring->head;
            }
        }

        xSemaphoreGive(lock);
    }
    else if (lock && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING)
        lock_timeouts++;

    /* Also use existing logging mechanism */
    return orig_esp_log ? orig_esp_log(fmt, l) : 0;
}

int log_start(const char *host, uint16_t port)
{
    if (!host || !port)
        return -1;

    /* Already started (e.g. connected twice without disconnecting) */
    if (sock >= 0)
        return 0;

    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    if (!inet_pton(AF_INET, resolve_host(host), &dst.sin_addr))
    {
        ESP_LOGE(TAG, "Failed parsing IP address");
        return -1;
    }

    int s;
    if ((s = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
    {
        ESP_LOGE(TAG, "Failed creating socket: %d (%m)", errno);
        return -1;
    }

    if (fcntl(s, F_SETFL, O_NONBLOCK))
    {
        ESP_LOGE(TAG, "Failed setting socket as non-blocking");
        goto Error;
    }

    if (IN_MULTICAST(ntohl(dst.sin_addr.s_addr)))
    {
        uint8_t ttl = 2;
        if (setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl,
            sizeof(uint8_t)))
        {
            ESP_LOGE(TAG, "Failed setting multicast TTL");
            goto Error;
        }
    }

    ESP_LOGI(TAG, "Enabling remote logging");

    xSemaphoreTake(lock, portMAX_DELAY);
    sock = s;
    /* The previous boot's last lines, once per boot */
    if (prev_ring && !prev_ring_sent)
    {
        ring_send(prev_ring, ring_tail_line(prev_ring), prev_ring->head,
            "[prev boot] ");
        prev_ring_sent = 1;
    }
    /* Whatever was logged while we couldn't send it */
    if (sent_head != ring->head)
    {
        if (sent_head < ring_tail(ring))
        {
            char note[64];
            int n = snprintf(note, sizeof(note),
                "[replay] %" PRIu32 " bytes of log were lost\n",
                ring_tail(ring) - sent_head);
            send_buf(note, n, 3);
            sent_head = ring_tail(ring);
        }
        ring_send(ring, sent_head, ring->head, "[replay] ");
        sent_head = ring->head;
    }
    xSemaphoreGive(lock);

    return 0;

Error:
    close(s);
    return -1;
}

int log_stop(void)
{
    if (sock < 0)
        return -1;

    xSemaphoreTake(lock, portMAX_DELAY);
    close(sock);
    sock = -1;
    xSemaphoreGive(lock);

    ESP_LOGI(TAG, "Disabled remote logging");

    return 0;
}

uint32_t log_lock_timeouts_get(void)
{
    return lock_timeouts;
}

char *log_previous_boot_get(size_t *len)
{
    char *out;

    if (!prev_ring || !(out = malloc(LOG_RING_SIZE + 1)))
        return NULL;

    *len = ring_read(prev_ring, ring_tail_line(prev_ring), prev_ring->head,
        out, LOG_RING_SIZE);
    out[*len] = '\0';

    return out;
}

int log_initialize(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    uint32_t prev;

    if (!(lock = xSemaphoreCreateMutex()))
        return -1;

    /* RTC memory content is random after power-on */
    if (reason != ESP_RST_POWERON && reason != ESP_RST_BROWNOUT &&
        rings_magic == LOG_RING_MAGIC && rings_current < 2 &&
        rings[rings_current].magic == LOG_RING_MAGIC)
    {
        prev = rings_current;
        prev_ring = &rings[prev];
        rings_current = !prev;
    }
    else
        rings_current = 0;

    ring = &rings[rings_current];
    ring->magic = LOG_RING_MAGIC;
    ring->head = 0;
    rings[!rings_current].magic = prev_ring ? LOG_RING_MAGIC : 0;
    rings_magic = LOG_RING_MAGIC;
    sent_head = 0;

    /* Capture everything from now on, remote logging is enabled later */
    orig_esp_log = esp_log_set_vprintf(log_vprintf);
    esp_rom_install_channel_putc(2, ring_putc);

    ESP_LOGI(TAG, "Initializing remote logging%s",
        prev_ring ? ", previous boot's log is available" : "");

    return 0;
}
