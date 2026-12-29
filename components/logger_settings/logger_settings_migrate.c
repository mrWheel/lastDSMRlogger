//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_settings_migrate.c - loading of older stored settings blobs
//-- Date: 2026-12-29
//--
//-- A configuration starts from the documented defaults; the stored blob then
//-- overlays exactly the fields its layout already had, so a blob of any age
//-- gets defaults for everything that was added later.
//-- ==========================================================================

#include <stddef.h>
#include <string.h>

#include "logger_settings_migrate.h"

//-- Layout of the stored blob before the MQTT and network fields were
//-- appended at version 5. A stored blob of exactly this size is migrated:
//-- its fields land in the identical prefix of the current struct and the
//-- appended fields get their defaults.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
} loggerSettingsConfigV5;

//-- Layout of the stored blob before the rfs synchronisation interval and
//-- the manual tariff prices were appended. A stored blob of exactly this
//-- size migrates like the one above: its fields land in the identical
//-- prefix of the current struct and the appended fields get their
//-- defaults.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
} loggerSettingsConfigPreTariff;

//-- Layout of the stored blob before the MQTT client id and the tariff
//-- topic sub topic were appended. A stored blob of exactly this size
//-- migrates like the two above: its fields land in the identical prefix
//-- of the current struct and the appended fields get their defaults.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
} loggerSettingsConfigPreTopic;

//-- Layout of the stored blob before the fixed monthly network and
//-- transport costs were appended. A stored blob of exactly this size
//-- migrates like the three above: its fields land in the identical prefix
//-- of the current struct and the appended field gets its default.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
} loggerSettingsConfigPreNetworkCosts;

//-- Layout of the stored blob before the export (delivered-back) tariff
//-- prices were appended (the manual import prices carry their old names
//-- here: this is exactly the layout that was stored at the time). A stored
//-- blob of exactly this size migrates like the four above: its fields land
//-- in the identical prefix of the current struct and the appended prices
//-- get their default.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
} loggerSettingsConfigPreExportTariffs;

//-- Layout of the stored blob before the TFT display time-out was appended.
//-- A stored blob of exactly this size migrates like the five above: its
//-- fields land in the identical prefix of the current struct and the
//-- appended time-out gets its default.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
} loggerSettingsConfigPreDisplayTimeout;

//-- Layout of the stored blob before the board display mode was appended.
//-- A stored blob of exactly this size migrates like the six above: its
//-- fields land in the identical prefix of the current struct and the
//-- appended mode gets its default (the piggyback board).
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  uint16_t displayTimeoutMinutes;
} loggerSettingsConfigPreDisplayMode;

//-- Layout of the stored blob before the scheduled tariff price changes
//-- were appended. A stored blob of exactly this size migrates like the
//-- seven above: its fields land in the identical prefix of the current
//-- struct and the appended schedules get their defaults (none scheduled).
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  uint16_t displayTimeoutMinutes;
  bool displayEnabled;
  uint8_t displayModePadding[3];
} loggerSettingsConfigPreTariffSchedules;

//-- Layout of the stored blob before the per-ring rfs sync intervals were
//-- appended. The three intervals take their documented defaults.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  uint16_t displayTimeoutMinutes;
  bool displayEnabled;
  uint8_t displayModePadding[3];
  loggerTariffSchedule tariffSchedules[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT];
} loggerSettingsConfigPreRingSync;

//-- Layout of the stored blob before the core dump switch was appended. The
//-- switch starts off.
typedef struct
{
  uint32_t structVersion;
  int rxGpio;
  bool rxInverted;
  bool txInverted;
  uint32_t intervalSeconds;
  char countryCode[LOGGER_SETTINGS_COUNTRY_MAX];
  char profileId[LOGGER_SETTINGS_PROFILE_ID_MAX];
  loggerMbusMode mbusMode[DSMR_MBUS_CHANNEL_MAX + 1];
  dsmrMbusDeviceType mbusType[DSMR_MBUS_CHANNEL_MAX + 1];
  bool displayFlipped;
  char mqttBroker[LOGGER_MQTT_BROKER_MAX];
  uint16_t mqttPort;
  char mqttUser[LOGGER_MQTT_USER_MAX];
  char mqttPassword[LOGGER_MQTT_PASSWORD_MAX];
  char mqttTopTopic[LOGGER_MQTT_TOPIC_MAX];
  uint32_t mqttIntervalSeconds;
  char hostname[LOGGER_HOSTNAME_MAX];
  uint8_t fixedIpLastOctet;
  uint16_t rfsSyncIntervalMinutes;
  float tariff1PricePerKwh;
  float tariff2PricePerKwh;
  float tariffGasPricePerM3;
  bool dynamicTariffsEnabled;
  char mqttClientId[LOGGER_MQTT_CLIENTID_MAX];
  char mqttSubTopic[LOGGER_MQTT_TOPIC_MAX];
  float networkCostsPerMonthEuro;
  float tariff1ExportPricePerKwh;
  float tariff2ExportPricePerKwh;
  uint16_t displayTimeoutMinutes;
  bool displayEnabled;
  uint8_t displayModePadding[3];
  loggerTariffSchedule tariffSchedules[LOGGER_SETTINGS_TARIFF_SCHEDULE_COUNT];
  uint16_t rfsSyncHoursMinutes;
  uint16_t rfsSyncDaysMinutes;
  uint16_t rfsSyncMonthsMinutes;
} loggerSettingsConfigPreCoredump;

