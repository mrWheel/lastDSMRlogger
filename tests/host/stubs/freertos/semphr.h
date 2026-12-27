#pragma once
typedef void* SemaphoreHandle_t;
#define xSemaphoreCreateMutex() ((SemaphoreHandle_t)1)
#define xSemaphoreCreateRecursiveMutex() ((SemaphoreHandle_t)1)
#define xSemaphoreCreateBinary() ((SemaphoreHandle_t)1)
#define xSemaphoreTake(handle, ticks) ((void)(handle), 1)
#define xSemaphoreGive(handle) ((void)(handle), 1)
#define xSemaphoreTakeRecursive(handle, ticks) ((void)(handle), 1)
#define xSemaphoreGiveRecursive(handle) ((void)(handle), 1)
#define vSemaphoreDelete(handle) ((void)(handle))
