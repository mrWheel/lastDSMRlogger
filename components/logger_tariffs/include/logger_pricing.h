//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_pricing.h - single energy pricing path for the meter rings
//-- Date: 2026-12-07 · Build: 2
//--
//-- One collector and pricing path replaces the three independent per-ring
//-- delta calculations of the old meter amount calculator: every accepted
//-- telegram feeds one baseline per channel (the receiver hands the reading
//-- over through loggerReceiverSetReadingHook), each validated channel
//-- delta is calculated once, and the delta of a reading gap is priced in
//-- slices that split at the local hour boundaries (carrying the day and
//-- month boundaries with them), at the contract's price boundaries and,
//-- while the dynamic tariffs are on, at the edges of the tariff intervals.
//-- Every priced slice is added to the hour, day and month accumulator at
//-- once, so the month stays correct when contributing hours and days have
//-- already been overwritten.
//--
//-- Prices come from loggerContractResolvePrices alone: the covering dynamic
//-- price per channel, else the contract's rate, else unavailable (never
//-- zero; the period is flagged unpriced). A delta whose gap crosses a price
//-- boundary is allocated by elapsed time and flagged estimated; missing
//-- coverage is never invented from an absent telegram. The contract's fixed
//-- costs accrue into nc from a persisted watermark (fixed.state).
//--
//-- The engine keeps one open bucket per ring (key, the amounts not yet in the
//-- ring row, the period quantities, the coverage and the estimated flag). The
//-- ring row is the total: the store adds the bucket's amounts to it and
//-- consumes them. The engine never rotates backwards; a slice for an older
//-- period (gas lags the frame time) amends that period's row directly.
//-- ==========================================================================

#ifndef LOGGER_PRICING_H
#define LOGGER_PRICING_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "logger_contract.h"
#include "logger_receiver.h"
#include "logger_store.h"

//-- --------------------------------------------------------------------------
//-- Reading feed (the receiver hook)
//-- --------------------------------------------------------------------------

//-- Prices one accepted telegram reading: the validated channel deltas are
//-- calculated once, split at the boundaries that matter and added to the
//-- hour, day and month buckets. The hook itself runs in the parserDSMR
//-- UART task and only copies the reading into a small ring: the pricing
//-- task (its own stack) runs the whole path, so the reception task
//-- never carries the pricing computation. A reading without a usable
//-- timestamp moves the baselines without pricing — the energy of that gap
//-- stays unpriced and the buckets show the coverage hole.
void loggerTariffsPricingFeedReading(const loggerTelegramReading* reading);

//-- --------------------------------------------------------------------------
//-- Store interface (registered through loggerStoreSetPricingHooks)
//-- --------------------------------------------------------------------------

//-- Prices the queued readings on the calling task. The store task calls this
//-- on every wake (registered through loggerStoreSetPricingHooks).
void loggerTariffsPricingDrain(void);

//-- Copies the open bucket of one ring's period (false when no bucket is
//-- open for that key, e.g. before the first reading of the period). Its
//-- amounts are what the ring row does not hold yet.
bool loggerTariffsPricingGetOpenBucket(loggerMeterRing_t ring, uint64_t key,
                                       loggerStorePeriodBucket* out);

//-- Takes amounts the store has added to the ring row out of the open bucket.
void loggerTariffsPricingConsumeOpenBucket(loggerMeterRing_t ring, uint64_t key,
                                           const loggerStorePeriodAmounts* written);

//-- Drops one pending amount of the open bucket: the operator has replaced
//-- that amount in the ring row.
void loggerTariffsPricingDiscardOpenAmount(loggerMeterRing_t ring, uint64_t key,
                                           loggerStorePeriodAmountKind_t kind);

//-- Store hook: called just before a ring commits its staged rows. Persists
//-- how far that ring has been priced (baseline.state), which is where pricing
//-- resumes after a restart.
void loggerTariffsPricingRingSync(loggerMeterRing_t ring);

//-- --------------------------------------------------------------------------
//-- Auxiliary billing layer (pricing.aux)
//-- --------------------------------------------------------------------------

