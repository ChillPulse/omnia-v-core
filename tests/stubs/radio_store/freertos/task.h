/* Host stub of FreeRTOS task primitives for the favorites store test. */
#ifndef TEST_FREERTOS_TASK_H
#define TEST_FREERTOS_TASK_H

#include "FreeRTOS.h"

typedef void *TaskHandle_t;
typedef void (*TaskFunction_t)(void *);

#define tskIDLE_PRIORITY 0U
#define pdPASS           1
#define pdFAIL           0

typedef BaseType_t (*PinnedTaskFn_t)(void *);

static inline BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn,
                                                 const char *name,
                                                 uint32_t stack_depth,
                                                 void *arg,
                                                 unsigned priority,
                                                 TaskHandle_t *out_handle,
                                                 BaseType_t core_id)
{
    (void)fn; (void)name; (void)stack_depth; (void)arg;
    (void)priority; (void)core_id;
    /* Задача на хосте не создаётся: обработчик mark_dirty увидит
     * нулевой handle и уйдёт в синхронный flush (как и раньше). */
    if (out_handle) *out_handle = 0;
    return pdPASS;
}

/* Паузы записи считаем, а не ждём: тест проверяет их число и длину.
 * Хук вызывается «во время паузы» — так имитируется правка списка из
 * httpd-задачи посреди фоновой записи. */
static unsigned test_delay_calls;
static TickType_t test_delay_last;
static void (*test_delay_hook)(void);

static inline void vTaskDelay(TickType_t ticks)
{
    ++test_delay_calls;
    test_delay_last = ticks;
    if (test_delay_hook) test_delay_hook();
}

static inline uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit,
                                        TickType_t ticks)
{
    (void)clear_on_exit; (void)ticks;
    return 0U;
}

static inline void xTaskNotifyGive(TaskHandle_t handle)
{
    (void)handle;
}

#endif /* TEST_FREERTOS_TASK_H */
