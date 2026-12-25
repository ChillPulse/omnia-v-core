/**
 * @file    omnia_ws.c
 * @brief   WebSocket-канал состояния OMNIA: мгновенный пуш вместо HTTP-поллинга.
 */

#include "omnia_ws.h"

#include <errno.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "omnia_web.h"

static const char *TAG = "omnia_ws";

/* Пока есть клиент, состояние уходит не реже раза в секунду, даже если AT32
 * молчит: так UI сам увидит «нет связи», а не замороженную картинку.
 * Чаще, чем раз в 40 мс, один и тот же JSON не отправляем: статус AT32 приходит
 * ~1 Гц, а пачка нажатий не должна превращаться в шквал кадров. */
#define OMNIA_WS_KEEPALIVE_MS    1000U
#define OMNIA_WS_MAX_RATE_MS     40U
/* Входящий кадр: UI шлёт только короткие служебные сообщения. */
#define OMNIA_WS_RX_MAX          256U
#define OMNIA_WS_TX_MAX          2304U   /* тот же JSON состояния, что у GET /api/state
                                         * (radio-идентичность §7.2 + битность/битрейт
                                         * Этап 2.1 — с запасом на рост полей) */

static httpd_handle_t    s_server;
static char              s_ws_session_marker;
static SemaphoreHandle_t s_lock;      /* клиенты */

/* httpd frees sess_ctx with free() unless this callback is supplied. The WS
 * marker has static storage duration and must never be passed to the heap. */
static void noop_free_ctx(void *ctx)
{
    (void)ctx;
}
static int               s_fds[OMNIA_WS_MAX_CLIENTS];
EXT_RAM_BSS_ATTR static char s_state_json[OMNIA_WS_TX_MAX];
static bool              s_dirty;     /* есть непереданное состояние */
static bool              s_queued;    /* задача отправки уже в очереди httpd */
static bool              s_keepalive_run;
static uint32_t          s_last_push_ms;

static void clients_init(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    for (size_t i = 0; i < OMNIA_WS_MAX_CLIENTS; ++i) s_fds[i] = -1;
}

static bool lock(void)
{
    return s_lock && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
}

static void unlock(void)
{
    if (s_lock) xSemaphoreGive(s_lock);
}

bool omnia_ws_has_clients(void)
{
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(5)) != pdTRUE) return false;
    bool any = false;
    for (size_t i = 0; i < OMNIA_WS_MAX_CLIENTS; ++i) {
        if (s_fds[i] >= 0) { any = true; break; }
    }
    unlock();
    return any;
}

/* -1: слота нет, 0: уже был, 1: добавлен. */
static int client_add(int fd)
{
    if (!lock()) return -1;
    int res = -1;
    int free_slot = -1;
    for (size_t i = 0; i < OMNIA_WS_MAX_CLIENTS; ++i) {
        if (s_fds[i] == fd) { res = 0; break; }
        if (free_slot < 0 && s_fds[i] < 0) free_slot = (int)i;
    }
    if (res < 0 && free_slot >= 0) {
        s_fds[free_slot] = fd;
        res = 1;
    }
    unlock();
    return res;
}

static void client_drop(int fd)
{
    if (!lock()) return;
    for (size_t i = 0; i < OMNIA_WS_MAX_CLIENTS; ++i) {
        if (s_fds[i] == fd) s_fds[i] = -1;
    }
    unlock();
}

/* --- Отправка: только из задачи HTTP-сервера ------------------------------- */

static bool ws_send_json(int fd, const char *json)
{
    httpd_ws_frame_t frame = {
        .final      = true,
        .fragmented = false,
        .type       = HTTPD_WS_TYPE_TEXT,
        .payload    = (uint8_t *)json,
        .len        = strlen(json),
    };
    return httpd_ws_send_frame_async(s_server, fd, &frame) == ESP_OK;
}

/* Задача httpd (httpd_queue_work): собрать состояние один раз и разослать всем.
 * omnia_web_build_state() использует неблокирующий снимок радио
 * (omnia_radio_get_web_snapshot + omnia_web_format_radio_json), поэтому
 * WS-кадр статуса не ждёт сетевую задачу радио и не блокирует httpd.
 * Только этот поток трогает WS-сокеты — httpd_ws_send_frame_async() не
 * потокобезопасен, поэтому из UART/at32_bridge его вызывать нельзя. */
static void ws_push_work(void *arg)
{
    (void)arg;

    int     fds[OMNIA_WS_MAX_CLIENTS];
    size_t  n = 0U;

    if (!lock()) return;
    /* Слишком часто: оставляем «грязно» — страховочный таймер дошлёт через
     * OMNIA_WS_KEEPALIVE_MS, свежесть состояния не теряется. */
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000LL);
    if (s_last_push_ms != 0U && (uint32_t)(now - s_last_push_ms) < OMNIA_WS_MAX_RATE_MS) {
        s_queued = false;
        unlock();
        return;
    }
    s_last_push_ms = now ? now : 1U;
    s_queued = false;
    for (size_t i = 0; i < OMNIA_WS_MAX_CLIENTS; ++i) {
        if (s_fds[i] >= 0) fds[n++] = s_fds[i];
    }
    unlock();

    if (n == 0U) return;

    char *json = s_state_json;
    if (omnia_web_build_state(json, sizeof(s_state_json)) != ESP_OK) {
        ESP_LOGW(TAG, "не удалось собрать состояние для WS");
        return;
    }

    for (size_t i = 0; i < n; ++i) {
        if (!ws_send_json(fds[i], json)) {
            ESP_LOGI(TAG, "WS-клиент fd=%d отключён", fds[i]);
            client_drop(fds[i]);
        }
    }
}

