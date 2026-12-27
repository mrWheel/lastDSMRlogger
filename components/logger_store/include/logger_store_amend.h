//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store_amend.h - late amounts for a finished period's row
//-- ==========================================================================

#ifndef LOGGER_STORE_AMEND_H
#define LOGGER_STORE_AMEND_H

#include <stdint.h>

#include "esp_err.h"
#include "logger_store.h"
#include "ring_file_store.h"

//-- Adds amounts to the row of usedKey. A missing row is created from the
//-- counters of the nearest older row (else the oldest newer one, else
//-- fallback), so a later months backfill leaves it alone. ESP_ERR_NOT_FOUND
//-- when the ring is empty and there is no fallback.
esp_err_t loggerStoreAmendRow(ringFileHandle_t* handle, uint64_t usedKey, uint64_t timeStamp,
                              const loggerStorePeriodAmounts* delta,
                              const loggerMeterRecord* fallback);

//-- The snapshot's write of the current row: record brings the counters, its
//-- tariff amounts become what the row holds plus what the engine has pending,
//-- which is then consumed. An unreadable row is not overwritten.
esp_err_t loggerStoreUpsertOpenRow(ringFileHandle_t* handle, const loggerStorePricingHooks* hooks,
                                   loggerMeterRing_t ring, uint64_t ringKey, uint64_t usedKey,
                                   uint64_t timeStamp, loggerMeterRecord* record);

#endif //-- LOGGER_STORE_AMEND_H
