/* Host stub of esp_system.h for the favorites store test. */
#ifndef TEST_ESP_SYSTEM_H
#define TEST_ESP_SYSTEM_H

#include "esp_err.h"

typedef void (*esp_shutdown_handler_t)(void);

static inline esp_err_t esp_register_shutdown_handler(esp_shutdown_handler_t handler)
{
    (void)handler;
    return ESP_OK;
}

#endif /* TEST_ESP_SYSTEM_H */
