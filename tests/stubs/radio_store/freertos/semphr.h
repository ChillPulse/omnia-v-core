/* Host stub of the FreeRTOS recursive mutex API: the store test is
 * single-threaded, so takes/gives always succeed immediately. */
#ifndef TEST_SEMPHR_H
#define TEST_SEMPHR_H

#include "FreeRTOS.h"

typedef void *SemaphoreHandle_t;
typedef int StaticSemaphore_t;

static inline SemaphoreHandle_t xSemaphoreCreateRecursiveMutexStatic(
    StaticSemaphore_t *buffer)
{
    (void)buffer;
    return (void *)1;
}

static inline BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t mutex,
                                                 TickType_t ticks)
{
    (void)mutex;
    (void)ticks;
    return pdTRUE;
}

static inline BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t mutex)
{
    (void)mutex;
    return pdTRUE;
}

#endif /* TEST_SEMPHR_H */