/* Поставить отправку в очередь httpd. Повторные вызовы схлопываются в одну
 * задачу: пока она не выполнена, s_queued не даёт наплодить кадров на каждую
 * команду. s_dirty хранит «есть что отдать» для страховочного таймера. */
static void schedule_push(void)
{
    if (!s_server) return;
    s_dirty = true;
    if (s_queued) return;
    s_queued = true;
    const esp_err_t err = httpd_queue_work(s_server, ws_push_work, NULL);
    if (err != ESP_OK) {
        s_queued = false;
        s_dirty  = false;
        ESP_LOGW(TAG, "httpd_queue_work: %s", esp_err_to_name(err));
    }
}

void omnia_ws_notify(void)
{
    /* Безопасно из любой задачи: только флаг и очередь работ httpd. */
    if (s_lock == NULL || !omnia_ws_has_clients()) return;
    schedule_push();
}

/* Страховочный пуш: AT32 присылает статус ~1 Гц, но при молчании AT32 (или
 * отключённом радио) UI должен узнать об этом сам. */
static void ws_keepalive_task(void *arg)
{
    (void)arg;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(OMNIA_WS_KEEPALIVE_MS));
        if (omnia_ws_has_clients()) schedule_push();
    }
}

void omnia_ws_bind(httpd_handle_t server)
{
    s_server = server;
    clients_init();
    if (!s_keepalive_run && s_lock) {
        static EXT_RAM_BSS_ATTR __attribute__((aligned(16))) StackType_t s_ws_keepalive_stack[3072];
        static StaticTask_t s_ws_keepalive_tcb;
        s_keepalive_run = true;
        if (!xTaskCreateStatic(ws_keepalive_task, "omnia_ws_push",
                               sizeof(s_ws_keepalive_stack) / sizeof(StackType_t),
                               NULL, 4, s_ws_keepalive_stack, &s_ws_keepalive_tcb)) {
            s_keepalive_run = false;
            ESP_LOGW(TAG, "не удалось создать задачу WS keepalive — пуш только по событиям");
        }
    }
}

/* --- Обработчик эндпоинта ------------------------------------------------- */

esp_err_t omnia_ws_handler(httpd_req_t *req)
{
    const int fd = httpd_req_to_sockfd(req);
    if (httpd_ws_get_fd_info(req->handle, fd) != HTTPD_WS_CLIENT_WEBSOCKET) {
        ESP_LOGW(TAG, "запрос /ws без завершённого WebSocket-handshake, fd=%d", fd);
        return ESP_FAIL;
    }

    /* Handshake уже выполнил httpd (httpd_uri_t.is_websocket = true).
     * Origin проверяем здесь: сторонний сайт не должен управлять трактом через
     * открытую у пользователя вкладку. */
    char origin[96] = {0};
    const bool has_origin =
        httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK;
    if (has_origin && !omnia_web_origin_allowed(origin)) {
        ESP_LOGW(TAG, "WS отклонён: Origin «%s»", origin);
        client_drop(fd);
        return ESP_FAIL;   /* httpd закроет сокет */
    }

    /* sess_ctx survives per-frame callbacks and resets when the TCP session is
     * destroyed, unlike an fd-only test (the OS may reuse a stale descriptor). */
    const bool first_callback = req->sess_ctx != &s_ws_session_marker;
    const int added = client_add(fd);
    if (added < 0) {
        ESP_LOGW(TAG, "нет слота под WS-клиент fd=%d", fd);
        return ESP_FAIL;
    }
    if (first_callback) {
        req->sess_ctx = &s_ws_session_marker;
        req->free_ctx = noop_free_ctx;
        if (added > 0) {
            ESP_LOGI(TAG, "WS подключён: fd=%d, origin=%s", fd,
                     has_origin ? origin : "нет (не браузер)");
        }
        schedule_push();
        /* IDF invokes the handler for the HTTP GET upgrade before any frame is
         * available. The session marker identifies that first callback; the
         * method is HTTP_GET for upgrade and zero-initialized WS frame requests. */
        return ESP_OK;
    }

    /* UI только слушает: команды идут HTTP POST с CSRF-заголовком. Входящие
     * кадры читаем и отбрасываем — httpd сам отдаёт PING/PONG/CLOSE, а кадр с
     * данными (если клиент всё же прислал) не должен закрыть сокет. */
    httpd_ws_frame_t pkt = {0};
    uint8_t buf[OMNIA_WS_RX_MAX];
    pkt.payload = buf;
    pkt.type = HTTPD_WS_TYPE_TEXT;
    errno = 0;
    const esp_err_t err = httpd_ws_recv_frame(req, &pkt, sizeof(buf));
    const int recv_errno = errno;
    if (err != ESP_OK) {
        if (recv_errno == EAGAIN || recv_errno == EWOULDBLOCK || recv_errno == EINTR) {
            ESP_LOGD(TAG, "WS recv fd=%d would block (errno=%d); keeping session",
                     fd, recv_errno);
            return ESP_OK;
        }
        ESP_LOGD(TAG, "WS recv fd=%d: %s", fd, esp_err_to_name(err));
        client_drop(fd);
        return ESP_FAIL; /* non-retryable receive errors must close the session */
    }
    if (pkt.type == HTTPD_WS_TYPE_CLOSE) {
        ESP_LOGI(TAG, "WS fd=%d закрыт клиентом", fd);
        client_drop(fd);
    }
    return ESP_OK;
}
