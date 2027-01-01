#pragma once
#include "freertos/FreeRTOS.h"

BaseType_t xTaskCreate(void (*fn)(void*), const char* name, configSTACK_DEPTH_TYPE depth,
                       void* arg, UBaseType_t priority, TaskHandle_t* out);
void vTaskDelete(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount(void);
