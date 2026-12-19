#pragma once
#include "freertos/FreeRTOS.h"

typedef void* TaskHandle_t;
typedef void (*TaskFunction_t)(void*);

static inline void vTaskDelay(TickType_t /*ticks*/) {}
static inline void vTaskDelete(TaskHandle_t /*t*/) {}
static inline UBaseType_t uxTaskGetStackHighWaterMark(TaskHandle_t /*t*/) { return 1024u; }
static inline BaseType_t xTaskCreatePinnedToCore(TaskFunction_t /*fn*/, const char* /*name*/,
                                                 uint32_t /*stack*/, void* /*arg*/,
                                                 UBaseType_t /*prio*/, TaskHandle_t* /*out*/,
                                                 BaseType_t /*core*/) {
    return pdFALSE;
}