typedef struct
{
  size_t blobSize;
  //-- Offset of the first field the layout did not have yet. Copying no
  //-- further keeps the old struct's tail padding out of newer fields.
  size_t fieldBytes;
} settingsLayout;

static const settingsLayout LAYOUTS[] = {
    {sizeof(loggerSettingsConfigV5), offsetof(loggerSettingsConfig, mqttBroker)},
    {sizeof(loggerSettingsConfigPreTariff), offsetof(loggerSettingsConfig, rfsSyncIntervalMinutes)},
    {sizeof(loggerSettingsConfigPreTopic), offsetof(loggerSettingsConfig, mqttClientId)},
    {sizeof(loggerSettingsConfigPreNetworkCosts),
     offsetof(loggerSettingsConfig, networkCostsPerMonthEuro)},
    {sizeof(loggerSettingsConfigPreExportTariffs),
     offsetof(loggerSettingsConfig, tariff1ExportPricePerKwh)},
    {sizeof(loggerSettingsConfigPreDisplayTimeout),
     offsetof(loggerSettingsConfig, displayTimeoutMinutes)},
    {sizeof(loggerSettingsConfigPreDisplayMode), offsetof(loggerSettingsConfig, displayEnabled)},
    {sizeof(loggerSettingsConfigPreTariffSchedules),
     offsetof(loggerSettingsConfig, tariffSchedules)},
    {sizeof(loggerSettingsConfigPreRingSync), offsetof(loggerSettingsConfig, rfsSyncHoursMinutes)},
    {sizeof(loggerSettingsConfigPreCoredump), offsetof(loggerSettingsConfig, saveCoredump)},
    {sizeof(loggerSettingsConfig), sizeof(loggerSettingsConfig)},
};

#define ADDED_AFTER(layout, field) ((layout) <= offsetof(loggerSettingsConfig, field))

//-- Zeroes everything the old layout did not have and applies the non-zero
//-- defaults of those fields, in place.
static void seedDefaults(loggerSettingsConfig* config, size_t fieldBytes)
{
  memset((unsigned char*)config + fieldBytes, 0, sizeof *config - fieldBytes);

  if (ADDED_AFTER(fieldBytes, mqttPort))
  {
    config->mqttPort = LOGGER_SETTINGS_MQTT_PORT_DEFAULT;
  }

  if (ADDED_AFTER(fieldBytes, displayTimeoutMinutes))
  {
    config->displayTimeoutMinutes = LOGGER_SETTINGS_DISPLAY_TIMEOUT_DEFAULT_MINUTES;
  }

  if (ADDED_AFTER(fieldBytes, displayEnabled))
  {
    config->displayEnabled = true;
  }

  if (ADDED_AFTER(fieldBytes, rfsSyncHoursMinutes))
  {
    config->rfsSyncHoursMinutes = LOGGER_SETTINGS_RFS_SYNC_HOURS_DEFAULT_MINUTES;
    config->rfsSyncDaysMinutes = LOGGER_SETTINGS_RFS_SYNC_DAYS_DEFAULT_MINUTES;
    config->rfsSyncMonthsMinutes = LOGGER_SETTINGS_RFS_SYNC_MONTHS_DEFAULT_MINUTES;
  }
}

bool loggerSettingsMigrateBlob(loggerSettingsConfig* config, size_t blobSize)
{
  for (size_t index = 0u; index < (sizeof LAYOUTS / sizeof LAYOUTS[0]); index++)
  {
    if (LAYOUTS[index].blobSize == blobSize)
    {
      seedDefaults(config, LAYOUTS[index].fieldBytes);
      return true;
    }
  }

  return false;
}
