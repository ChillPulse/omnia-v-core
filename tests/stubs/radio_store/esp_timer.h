/* Host stub of esp_timer.h for the favorites store test: one-shot
 * debounce timer compiles and "fires" synchronously-free (no real
 * callbacks on host — the store falls back to immediate flush when
 * the task/timer pair is absent, which is what the host exercises). */
#ifndef TEST_ESP_TIMER_H
#define TEST_ESP_TIMER_H

#include <stdint.h>
#include "esp_err.h"

typedef struct esp_timer *esp_timer_handle_t;

typedef enum {
    ESP_TIMER_TASK,
    ESP_TIMER_ISR
} esp_timer_dispatch_t;

typedef struct {
    void (*callback)(void *arg);
    void *arg;
    esp_timer_dispatch_t dispatch_method;
    const char *name;
} esp_timer_create_args_t;

static inline int64_t esp_timer_get_time(void)
{
    return 0;
}

static inline esp_err_t esp_timer_create(const esp_timer_create_args_t *args,
                                         esp_timer_handle_t *out_handle)
{
    (void)args;
    *out_handle = (esp_timer_handle_t)(uintptr_t)1; /* non-NULL fake */
    return ESP_OK;
}

static inline esp_err_t esp_timer_start_once(esp_timer_handle_t handle,
                                             uint64_t timeout_us)
{
    (void)handle;
    (void)timeout_us;
    return ESP_OK;
}

static inline esp_err_t esp_timer_stop(esp_timer_handle_t handle)
{
    (void)handle;
    return ESP_OK;
}

#endif /* TEST_ESP_TIMER_H */
