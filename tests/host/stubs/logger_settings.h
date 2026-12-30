#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#define LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT 5
typedef struct
{
  float scheduledPrice;
  int64_t effectiveFromUnix;
} loggerTariffSchedule;
typedef struct
{
  float tariff1ImportPricePerKwh;
  float tariff2ImportPricePerKwh;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  float networkCostsPerMonthEuro;
  loggerTariffSchedule tariffSchedules[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT];
} loggerSettingsConfig;
esp_err_t loggerSettingsLoad(loggerSettingsConfig* out);
bool loggerSettingsPricingMigrated(void);
esp_err_t loggerSettingsSetPricingMigrated(void);
