#pragma once
#include <stdio.h>
#define LOGGER_LOGE(tag, ...) ((void)(tag), fprintf(stderr, __VA_ARGS__), fputc('\n', stderr))
#define LOGGER_LOGW(tag, ...) LOGGER_LOGE(tag, __VA_ARGS__)
#define LOGGER_LOGI(tag, ...) ((void)(tag))
