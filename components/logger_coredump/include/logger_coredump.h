//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_coredump.h - core dump of the last crash, kept in flash
//-- Date: 2026-12-29 · Build: 2
//--
//-- ESP-IDF writes a core dump into the "coredump" partition when the
//-- firmware panics. This component reads what is there: it summarises the
//-- dump once at boot, records that summary in events.rfs and hands the raw
//-- image to the web server. A device whose partition table predates the
//-- coredump partition (updated over the air only) keeps working without it.
//--
//-- The dump holds RAM, so it can contain the Wi-Fi and MQTT passwords. The
//-- event records carry only task names, addresses and the fixed texts the
//-- system itself composes for a panic, never memory contents.
//-- ==========================================================================

#ifndef LOGGER_COREDUMP_H
#define LOGGER_COREDUMP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct
{
  bool partitionPresent; //-- the flashed table has a coredump partition
  bool present;          //-- a dump with a valid checksum is stored
  uint32_t sizeBytes;    //-- size of the stored image
  char task[16];         //-- crashed task, empty when unknown
  char elfSha[17];       //-- leading part of the crashed build's ELF SHA-256
  bool runningBuild;     //-- the crashed build is the running one
} loggerCoredumpInfo;

//-- Reads the stored dump once. Call from app_main after NVS and the event
//-- log are up: a dump not reported before is written into events.rfs; a
//-- crash that left no new dump is recorded as such.
//-- A new dump is also written to crashLog.txt on the storage volume, once
//-- that is mounted. The two texts must stay valid for the whole run.
void loggerCoredumpStart(const char* firmwareVersion, const char* resetReason);

//-- The "Save last coredump" setting: keeps coredump.bin on the storage
//-- volume, or removes it. Safe to call before the start call.
void loggerCoredumpSetSaveDump(bool enabled);

//-- The facts read at boot.
void loggerCoredumpGetInfo(loggerCoredumpInfo* out);

//-- Copies part of the stored image; offset + length must stay within
//-- sizeBytes.
esp_err_t loggerCoredumpRead(uint32_t offset, void* out, size_t length);

#endif //-- LOGGER_COREDUMP_H
