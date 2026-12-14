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
//-- month boundaries with them) and, while the dynamic tariffs are on, at
//-- the boundaries of the tariff table intervals the gap crosses. Every
//-- priced slice is added to the hour, day and month accumulator at once —
//-- the fan-out happens before retention can discard anything, so the
//-- month stays correct when contributing hours and days have already been
//-- overwritten.
//--
//-- Fixed mode prices per register: Import = dT1Import x rateT1Import +
//-- dT2Import x rateT2Import (export likewise, gas = correctedDelta x
//-- gasRate); the meter's tariff indicator only labels the live rate, it
//-- never prices a historical delta. Dynamic mode applies the one interval
//-- price of a direction to the whole delta of that direction, resolved at
//-- the measurement time of each slice; a slice the table does not cover
//-- keeps the manual price. A delta whose gap crosses a boundary without a
//-- boundary reading is allocated proportionally to the elapsed seconds;
//-- such an allocation over a gap longer than the estimated threshold is
//-- flagged estimated on the bucket, while missing coverage stays missing
//-- and is never invented from an absent telegram.
//--
//-- The engine keeps one open bucket per ring (key, the three period
//-- amounts, the period quantities, the coverage and the estimated flag)
//-- and the most recently closed bucket per ring for the store to finalize
//-- the previous row with. The store seeds an open bucket with the amounts
//-- the stored row already holds, so a reboot inside an open period
//-- continues the amounts it stored instead of restarting them.
//-- ==========================================================================

#ifndef LOGGER_PRICING_H
#define LOGGER_PRICING_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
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

//-- Hands the amounts the stored row of one ring's period already holds to
//-- the open bucket of that period: a reboot inside an open period
//-- continues the amounts the ring stores instead of restarting them from
//-- zero (the two cover disjoint instants and add up). A bucket this
//-- session already seeded ignores the call; a bucket of another key is
//-- closed for the store first when it carries anything. NULL stored means
//-- the ring holds no row for the period and the amounts start from zero.
void loggerTariffsPricingSeedBucket(loggerMeterRing_t ring, uint64_t key,
                                    const loggerStorePeriodAmounts* stored);

//-- Drains the most recently closed bucket of one ring (false when none
//-- waits): the store finalizes the previous row with its final amounts.
//-- An earlier closure the store did not drain in time is replaced — the
//-- previous row then keeps the amounts its last snapshot upserted.
bool loggerTariffsPricingTakeClosedBucket(loggerMeterRing_t ring, loggerStorePeriodBucket* out);

//-- Copies the open bucket of one ring's period (false when no bucket is
//-- open for that key, e.g. before the first reading of the period): the
//-- store upserts the current row with these amounts.
bool loggerTariffsPricingGetOpenBucket(loggerMeterRing_t ring, uint64_t key,
                                       loggerStorePeriodBucket* out);

//-- Replaces one amount of the open bucket of one ring's period with the
//-- given value; the other two amounts keep what they hold (false when the
//-- ring holds no pricing state). The period the bucket accumulates is the
//-- one named by key: a bucket of another period is closed for the store
//-- first, so correcting across a period boundary hands the previous period
//-- over instead of rewriting it. The engine holds the amounts of the period
//-- that is accumulating now and the store mirrors them into the ring's
//-- newest row every minute, which is why an amount priced wrongly cannot be
//-- repaired by editing that row. Thread-safe: the store task and the console
//-- task call it while the pricing task writes.
bool loggerTariffsPricingSetOpenBucketAmount(loggerMeterRing_t ring, uint64_t key,
                                             loggerStorePeriodAmountKind_t kind, double euro);

//-- --------------------------------------------------------------------------
//-- Auxiliary billing layer (pricing.aux)
//-- --------------------------------------------------------------------------

//-- One period's record of the auxiliary billing layer: the measurement
//-- coverage and watermarks, the estimated flag, the recurring charge
//-- accrual of the period (the fixed charges the pricing engine accrued
//-- over it) and the currency it priced in, plus the autumn repeated-hour
//-- breakdown of hour periods (the second occurrence's UTC hour, coverage
//-- and amounts; the first occurrence's totals are the record totals minus
//-- these). The records live in versioned auxiliary storage on the meter
//-- store volume (pricing.aux, checksummed and atomically replaced), so
//-- the coverage and the accruals survive a reboot and stay available for
//-- invoice reconciliation independently of the short ring retention. The
//-- web layer reads them through loggerTariffsPricingGetAux to extend the
//-- period graphs with rates and coverage metadata.
typedef struct
{
  uint8_t ring;                 //-- 0 hours, 1 days, 2 months
  uint8_t flags;                //-- bit 0: estimated, bit 1: repeated-hour breakdown
  char currency[4];             //-- ISO 4217 code as written, empty when unknown
  uint32_t key;                 //-- century-stripped period key
  uint32_t coveredSec;          //-- seconds inside the period with a reading
  uint32_t firstUnix;           //-- UTC seconds of the first priced slice
  uint32_t lastUnix;            //-- UTC seconds of the last priced slice
  float chargeAccrualEuro;      //-- recurring charge accrual of the period
  uint32_t dupSecondStartUnix;  //-- UTC hour of the second occurrence (0: none)
  uint32_t dupSecondCoveredSec; //-- coverage of the second occurrence
  float dupSecondImportEuro;    //-- import amount of the second occurrence
  float dupSecondExportEuro;    //-- export amount of the second occurrence
  float dupSecondGasEuro;       //-- gas amount of the second occurrence
} loggerPricingAuxRecord;

//-- Copies the auxiliary record of one ring period (false when the
//-- auxiliary layer holds none for the key, e.g. a period priced before
//-- the layer existed or a period the storage never closed). Thread-safe:
//-- the web and store tasks read while the pricing task writes.
bool loggerTariffsPricingGetAux(loggerMeterRing_t ring, uint64_t key, loggerPricingAuxRecord* out);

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

//-- Asks the pricing worker to swap in the energyContract.ini as it stands
//-- now: the swap happens at the next reading-queue drain, so every
//-- reading queued before the save was already priced against the model it
//-- arrived under (the per-slice resolution is by measurement time, so a
//-- revision that starts at the save instant never rewrites earlier
//-- history). Call after a successful contract save or seed; the worker
//-- reloads the file, installs it and re-stamps the activation state.
void loggerTariffsPricingRequestReload(void);

#endif //-- LOGGER_PRICING_H