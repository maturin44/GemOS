#pragma once
#include <cstdint>

typedef uint32_t TickType_t;
typedef int      BaseType_t;
typedef uint32_t UBaseType_t;
typedef uint8_t  StackType_t;
typedef struct { int dummy; } StaticSemaphore_t;

#ifndef pdTRUE
#define pdTRUE  1
#endif
#ifndef pdFALSE
#define pdFALSE 0
#endif
#ifndef pdPASS
#define pdPASS  1
#endif
#ifndef portMAX_DELAY
#define portMAX_DELAY 0xFFFFFFFFu
#endif
#ifndef pdMS_TO_TICKS
#define pdMS_TO_TICKS(ms) static_cast<TickType_t>(ms)
#endif
