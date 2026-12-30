#pragma once
#include "esp_err.h"
typedef struct
{
  float tariff1ImportPricePerKwh;
  float tariff2ImportPricePerKwh;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
} loggerSettingsConfig;
esp_err_t loggerSettingsLoad(loggerSettingsConfig* out);
int loggerSettingsApplyDueTariffSchedules(void);
