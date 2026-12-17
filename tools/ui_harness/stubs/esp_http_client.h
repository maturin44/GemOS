#pragma once

typedef struct esp_http_client* esp_http_client_handle_t;
typedef struct esp_http_client_event {
    int   event_id;
    void* client;
    void* data;
    int   data_len;
    void* user_data;
} esp_http_client_event_t;
