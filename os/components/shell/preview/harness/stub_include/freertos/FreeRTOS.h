#pragma once
/* Minimal FreeRTOS surface for the shell preview harness. The intent/shell
 * selftest links the real mos_shell.c and mos_intents.c; tasks never spawn and
 * the queue/mutex stubs in intents_shell_test.c are single-threaded. */
#include <stddef.h>
#include <stdint.h>

typedef uint32_t TickType_t;
typedef int32_t BaseType_t;
typedef uint32_t UBaseType_t;
typedef uint32_t StackType_t;
typedef void* TaskHandle_t;
typedef void* SemaphoreHandle_t;
typedef void* QueueHandle_t;

#define configMAX_PRIORITIES 8
#define configSTACK_DEPTH_TYPE uint32_t
#define portMAX_DELAY ((TickType_t)0xffffffffu)
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
