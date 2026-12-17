#pragma once

#include "freertos/FreeRTOS.h"

typedef void* SemaphoreHandle_t;

static inline BaseType_t xSemaphoreTake(SemaphoreHandle_t /*m*/, TickType_t /*wait*/) { return pdTRUE; }
static inline BaseType_t xSemaphoreGive(SemaphoreHandle_t /*m*/) { return pdTRUE; }
