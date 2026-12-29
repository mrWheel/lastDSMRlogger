//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_events.h - persistent serious-event log (events.rfs)
//-- Date: 2026-12-23 · Build: 2
//--
//-- The logger records its truly important events — Wi-Fi loss and recovery,
//-- the MQTT broker link going up and down, web and telnet client logins,
//-- system boots and restarts, a substantial absence of telegrams and real
//-- littleFS read/write/mount errors — into one persistent ring file
//-- (events.rfs) on the storage volume. Navigation and button events are
//-- deliberately NOT logged.
//--
//-- Each record carries the event's date/time (the ring's automatic
//-- timestamp), the subsystem where the event took place (12 characters) and
//-- the reason for logging (48 characters). The oldest record falls off as
//-- new ones arrive; the file survives reboots.
//--
//-- Threading: loggerEventsLog() runs on any task. It shows the event on the
//-- panel log immediately (one truncated line) and hands the record to the
//-- events task, the single writer of events.rfs, so concurrent subsystems
//-- never interleave storage writes. The call never blocks on storage.
//-- ==========================================================================

#ifndef LOGGER_EVENTS_H
#define LOGGER_EVENTS_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

//-- The persistent ring retains this many events; the oldest record falls
//-- out when a new one arrives at capacity. Flash would take far more, but a
//-- write costs about the cube of this number: some 0.35 s at 100 and 2.5 s
//-- at 200 on the target.
#define LOGGER_EVENTS_CAPACITY 100u

//-- Creates the event queue and the events writer task. Call once from
//-- app_main before any subsystem can report an event; reporting before the
//-- task exists still shows the event on the panel but cannot persist it.
esp_err_t loggerEventsStart(void);

//-- Tells the writer that the store has mounted LittleFS and opened its meter
//-- rings. The writer waits for this before opening events.rfs, so it never
//-- races the store's mount or unmount sequence. Safe to call before Start.
void loggerEventsVolumeReady(void);

//-- Queues an already formatted event without adding another panel line.
//-- This is for existing boot-log lines that keep their panel presentation;
//-- loggerEventsLog() is the usual entry point for a new serious event.
void loggerEventsRecord(const char* subsystem, const char* reason);

//-- Waits until every event queued before this call has been handed to the
//-- ring writer. Immediate persistence mode makes that a durable write. The
//-- wait is bounded; false means the event log was not ready in time. Do not
//-- call this from the events writer task itself.
bool loggerEventsFlushAndWait(uint32_t timeoutMs);

//-- Visitor of one retained event. The timestamp is the ring's full
//-- EEYYMMDDhhmmss value; the two strings are NUL-terminated copies of the
//-- stored fixed-width fields. Return false to stop the walk early.
typedef bool (*loggerEventsRecordVisitor)(uint64_t timeStamp, const char* subsystem,
                                          const char* reason, void* userData);

//-- Visits the retained events, oldest or newest first, from the copy the
//-- events task keeps in PSRAM: no file access and no waiting on the writer
//-- beyond that copy. ESP_ERR_INVALID_STATE until the ring has been loaded
//-- after boot. An empty ring is a successful walk with no visitor calls.
esp_err_t loggerEventsListRecords(bool newestFirst, loggerEventsRecordVisitor visitor,
                                  void* userData);

//-- Newest events kept aside as they stood before this boot wrote any.
#define LOGGER_EVENTS_PREVIOUS_BOOT_COUNT 20u

//-- Visits those events, oldest first. ESP_ERR_INVALID_STATE until the ring
//-- has been loaded after boot.
esp_err_t loggerEventsListPreviousBoot(loggerEventsRecordVisitor visitor, void* userData);

//-- Records one serious event. The subsystem names where it took place
//-- (at most 11 characters plus the terminator, e.g. "wifi", "mqtt", "web",
//-- "telnet", "system", "receiver", "littlefs"); the format text is the
//-- reason for logging (bounded to 47 characters plus the terminator). The
//-- event is shown on the panel log at once and queued for the ring file.
//-- The call never blocks on storage: a full queue drops the record.
void loggerEventsLog(const char* subsystem, const char* format, ...)
    __attribute__((format(printf, 2, 3)));

#endif //-- LOGGER_EVENTS_H