//-- One period's record of the auxiliary billing layer: the measurement
//-- coverage and watermarks, the price flags and the currency it priced in,
//-- plus the autumn repeated-hour
//-- breakdown of hour periods (the second occurrence's UTC hour, coverage
//-- and amounts; the first occurrence's totals are the record totals minus
//-- these). The records live in versioned auxiliary storage on the meter
//-- store volume (pricing.aux, checksummed and atomically replaced), so
//-- the coverage and flags survive a reboot and stay available for
//-- invoice reconciliation independently of the short ring retention. The
//-- web layer reads them through loggerTariffsPricingGetAux to extend the
//-- period graphs with rates and coverage metadata.
#define LOGGER_PRICING_AUX_ESTIMATED 1u
#define LOGGER_PRICING_AUX_REPEATED_HOUR 2u
//-- 4 and 8 were written by earlier firmware and are not reused.
#define LOGGER_PRICING_AUX_CONTRACT 4u
#define LOGGER_PRICING_AUX_PARTIAL 8u
//-- A quantity of the period had no price: its money is not in the amounts.
#define LOGGER_PRICING_AUX_UNPRICED 16u
//-- A dynamic price priced part of the period.
#define LOGGER_PRICING_AUX_DYNAMIC 32u

typedef struct
{
  uint8_t ring;                 //-- 0 hours, 1 days, 2 months
  uint8_t flags;                //-- LOGGER_PRICING_AUX_* bits
  char currency[4];             //-- ISO 4217 code as written, empty when unknown
  uint32_t key;                 //-- century-stripped period key
  uint32_t coveredSec;          //-- seconds inside the period with a reading
  uint32_t firstUnix;           //-- UTC seconds of the first priced slice
  uint32_t lastUnix;            //-- UTC seconds of the last priced slice
  float chargeAccrualEuro;      //-- earlier firmware only, written as 0
  uint32_t dupSecondStartUnix;  //-- UTC hour of the second occurrence (0: none)
  uint32_t dupSecondCoveredSec; //-- coverage of the second occurrence
  float dupSecondImportEuro;    //-- import amount of the second occurrence
  float dupSecondExportEuro;    //-- export amount of the second occurrence
  float dupSecondGasEuro;       //-- gas amount of the second occurrence
} loggerPricingAuxRecord;

//-- Copies the auxiliary record of one ring period (false when the
//-- auxiliary layer holds none for the key, e.g. a period priced before
//-- the layer existed or a period the storage never closed). Thread-safe:
//-- the web task reads while the store task writes.
bool loggerTariffsPricingGetAux(loggerMeterRing_t ring, uint64_t key, loggerPricingAuxRecord* out);

//-- --------------------------------------------------------------------------
//-- Active prices and fixed costs
//-- --------------------------------------------------------------------------

//-- The effective prices at this moment, for every consumer of an active
//-- price, and whether fixed costs are configured now (may be NULL). False
//-- while the clock is not synchronised.
bool loggerTariffsPricingResolveNow(loggerContractPrices* out, bool* outFixedConfigured);

//-- Store hook: the accrued fixed costs of the open period, after bringing
//-- the accrual up to now. NAN for another period (leave its row). False
//-- while the contract does not own the fixed costs. The caller holds the
//-- store amend lock.
bool loggerTariffsPricingGetOpenFixedCosts(loggerMeterRing_t ring, uint64_t key, double* outEuro);

//-- Store hook: the contract's fixed costs of a whole period (imports). False
//-- when the contract configures none for it.
bool loggerTariffsPricingPeriodFixedCosts(loggerMeterRing_t ring, uint64_t key, double* outEuro);

//-- Store hook: the contract's mean import and export price of the two
//-- registers and the gas price at the start of a period (imports).
bool loggerTariffsPricingPeriodRates(loggerMeterRing_t ring, uint64_t key, float rates[3]);

//-- Flags a period whose imported amounts were derived from the contract, or
//-- had no price for part of the use.
void loggerTariffsPricingMarkImported(loggerMeterRing_t ring, uint64_t key, bool unpriced);

//-- --------------------------------------------------------------------------
//-- Lifecycle
//-- --------------------------------------------------------------------------

//-- Creates the pricing state (the buckets and the baselines are static;
//-- only the guard mutex is allocated). Call once at boot before the
//-- receiver starts.
esp_err_t loggerTariffsPricingInit(void);

//-- --------------------------------------------------------------------------
//-- Contract activation
//-- --------------------------------------------------------------------------

//-- Asks the store task to swap in the energyContract.ini as it stands
//-- now: the swap happens at the next reading-queue drain, so every
//-- reading queued before the save was already priced against the model it
//-- arrived under (the per-slice resolution is by measurement time, so a
//-- revision that starts at the save instant never rewrites earlier
//-- history). Call after a successful contract save or seed; the worker
//-- reloads the file, installs it and re-stamps the activation state.
void loggerTariffsPricingRequestReload(void);

#endif //-- LOGGER_PRICING_H