#pragma once

//-- Thin portability layer for the FreeType text engine. On the target every
//-- symbol maps to plain ESP-IDF. tools/font_check compiles the engine for
//-- the host with -DTFT_EC11_HOST_TEST, where the same symbols map to the C
//-- library so the rasterizer calibration and the layout contracts can be
//-- verified without hardware.

#ifdef TFT_EC11_HOST_TEST

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107

//-- The host build always compiles the embedded font path so the checker
//-- covers the same code as the shipping default configuration.
#ifndef CONFIG_TFT_EC11_FONT_EMBED
#define CONFIG_TFT_EC11_FONT_EMBED 1
#endif

typedef int piggy_lock_t;

static inline piggy_lock_t piggyLockCreate(void)
{
  return 1;
}

static inline void piggyLockDelete(piggy_lock_t lock)
{
  (void)lock;
}

static inline void piggyLockTake(piggy_lock_t lock)
{
  (void)lock;
}

static inline void piggyLockGive(piggy_lock_t lock)
{
  (void)lock;
}

static inline void* piggyMalloc(size_t bytes)
{
  return malloc(bytes);
}

static inline void piggyFree(void* p)
{
  free(p);
}

#define PIGGY_LOGE(...)                                                                            \
  do                                                                                               \
  {                                                                                                \
    fprintf(stderr, "E: ");                                                                        \
    fprintf(stderr, __VA_ARGS__);                                                                  \
    fprintf(stderr, "\n");                                                                         \
  } while (0)
#define PIGGY_LOGW(...) PIGGY_LOGE(__VA_ARGS__)
#define PIGGY_LOGI(...)                                                                            \
  do                                                                                               \
  {                                                                                                \
  } while (0)

#else /* ESP-IDF target */

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

typedef SemaphoreHandle_t piggy_lock_t;

#define piggyLockCreate() xSemaphoreCreateMutex()
#define piggyLockDelete(lock) vSemaphoreDelete(lock)
#define piggyLockTake(lock) xSemaphoreTake((lock), portMAX_DELAY)
#define piggyLockGive(lock) xSemaphoreGive(lock)

static inline void* piggyMalloc(size_t bytes)
{
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
  if (!p)
  {
    p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  }
  return p;
}

#define piggyFree(p) free(p)

#define PIGGY_LOGE(...) ESP_LOGE("tft_text", __VA_ARGS__)
#define PIGGY_LOGW(...) ESP_LOGW("tft_text", __VA_ARGS__)
#define PIGGY_LOGI(...) ESP_LOGI("tft_text", __VA_ARGS__)

#endif /* TFT_EC11_HOST_TEST */
