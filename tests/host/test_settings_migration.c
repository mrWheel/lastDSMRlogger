//-- Every historical settings blob size must load with its stored fields kept and
//-- all later fields at their documented defaults (issue #134).
//--
//--   cc -fsanitize=address,undefined
//--      -Icomponents/logger_settings/include -Itests/host/stubs
//--      -Imanaged_components/mrwheel__parserdsmr/include
//--      tests/host/test_settings_migration.c -o /tmp/t && /tmp/t
#include <assert.h>
#include <stdio.h>

#include "../../components/logger_settings/logger_settings_migrate.c"

int main(void)
{
  const size_t count = sizeof LAYOUTS / sizeof LAYOUTS[0];
  loggerSettingsConfig stored;

  //-- Every byte of the old layout is filled, its tail padding included.
  memset(&stored, 0x01, sizeof stored);

  for (size_t index = 0u; index < count; index++)
  {
    const settingsLayout* layout = &LAYOUTS[index];
    loggerSettingsConfig config;

    for (size_t other = 0u; other < index; other++)
    {
      assert(LAYOUTS[other].blobSize != layout->blobSize);
    }

    config = stored;
    assert(loggerSettingsMigrateBlob(&config, layout->blobSize));
    assert(memcmp(&config, &stored, layout->fieldBytes) == 0);

#define CHECK_DEFAULT(field, value)                                                                \
  if (layout->fieldBytes <= offsetof(loggerSettingsConfig, field))                                 \
  {                                                                                                \
    if (config.field != (value))                                                                   \
    {                                                                                              \
      printf("blob %zu: " #field " has no default\n", layout->blobSize);                           \
      return 1;                                                                                    \
    }                                                                                              \
  }
    CHECK_DEFAULT(mqttPort, 1883)
    CHECK_DEFAULT(rfsSyncIntervalMinutes, 0)
    CHECK_DEFAULT(dynamicTariffsEnabled, false)
    CHECK_DEFAULT(networkCostsPerMonthEuro, 0.0f)
    CHECK_DEFAULT(tariff1ExportPricePerKwh, 0.0f)
    CHECK_DEFAULT(displayTimeoutMinutes, 10)
    CHECK_DEFAULT(displayEnabled, true)
    CHECK_DEFAULT(tariffSchedules[4].effectiveFromUnix, 0)
    CHECK_DEFAULT(rfsSyncHoursMinutes, 10)
    CHECK_DEFAULT(rfsSyncDaysMinutes, 60)
    CHECK_DEFAULT(rfsSyncMonthsMinutes, 360)
    CHECK_DEFAULT(saveCoredump, false)
  }

  loggerSettingsConfig untouched;
  memset(&untouched, 0x5A, sizeof untouched);
  assert(!loggerSettingsMigrateBlob(&untouched, 12u));
  assert(((unsigned char*)&untouched)[0] == 0x5A);
  printf("settings migration tests passed (%zu layouts)\n", count);
  return 0;
}
