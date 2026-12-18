#pragma once
#include <esp_err.h>

typedef struct esp_http_client* esp_http_client_handle_t;

enum {
    HTTP_EVENT_ERROR = 0,
    HTTP_EVENT_ON_CONNECTED,
    HTTP_EVENT_HEADERS_SENT,
    HTTP_EVENT_ON_HEADER,
    HTTP_EVENT_ON_DATA,
    HTTP_EVENT_ON_FINISH,
    HTTP_EVENT_DISCONNECTED,
};

typedef struct esp_http_client_event {
    int   event_id;
    esp_http_client_handle_t client;
    void* data;
    int   data_len;
    void* user_data;
} esp_http_client_event_t;

typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t* evt);

typedef struct esp_http_client_config {
    const char*          url;
    http_event_handle_cb event_handler;
    void*                user_data;
    esp_err_t          (*crt_bundle_attach)(void*);
    int                  timeout_ms;
    int                  buffer_size;
    int                  buffer_size_tx;
    bool                 disable_auto_redirect;
    int                  max_redirection_count;
    const char*          user_agent;
} esp_http_client_config_t;

static inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t* /*cfg*/) { return nullptr; }
static inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t /*c*/, const char* /*k*/, const char* /*v*/) { return ESP_OK; }
static inline esp_err_t esp_http_client_perform(esp_http_client_handle_t /*c*/) { return ESP_FAIL; }
static inline int esp_http_client_get_status_code(esp_http_client_handle_t /*c*/) { return 0; }
static inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t /*c*/) { return ESP_OK; }
