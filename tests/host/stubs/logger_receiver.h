#pragma once
#include <stdbool.h>
#include <stdint.h>
typedef struct
{
  bool hasTime;
  uint64_t timeUnix;
  int64_t edT1Wh, edT2Wh, erT1Wh, erT2Wh;
  bool hasEdT1, hasEdT2, hasErT1, hasErT2;
  bool hasGas;
  int64_t gasMilliM3;
  bool hasGasTime;
  uint64_t gasTimeUnix;
  uint32_t meterId;
  uint32_t gasMeterId;
} loggerTelegramReading;
