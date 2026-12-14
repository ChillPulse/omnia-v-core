#include "esp_err.h"
#include <stddef.h>
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_DATA_SPIFFS 2
typedef struct { size_t size; } esp_partition_t;
static inline const esp_partition_t *esp_partition_find_first(int a, int b, const char *c)
{ (void)a; (void)b; (void)c; return NULL; }
static inline esp_err_t esp_partition_read(const esp_partition_t *p, size_t o, void *d, size_t n)
{ (void)p; (void)o; (void)d; (void)n; return ESP_FAIL; }
