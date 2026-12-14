//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_mqtt.h - MQTT telegram publication and tariff ingestion
//-- Date: 2026-12-10 · Build: 7
//--
//-- When the stored configuration names a broker and a broadcast interval
//-- above zero, a background task publishes the most recently accepted
//-- telegram to "<topTopic>/telegram" every interval seconds, as one JSON
//-- document {"actual":{...}} with one entry per decoded field: the field's
//-- display label (adjusted label, else the profile's built-in name, else
//-- the OBIS code) mapped onto the parsed value — a JSON number when the
//-- value text spells a decimal number, a JSON string otherwise. A broker change
//-- through the settings view reconfigures the client live; interval 0 or an
//-- empty broker keeps publication off.
//-- The client only ever runs while the station has joined: the application
//-- reports that with loggerMqttSetNetworkReady() (LWIP is not up before
//-- the join, and the client would crash on its first broker lookup). Once
//-- up, the client retries on its own when the broker disappears.
//-- ==========================================================================

#ifndef LOGGER_MQTT_H
#define LOGGER_MQTT_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "logger_settings.h"

//-- Applies a complete configuration: stores it, (re)starts the client when
//-- publication is requested and stops it when it is not. Callable at every
//-- moment, including at boot before Wi-Fi joined. Returns ESP_ERR_INVALID_ARG
//-- for a null argument and ESP_ERR_NO_MEM when the client could not be
//-- created; publication simply stays off in that case.
esp_err_t loggerMqttApplyConfig(const loggerSettingsConfig* config);

//-- Reports whether the station has joined. The client is brought up while
//-- ready and publication is configured, and taken down when the station
//-- drops. The application calls this from its Wi-Fi connect/disconnect
//-- paths; it is safe before the first loggerMqttApplyConfig().
void loggerMqttSetNetworkReady(bool ready);

//-- True when publication is configured (broker named and interval above
//-- zero) and the client is connected to the broker.
bool loggerMqttIsConnected(void);

//-- The publication status the status console shows while a broadcast
//-- interval is configured: the interval in seconds, whether the client is
//-- connected to the broker right now, how many telegram documents the
//-- client has published since boot and how many complete messages it has
//-- received on the tariff topic since boot (both counts start at zero at
//-- a reboot and at a zerocounters).
typedef struct
{
  uint32_t intervalSeconds;
  bool connected;
  uint32_t publishedCount;
  uint32_t receivedCount;
} loggerMqttStatus;

//-- Copies a consistent publication status snapshot into status (leaving it
//-- zeroed when none can be read). Safe from any task.
void loggerMqttGetStatus(loggerMqttStatus* status);

//-- Sets the published and received counters back to zero (the telnet
//-- zerocounters command): both running totals are cleared and counting
//-- simply continues from zero; a reboot would have started at zero too.
//-- Safe from any task.
void loggerMqttZeroCounters(void);

//-- The MQTT client also carries the dynamic tariff ingestion path: while
//-- a broker is named (even with the broadcast interval at zero) the client
//-- connects and subscribes to the effective tariff topic
//-- "<top topic|lastdsmrlogger>/<deviceId>/tariffs/electricity" (the shared
//-- logger_tariffs component names it), reassembles fragmented payloads and
//-- feeds complete documents into the shared tariff ingestion. Invalid
//-- messages are logged with their reason and leave the stored schedule
//-- untouched. Publication of the telegram topic is unchanged.

#endif //-- LOGGER_MQTT_H
