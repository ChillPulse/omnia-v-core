#ifndef OMNIA_DLNA_HTTP_H
#define OMNIA_DLNA_HTTP_H

#include "esp_err.h"
#include "esp_http_server.h"

/* Регистрирует маршруты под префиксом /dlna/ (описание, SCPD, SOAP-управление) на уже
 * запущенном httpd. Все маршруты отвечают 404, пока dlna_en = 0. */
esp_err_t omnia_dlna_http_register(httpd_handle_t server);

#endif /* OMNIA_DLNA_HTTP_H */
