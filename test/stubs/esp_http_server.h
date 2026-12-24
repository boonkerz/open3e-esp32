/* Host stub: just enough of a request for the login check. */
#ifndef STUB_ESP_HTTP_SERVER_H
#define STUB_ESP_HTTP_SERVER_H
#include <stddef.h>
#include "esp_err.h"
typedef struct { const char *uri; } httpd_req_t;
int httpd_req_to_sockfd(httpd_req_t *r);
size_t httpd_req_get_hdr_value_len(httpd_req_t *r, const char *field);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t sz);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status);
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type);
esp_err_t httpd_resp_sendstr(httpd_req_t *r, const char *str);
#endif
