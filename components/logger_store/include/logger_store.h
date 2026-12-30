//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store.h - hour, day and month smart meter ring file store
//-- Date: 2026-12-12 · Build: 18
//--
//-- Three fixed-capacity ring files land on the LittleFS storage partition,
//-- written through mrwheel's ring_file_store component: the hours ring
//-- (file type "YYMMDDhh", key "YYMMDDhh"), the days ring (file type
//-- "YYMMDD", key "YYMMDD") and the months ring (file type "YYMM", key
//-- "YYMM"). All three are opened buffered with a one-record staging
//-- buffer; the store task synchronizes the three files together at least
//-- once per configured rfs synchronisation interval (the one-minute
//-- snapshots of the same period coalesce in the staging buffers, so only
//-- the synchronisation touches storage). The component prepends its two automatic key fields
//-- (timeStamp and the period usedKey) to every record, so the caller's
//-- payload struct carries only the measurements.
//--
//-- The console's populate command imports historical periods from a
//-- semicolon separated csv file on the volume (the import files are
//-- shipped to the volume root by the storage partition image built from
//-- the project's storageImage/ folder) into one ring through
//-- ringFileEdit(). The current English columns carry period consumption and
//-- yield, not cumulative readings: the newest row is anchored to the latest
//-- accepted telegram and older readings are rebuilt newest to oldest. Legacy
//-- OBIS cumulative files remain readable. Missing ti, te, tg and nc values
//-- are computed from the stored settings (average tariffs and the prorated
//-- network and transport month amount).
//--
//-- The SPA's Edit view reads and revises one ring through the editor API:
//-- loggerStoreEditorSnapshot() hands the retained records newest first
//-- (the ring's own bucket order kept even when keys are corrupt) with a
//-- content pin per row, the expected calendar key per position and a
//-- repair preview, and loggerStoreApplyRingEdits() applies one Save as a
//-- single transaction: the whole ring is rebuilt into a journal file,
//-- verified and published through a rename swap, so a failed or
//-- power-interrupted Save yields either the complete old ring or the
//-- complete new one (startup recovery resolves any unfinished swap before
//-- the rings open). The newest record — the open period the logger
//-- rewrites with every snapshot — is always locked: shown, never edited.
//-- ==========================================================================

#ifndef LOGGER_STORE_H
#define LOGGER_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

//-- --------------------------------------------------------------------------
//-- The three meter rings
//-- --------------------------------------------------------------------------

//-- One ring per aggregation period, ordered from the finest to the
//-- coarsest period.
typedef enum
{
  LOGGER_RING_HOURS = 0, //-- file type "YYMMDDhh", key "YYMMDDhh"
  LOGGER_RING_DAYS,      //-- file type "YYMMDD",   key "YYMMDD"
  LOGGER_RING_MONTHS,    //-- file type "YYMM",     key "YYMM"
  LOGGER_RING_COUNT
} loggerMeterRing_t;

//-- Lowercase selector name of a ring ("hours", "days" or "months"), the
//-- spelling the console and the SPA use. Index out of range: "unknown".
const char* loggerStoreRingName(loggerMeterRing_t ring);

//-- Maps a selector name back to its ring, case-insensitively. "month" is
//-- accepted as a synonym of "months". False (handle untouched) for NULL,
//-- the empty string and any other name.
bool loggerStoreRingFromName(const char* name, loggerMeterRing_t* outRing);

//-- --------------------------------------------------------------------------
//-- Stored period record (ring_file_store payload)
//-- --------------------------------------------------------------------------

//-- Meter counters of the most recently accepted telegram, in the units the
//-- P1 telegram publishes them (kWh and m³). The tariff amounts come from
//-- the registered tariff calculator (the tariff component's calculator
//-- values them with the dynamic tariff table and the manual prices, and
//-- picks the tariff 1 or tariff 2 price through the meter's tariff
//-- indicator 0-0:96.14.0); without a registered calculator they stay
//-- fictional billing figures: a random few cents per amount. The amounts
//-- follow the direction of the energy: the import amount is what the used
//-- energy costs, the export amount what the delivered-back energy earns
//-- (a credit), the gas amount what the consumed gas costs. The struct is
//-- stored as raw bytes: pointer-free fixed-width fields only, and any
//-- layout change rebuilds the ring files empty (the retained records of the
//-- old layout cannot be read back). The key fields are
//-- added by the ring_file_store component and are never part of this
//-- struct.
typedef struct
{
  float energyDeliveredTariff1Kwh;
  float energyDeliveredTariff2Kwh;
  float energyReturnedTariff1Kwh;
  float energyReturnedTariff2Kwh;
  float gasDeliveredM3;
  float tariffAmountImportEuro;
  float tariffAmountExportEuro;
  float tariffAmountGasEuro;

  //-- Fixed monthly network and transport amount (Settings, "Network &
  //-- transport costs (month)") as it was configured when this record was
  //-- written, prorated by real time to the ring's period (mktime resolves
  //-- leap years and the 23/25 hour daylight-saving days): the months ring
  //-- stores the full month amount, the days and hours rings the period's
  //-- actual share of the month. The Months view's Costs table prints this
  //-- stored figure as its Netw. column; populate fills it from the stored
  //-- settings when the import file carries no nc column (or a blank value).
  float networkCostsEuro;
} loggerMeterRecord;

//-- --------------------------------------------------------------------------
//-- Pricing hooks
//-- --------------------------------------------------------------------------

//-- The three period amounts of one ring period in EUR: the used energy
//-- against the import prices, the delivered-back energy against the export
//-- prices and the gas against the gas price. Positive amounts: an export
//-- credit stays a credit (the views subtract it), the grid costs are a
//-- separate record field and never mix in here.
typedef struct
{
  double importEuro;
  double exportEuro;
  double gasEuro;
  bool setFixedCosts; //-- replace nc with fixedCostsEuro (not an addition)
  double fixedCostsEuro;
  bool setGasCounter; //-- replace the row's gas counter; never creates a row
  double gasCounterM3;
  //-- Electricity counters to replace (bit 0 import T1, 1 import T2, 2 export
  //-- T1, 3 export T2); a missing row is created.
  uint8_t electricMask;
  double electricKwh[4];
} loggerStorePeriodAmounts;

//-- Which of the three period amounts one operation names. The open-period
//-- correction replaces a single amount and leaves the other two as they
//-- are, so the kind travels with the operation instead of a whole struct.
typedef enum
{
  LOGGER_STORE_AMOUNT_IMPORT = 0,
  LOGGER_STORE_AMOUNT_EXPORT,
  LOGGER_STORE_AMOUNT_GAS,
  LOGGER_STORE_AMOUNT_COUNT
} loggerStorePeriodAmountKind_t;

//-- One pricing bucket of one ring: the period it accumulates, its three
//-- amounts, the quantities that produced them, the measurement coverage
//-- (the seconds inside the period with a priced reading) and the estimated
//-- flag (set when a delta was allocated proportionally over a gap longer
//-- than the estimated threshold instead of being read at a boundary).
//-- The autumn repeated-hour breakdown (hours ring only) rides along: the
//-- UTC hour the bucket's first slice fell in and the second occurrence's
//-- totals. The RFS row merges both occurrences into the one local hour
//-- bucket; the pricing auxiliary layer persists this breakdown.
typedef struct
{
  uint64_t key;                     //-- period key the bucket accumulates
  loggerStorePeriodAmounts amounts; //-- not yet written to the ring row
  double importWh;                  //-- used energy inside the period
  double exportWh;                  //-- delivered-back energy inside the period
  double gasMilliM3;                //-- gas inside the period
  uint64_t coveredSec;              //-- seconds inside the period with a reading
  uint64_t firstUnix;               //-- UTC seconds of the first priced slice
  uint64_t lastUnix;                //-- UTC seconds of the last priced slice
  bool estimated;                   //-- a proportional allocation was needed
  uint8_t priceFlags;               //-- LOGGER_PRICING_AUX_UNPRICED / _DYNAMIC
  uint64_t firstUtcHourUnix;        //-- UTC hour of the first slice (0: unset)
  uint64_t dupSecondStartUnix;      //-- UTC hour of the second occurrence (0: none)
  uint64_t dupSecondCoveredSec;     //-- coverage of the second occurrence
  double dupSecondImportEuro;       //-- import amount of the second occurrence
  double dupSecondExportEuro;       //-- export amount of the second occurrence
  double dupSecondGasEuro;          //-- gas amount of the second occurrence
} loggerStorePeriodBucket;

//-- The pricing interface the store task uses. The engine itself lives in
//-- the tariffs component (it owns the tariff table and the manual
//-- fallback prices); the store reaches it through these registered
//-- function pointers so the components keep their dependency direction.
//-- The pointer is read per snapshot.
typedef struct
{
  //-- Prices the queued readings; runs on the store task, without the amend
  //-- lock held.
  void (*drain)(void);

  //-- Copies the open bucket of one ring's period (false when no bucket is
  //-- open for that key yet). Its amounts are what the row does not hold yet:
  //-- the store adds them to the stored amounts.
  bool (*getOpenPeriod)(loggerMeterRing_t ring, uint64_t ringKey, loggerStorePeriodBucket* out);

  //-- Takes the amounts the store has written out of the open bucket.
  void (*consumeOpenPeriod)(loggerMeterRing_t ring, uint64_t ringKey,
                            const loggerStorePeriodAmounts* written);

  //-- Drops one pending amount after the operator replaced it in the row.
  void (*discardOpenAmount)(loggerMeterRing_t ring, uint64_t ringKey,
                            loggerStorePeriodAmountKind_t kind);

  //-- The open period's accrued fixed costs (NAN: leave the row's nc).
  //-- False: the row keeps its nc. Amend lock held.
  bool (*getOpenFixedCosts)(loggerMeterRing_t ring, uint64_t ringKey, double* outEuro);

  //-- The fixed costs of a whole period for an imported row without nc.
  bool (*periodFixedCosts)(loggerMeterRing_t ring, uint64_t ringKey, double* outEuro);

  //-- The import, export and gas price at the start of a period, for imported
  //-- rows without amounts. False when one of them is unavailable (NAN).
  bool (*periodRates)(loggerMeterRing_t ring, uint64_t ringKey, float rates[3]);

  //-- Marks a period whose imported amounts were derived (estimated) or had no
  //-- price for part of the use (unpriced).
  void (*markImported)(loggerMeterRing_t ring, uint64_t ringKey, bool unpriced);

  //-- The ring is about to commit its staged rows.
  void (*beforeSync)(loggerMeterRing_t ring);
} loggerStorePricingHooks;

//-- Registers (or with NULL, unregisters) the pricing hooks used for every
//-- snapshot from now on. Called once at boot, before or after the store
//-- task starts.
void loggerStoreSetPricingHooks(const loggerStorePricingHooks* hooks);

//-- Wakes the store task to drain the pricing engine; no snapshot by itself.
void loggerStoreWake(void);

//-- The ring lock of the pricing engine's amendments (false before the store
//-- started). Take it before the engine's own lock.
bool loggerStoreAmendLock(void);
void loggerStoreAmendUnlock(void);

//-- Adds amounts to the row of a finished period (century-stripped key),
//-- creating the row when the ring has none. The caller holds the amend lock.
esp_err_t loggerStoreAmendPeriod(loggerMeterRing_t ring, uint64_t ringKey,
                                 const loggerStorePeriodAmounts* delta);

//-- The nc of a period's row; ESP_ERR_NOT_FOUND when it has none. The caller
//-- holds the amend lock.
esp_err_t loggerStoreReadPeriodFixedCosts(loggerMeterRing_t ring, uint64_t ringKey,
                                          double* outEuro);

//-- --------------------------------------------------------------------------
//-- Operations
//-- --------------------------------------------------------------------------

//-- Starts the store task: it mounts the LittleFS storage partition,
//-- removes the ring file of the retired minute store, creates the three
//-- ring files on first boot (or reopens the retained ones after that),
//-- refreshes the current hour, day and month record every minute with the
//-- latest counters and synchronizes all three files at least once per
//-- configured rfs synchronisation interval.
//-- Returns ESP_ERR_NO_MEM when the task could not be created; storage
//-- problems are reported on the console by the task itself.
esp_err_t loggerStoreInit(void);

//-- Requests an immediate synchronisation of all three ring files (the
//-- console's sync command): the store task is woken from its minute sleep,
//-- takes one more snapshot and commits all rings at once, restarting the
//-- configured rfs synchronisation interval from this moment. False when the
//-- store task is not running (the volume or the rings are not open).
bool loggerStoreRequestSync(void);

//-- Requests an immediate synchronisation like loggerStoreRequestSync() and
//-- waits (bounded by timeoutMs) until the store task has actually committed
//-- all three ring files: true when the commit completed within the timeout,
//-- false when the store task is not running or the wait timed out. The
//-- console's restart uses this so the staged records reach storage before
//-- the reboot tears the stack down.
bool loggerStoreRequestSyncAndWait(uint32_t timeoutMs);

//-- Like loggerStoreRequestSyncAndWait() but scoped to one ring file: the
//-- store task commits that ring's staged records now (the other rings keep
//-- their own interval) and the answer arrives when that commit completed.
//-- The SPA's [Sync] action walks the three rings one by one behind a popup
//-- per file; false when the ring is unknown, the store task is not running
//-- or the wait timed out.
bool loggerStoreSyncRingAndWait(loggerMeterRing_t ring, uint32_t timeoutMs);

//-- Replaces one amount of the open period of one ring with the given value
//-- (the console's bucketfix command): the editor locks that row. The value
//-- replaces the amount in the ring row, the pricing engine drops what it had
//-- pending for it, and the rings are committed. Returns ESP_OK on success,
//-- ESP_ERR_INVALID_ARG for an invalid ring, amount kind or value,
//-- ESP_ERR_NOT_SUPPORTED while no pricing engine is registered,
//-- ESP_ERR_INVALID_STATE while the clock is not synchronised or the store or
//-- ring is not available, ESP_ERR_NOT_FOUND when the period has no row and
//-- ESP_FAIL when the commit did not complete.
esp_err_t loggerStoreSetOpenPeriodAmount(loggerMeterRing_t ring, loggerStorePeriodAmountKind_t kind,
                                         double euro);

//-- Visitor for the newest-first ring walk: called once per retained record,
//-- newest period first, with the wall-clock period key without the
//-- component's century digits (hours "YYMMDDhh", days "YYMMDD", months
//-- "YYMM") and a pointer to the stored payload. The callback runs on the
//-- calling task; returning false stops the walk early.
typedef bool (*loggerStoreRecordVisitor)(uint64_t key, const loggerMeterRecord* record,
                                         void* userData);

//-- Walks one ring from the newest retained record to the oldest, handing
//-- every record to the visitor. Safe from any task (the store task
//-- included): ring_file_store serialises the operations on the shared
//-- handle and every traversal runs on its own cursor. Returns
//-- ESP_ERR_INVALID_ARG for an invalid ring, ESP_ERR_INVALID_STATE while
//-- the store is not running, another error when the walk could not
//-- complete, and ESP_OK otherwise (an empty ring simply never calls the
//-- visitor).
esp_err_t loggerStoreListRecords(loggerMeterRing_t ring, loggerStoreRecordVisitor visitor,
                                 void* userData);

//-- --------------------------------------------------------------------------
//-- RFS history editor (the SPA's Edit view)
//-- --------------------------------------------------------------------------

//-- The five cumulative meter channels of a record, in payload order. A
//-- consumption edit names the channel it edits; the resulting older
//-- reading lands in the same channel of the immediately older row.
#define LOGGER_STORE_EDITOR_CHANNELS 5u
#define LOGGER_STORE_EDITOR_AMOUNTS 3u

//-- One row of the editor snapshot: one retained record in logical (ring)
//-- order, newest first, with everything the Edit view needs to render and
//-- pin it. The keys and the checksum pin the row: a Save carries them back
//-- and the store refuses the whole edit when any pinned row changed since
//-- the snapshot. locked marks the row the logger still owns (the newest
//-- record, the one of the open period): its amounts stay read-only, while a
//-- consumption edit may use it as the anchor for the older record. The
//-- oldest row has no older baseline, so its consumption inputs stay
//-- unavailable (the view decides that from its position). keyOk reports a
//-- stored period key the ring's schema accepts; when the key differs from
//-- the expected sequence
//-- (or is not acceptable at all), keyRepair previews the replacement the
//-- Save would write in keyProblem's words.
typedef struct
{
  uint64_t key;             //-- wall-clock period key as stored ("YYMMDDhh"...)
  uint64_t timeStamp;       //-- full stored timestamp (century digits included)
  uint32_t checksum;        //-- content pin of the stored record
  loggerMeterRecord record; //-- the stored payload
  bool staged;              //-- still in the one-record staging buffer
  bool locked;              //-- newest / open-period record: never editable
  bool keyOk;               //-- stored key legal for this ring's schema
  bool keyRepair;           //-- key differs from the expected sequence
  uint64_t expectedKey;     //-- proposed replacement key (when keyRepair)
  char keyProblem[96];      //-- what is wrong with the key, empty when fine
} loggerStoreEditorRecord;

//-- Snapshot facts beside the rows: the ring's capacity and retained count,
//-- the key the device clock currently names for this ring (0 while the
//-- clock never synchronised) and the anchor verdict. anchorOk says the
//-- newest-period anchor could be trusted and the expected sequence built;
//-- when false the anchorProblem names why, key repairs stay blocked and a
//-- Save can only land when no row needs one.
typedef struct
{
  uint32_t capacity;      //-- ring capacity from the file header
  uint32_t count;         //-- retained records, staging buffer included
  bool storeRunning;      //-- the store task has the ring open
  bool clockSynced;       //-- the device wall clock is usable
  uint64_t openPeriodKey; //-- key of the period the clock names now (0 unknown)
  bool anchorOk;          //-- expected sequence could be derived
  char anchorProblem[96]; //-- why the anchor is untrusted, empty when ok
} loggerStoreEditorMeta;

//-- One row's edit of a Save, by position in the snapshot (index 0 is the
//-- newest row the snapshot handed). The row's checksum (and, for a
//-- consumption edit, the checksum of the immediately older row whose
//-- reading the edit rewrites) must still match storage, else the whole
//-- Save is refused as stale. A consumption edit names the entered use of
//-- the channel for this row; the store derives reading(older) =
//-- reading(this) − use from the draft readings. The SPA calculates an amount
//-- from the edited consumption and unit rate before sending it; an amount
//-- edit then sets the stored period amount (import, export or gas EUR) as it
//-- stands — the store never reprices it. At most one edit per channel per row;
//-- duplicates are refused.
typedef struct
{
  uint32_t index;    //-- row position in the snapshot, newest first
  uint32_t checksum; //-- pin of the row as the snapshot showed it
  bool hasConsumption[LOGGER_STORE_EDITOR_CHANNELS];
  float consumption[LOGGER_STORE_EDITOR_CHANNELS];
  bool hasAmount[LOGGER_STORE_EDITOR_AMOUNTS];
  float amount[LOGGER_STORE_EDITOR_AMOUNTS];
} loggerStoreRowEdit;

//-- Upper bound of one Save request (rows per ring plus headroom; the
//-- largest ring holds 73 rows); a larger request is refused as oversized.
#define LOGGER_STORE_EDITOR_MAX_EDITS 80u

//-- Builds the editor snapshot of one ring on the calling task: the meta
//-- facts plus up to maxRecords rows in logical order, newest first
//-- (staging buffer included). The walk keeps the ring's own bucket order
//-- even when keys are corrupt: unlike loggerStoreListRecords it never
//-- drops a record over a key that does not decrease. Returns
//-- ESP_ERR_INVALID_ARG for a bad argument, ESP_ERR_INVALID_STATE while the
//-- store is not running (meta->storeRunning also reports it), and ESP_OK
//-- with the count filled. The rows carry no edit state: the view layers
//-- its drafts over these stored values.
esp_err_t loggerStoreEditorSnapshot(loggerMeterRing_t ring, loggerStoreEditorMeta* outMeta,
                                    loggerStoreEditorRecord* outRecords, uint32_t maxRecords,
                                    uint32_t* outCount);

//-- Applies one editor Save to one ring as a single transaction. The edits
//-- rebuild a draft over the stored records (explicit consumption edits
//-- applied newest to oldest per channel, amount edits stored verbatim),
//-- the expected key sequence repairs the period keys, and the complete
//-- candidate is validated on the server before anything is written. The
//-- ring is then replaced through a journal file and a rename swap, so a
//-- failed or power-interrupted Save yields either the complete old ring or
//-- the complete new one, and normal logging keeps running while the page
//-- stays open. outReason (optional) receives a one-line human explanation
//-- on failure. Returns ESP_ERR_INVALID_ARG for a bad request (unknown
//-- row, locked row, oldest-row consumption edit, duplicate edit target,
//-- oversized request, invalid value, failed validation), ESP_ERR_INVALID_STATE
//-- while the store is not running or another writer is active, an I/O
//-- error when the replacement could not be published, and ESP_OK when the
//-- new ring is durably in place (a Save that changes nothing answers ESP_OK
//-- without writing). force skips only the strictly descending reading
//-- check (the page's confirmed [Are you sure?] Save); every other rule —
//-- pins, bounds, locked rows, keys — still applies.
esp_err_t loggerStoreApplyRingEdits(loggerMeterRing_t ring, const loggerStoreRowEdit* edits,
                                    uint32_t editCount, uint32_t snapshotCount,
                                    uint64_t snapshotNewestKey, bool force, char* outReason,
                                    size_t reasonSize);

//-- --------------------------------------------------------------------------
//-- Populate import
//-- --------------------------------------------------------------------------

//-- How a populate import treats the records the ring already holds.
typedef enum
{
  LOGGER_POPULATE_MERGE = 0, //-- keeps stored records and backfills every free
                             //-- slot of the retained window (the default)
  LOGGER_POPULATE_OVERWRITE, //-- replaces the ring with the file; any refused
                             //-- or rejected line fails the whole import
  LOGGER_POPULATE_UPDATE,    //-- only revises periods the ring already stores;
                             //-- keys it does not hold are refused
  LOGGER_POPULATE_COUNT
} loggerPopulateMode_t;

//-- Outcome counters of one populate import.
typedef struct
{
  uint32_t rowsRead;       //-- data lines seen after the header line
  uint32_t rowsRejected;   //-- malformed data lines (bad key, number or width)
  uint32_t bucketsWritten; //-- edits the ring file accepted (insert or update)
  uint32_t bucketsRefused; //-- edits the ring file refused (e.g. out of window)
  char firstError[96];     //-- first refusal or failure, empty when none
} loggerStoreImportResult;

//-- Imports one CSV or ringfile JSON file from the LittleFS volume into one
//-- meter ring (the console's populate command). The input format is selected
//-- by the .json suffix or a leading JSON object. CSV files start with the first non-blank
//-- line names the period key ("YYMMDDHH", "YYMMDD" or "YYMM") and the value
//-- columns. The current English quantity columns are Import T1, Import T2,
//-- Export T1, Export T2 and Gas consumption. They contain period consumption
//-- and yield, not cumulative meter readings. The newest row is anchored to
//-- the latest accepted telegram (waiting up to 60 seconds for one when none
//-- is retained), rows are sorted by period, and each older reading is derived
//-- as reading(older) = reading(newer) - consumption(newer) on the rounded
//-- millivalue grid. The oldest row is the baseline and carries zero quantity.
//-- Legacy OBIS cumulative files remain supported as a migration path. The
//-- amount rubrics ti, te, tg and nc are unchanged; blank amounts are valued
//-- from the entered consumption with the stored manual rates, and blank nc
//-- uses the prorated monthly network amount. Unknown or mixed column mappings
//-- are refused; the header rubric and every data key must match the selected
//-- ring. All five quantity columns must be present exactly once.
//-- MERGE backfills only missing periods and leaves existing periods unchanged;
//-- OVERWRITE replaces the ring, and UPDATE only revises stored periods. The
//-- import is written to a candidate ring and published in one swap. Malformed
//-- CSV, duplicate periods and invalid numbers are rejected before the first
//-- write. A storage failure, a rejected or refused row in OVERWRITE, or
//-- nothing but refusals leaves the live ring untouched and returns an error.
//-- So does an import without a valid data line in OVERWRITE.
//-- A ringfile JSON document is validated in full and its cumulative readings
//-- and stored amounts are written directly, without the CSV telegram anchor.
//-- The path is relative to the LittleFS mount point and may not climb out of
//-- the volume. Returns ESP_ERR_INVALID_ARG for invalid input, ESP_ERR_NOT_FOUND
//-- for a missing file, ESP_ERR_INVALID_STATE while the store is not running,
//-- ESP_ERR_TIMEOUT when no telegram anchor arrives, and ESP_OK when processed
//-- (per-line outcomes land in result).
esp_err_t loggerStorePopulateRing(loggerMeterRing_t ring, const char* relativePath,
                                  loggerPopulateMode_t mode, loggerStoreImportResult* result);

//-- Same consumption import with the value columns taken in the ring's own
//-- order instead of by their header names (the console asks the operator
//-- before importing a file whose column names are not the standard ones):
//-- column one feeds Import T1, two Import T2, three Export T1, four Export T2,
//-- five Gas consumption, six ti, seven te, eight tg and nine nc; columns past
//-- the ninth are ignored. The data lines still start with their period key
//-- and blank quantities land as 0.0. Same arguments, modes and return codes
//-- as loggerStorePopulateRing().
esp_err_t loggerStorePopulateRingByColumn(loggerMeterRing_t ring, const char* relativePath,
                                          loggerPopulateMode_t mode,
                                          loggerStoreImportResult* result);

//-- Imports a CSV document supplied in memory through the v3 API. The store
//-- writes it to a uniquely named temporary file on its own volume, runs the
//-- same populate path as the console and removes that file afterwards. The
//-- caller never supplies a filesystem path. The same mode, validation,
//-- latest-telegram anchor and result rules as loggerStorePopulateRing() apply.
esp_err_t loggerStorePopulateRingText(loggerMeterRing_t ring, const char* text, size_t length,
                                      loggerPopulateMode_t mode, loggerStoreImportResult* result);

//-- Imports a complete ringfile JSON document supplied in memory through the
//-- v3 API. The document uses the same schema and direct cumulative-reading
//-- rules as loggerStorePopulateRing() for .json files, with a 64 KiB bound.
//-- The caller never supplies a filesystem path; a temporary .json file is
//-- removed after the same populate path and mode handling has finished.
esp_err_t loggerStorePopulateRingJsonText(loggerMeterRing_t ring, const char* text, size_t length,
                                          loggerPopulateMode_t mode,
                                          loggerStoreImportResult* result);

//-- Reads the first header line of a volume csv file and reports whether its
//-- complete mapping is standard for the selected ring: the key rubric must
//-- match, all five quantity columns must be present exactly once, and unknown,
//-- mixed or duplicate mappings are non-standard. *outStandard receives the
//-- answer; a false answer lets the console offer its explicit positional
//-- override, which is still validated by the import. Empty columns never make
//-- a header non-standard by themselves. The path rules are those of
//-- loggerStorePopulateRing(). Returns ESP_ERR_INVALID_ARG for a missing
//-- argument, invalid ring or path, a header with NUL/truncation/overflow, or
//-- no header line; ESP_ERR_INVALID_STATE while the volume is not mounted;
//-- ESP_ERR_NOT_FOUND when the file cannot be opened; ESP_FAIL on a read error;
//-- and ESP_OK when the answer was made.
esp_err_t loggerStoreCsvHeaderStandard(loggerMeterRing_t ring, const char* relativePath,
                                       bool* outStandard);

//-- --------------------------------------------------------------------------
//-- Csv export (ring2csv)
//-- --------------------------------------------------------------------------

//-- Writes one meter ring back to the LittleFS volume as a semicolon
//-- separated csv file (the console's ring2csv command): the file lands at
//-- the volume root as "YYMMDDhhmm-<hours|days|months>.csv" (the export
//-- moment's wall-clock stamp plus the ring selector), carries the English
//-- header "YYMMDDHH;Import T1;Import T2;Export T1;Export T2;Gas consumption;
//-- ti;te;tg;nc" (the key rubric follows the selected ring) and one line per
//-- retained record, newest period first. Each quantity is the period's
//-- consumption or yield against the immediately older retained row, at three
//-- decimals; the oldest baseline row carries zero. The three tariff amounts
//-- and network costs remain at two decimals. The result re-imports through
//-- loggerStorePopulateRing() unchanged when the latest telegram is the same
//-- cumulative anchor (the import reads the key from every line, so order is
//-- free).
//-- outRecords (optional) receives the number of records written. Returns
//-- ESP_ERR_INVALID_ARG for an invalid ring, ESP_ERR_INVALID_STATE while the
//-- store is not running, an I/O error when the file could not be written
//-- and ESP_OK otherwise.
esp_err_t loggerStoreRingToCsv(loggerMeterRing_t ring, uint32_t* outRecords);

//-- Same export with a caller-chosen file name (the console's ring2csv asks
//-- for one): relativePath NULL keeps the default
//-- "YYMMDDhhmm-<name>.csv", stamped with the wall clock at export time,
//-- any other text names the file at the volume root. A missing ".csv" suffix
//-- is appended, and a name that is empty, too long or tries to climb out of
//-- the volume (a path separator or a "..") is refused with
//-- ESP_ERR_INVALID_ARG before anything is written. outFileName (optional)
//-- receives the final relative file name as written, so a caller can report
//-- exactly what landed on the volume.
esp_err_t loggerStoreRingToCsvNamed(loggerMeterRing_t ring, const char* relativePath,
                                    uint32_t* outRecords, char* outFileName,
                                    size_t outFileNameSize);

//-- Writer of one bounded CSV chunk. The callback runs after the ring snapshot
//-- has been released, so a slow network client never holds the store lock.
typedef esp_err_t (*loggerStoreCsvChunkWriter)(const char* data, size_t length, void* userData);

//-- Streams the API's oldest-first consumption CSV without building the whole
//-- document in memory. The ring walk takes a consistent snapshot in
//-- PSRAM-preferred memory, releases the access lock, and then calls writer
//-- with bounded chunks. outRecords receives the snapshot count on success.
esp_err_t loggerStoreRingCsvStream(loggerMeterRing_t ring, loggerStoreCsvChunkWriter writer,
                                   void* userData, uint32_t* outRecords);

//-- Same consumption csv content as the "YYMMDDhhmm-<hours|days|months>.csv"
//-- export file, built in memory instead of written to the volume. This is the
//-- legacy in-memory helper; the HTTP API uses loggerStoreRingCsvStream.
//-- Header line first, one line per retained record,
//-- oldest period first (the ring2csv volume file prints newest first; the
//-- import accepts either order), formatted otherwise exactly like the file. *outText receives a
//-- heap-allocated NUL-terminated buffer that the caller releases with
//-- free(); it stays NULL on failure. outRecords (optional) receives the
//-- number of records rendered. Returns ESP_ERR_INVALID_ARG for an invalid
//-- ring or a null outText, ESP_ERR_INVALID_STATE while the store is not
//-- running, ESP_ERR_NO_MEM when the buffer could not be built and another
//-- error when the walk could not complete.
esp_err_t loggerStoreRingToCsvText(loggerMeterRing_t ring, char** outText, uint32_t* outRecords);

//-- --------------------------------------------------------------------------
//-- Json export (ring2json)
//-- --------------------------------------------------------------------------

//-- Writes the exact ringfile JSON document returned by GET /api/v3/ringfile to
//-- the LittleFS volume as "YYMMDDhhmm-<hours|days|months>.json". The document
//-- contains the same cumulative readings, consumption deltas, amounts, row
//-- pins and snapshot metadata as the API response, newest period first.
//-- outRecords (optional) receives the number of records written.
esp_err_t loggerStoreRingToJson(loggerMeterRing_t ring, uint32_t* outRecords);

//-- Same export with a caller-chosen file name. A missing ".json" suffix is
//-- appended; empty, hidden, long and path-traversing names are refused. The
//-- final relative name is returned through outFileName when supplied.
esp_err_t loggerStoreRingToJsonNamed(loggerMeterRing_t ring, const char* relativePath,
                                     uint32_t* outRecords, char* outFileName,
                                     size_t outFileNameSize);

//-- Builds the same JSON document in memory for API clients and host-side
//-- round-trip checks. The caller releases the returned NUL-terminated buffer
//-- with free(); it remains NULL on failure.
esp_err_t loggerStoreRingToJsonText(loggerMeterRing_t ring, char** outText, uint32_t* outRecords);

//-- Visitor of the LittleFS volume scan: called once per entry of the
//-- volume root. "readable" reports whether the size could be read (stat);
//-- unreadable entries carry sizeBytes 0 and directories too report their
//-- name only. The callback runs on the calling task; returning false stops
//-- the scan early.
typedef bool (*loggerStoreFileVisitor)(const char* name, bool isDirectory, bool readable,
                                       uint32_t sizeBytes, void* userData);

//-- Scans the files on the mounted LittleFS volume (the console's store
//-- command listing). Returns ESP_ERR_INVALID_ARG for a null visitor,
//-- ESP_ERR_INVALID_STATE while the volume is not mounted, ESP_FAIL when
//-- the volume directory could not be opened and ESP_OK otherwise.
esp_err_t loggerStoreListFiles(loggerStoreFileVisitor visitor, void* userData);

//-- True when the volume file is one of the three live ring files the
//-- store task keeps open (hours.rfs, days.rfs, months.rfs) — a system
//-- file. littlefs refuses to unlink a live file (EBUSY), so the
//-- console's delete asks one more confirmation before it removes such
//-- a file through loggerStoreRemoveSystemFile(). The name may carry the
//-- mount point; the comparison is case-insensitive.
bool loggerStoreIsSystemFile(const char* fileName);

//-- Removes one live ring file on the operator's confirmed order (the
//-- console's system-file delete): the store task releases the handle,
//-- unlinks the ring file and its .rfs.lck lock file, then freezes write
//-- access to the ring for one minute — no snapshot, commit or reopen
//-- touches it in that window, so a replacement file can be uploaded
//-- over the SMB share. When the freeze expires the ring reopens with
//-- its retained records, or is created empty on the empty volume and
//-- reseeded from the next telegram. Blocks until the store task has
//-- answered (bounded at 75 s). Returns ESP_OK on success,
//-- ESP_ERR_NOT_FOUND when the name is no ring file,
//-- ESP_ERR_INVALID_STATE when the store is not running, the ring is not
//-- open or another store writer holds the locks, and ESP_ERR_TIMEOUT
//-- when the store task did not answer in time. outReason (optional)
//-- receives a human-readable failure detail.
esp_err_t loggerStoreRemoveSystemFile(const char* fileName, char* outReason, size_t reasonSize);

//-- Replaces one ring file with an uploaded complete copy (issue #93): the
//-- bytes are the whole ring file as another device's volume carries it,
//-- not row edits. The store task writes them beside the live file, opens
//-- and verifies them as a ring of this ring's schema, record size and
//-- capacity (walking every record, the component checks the per-record
//-- CRCs while reading), and only then publishes them through the same
//-- journal/backup rename dance an editor Save uses, so an interrupted
//-- upload leaves the old ring in place. The published ring reopens with
//-- its records; the open period continues from the next snapshot like any
//-- replaced ring. Blocks until the store task has answered (bounded at
//-- 90 s). Returns ESP_OK on success, ESP_ERR_INVALID_ARG for an empty,
//-- oversized or non-verifying file, ESP_ERR_INVALID_STATE when the store
//-- is not running, the ring is not open or another store writer holds the
//-- locks, and ESP_ERR_TIMEOUT when the store task did not answer in time.
//-- outRecords (optional) receives the record count of the published file;
//-- outReason (optional) receives a human-readable failure detail.
esp_err_t loggerStoreUploadRingFile(loggerMeterRing_t ring, const char* data, size_t length,
                                    uint32_t* outRecords, char* outReason, size_t reasonSize);

//-- VFS mount point of the LittleFS storage volume, published for the SMB
//-- network share (the component exposes an already mounted VFS path and
//-- the store task owns this mount). Returns the absolute mount point while
//-- the volume is mounted, and NULL before the store task mounted it or when
//-- the store stays disabled.
const char* loggerStoreMountPoint(void);

//-- Capacity statistics of the mounted LittleFS storage volume: total bytes
//-- and used bytes (the free space is the difference). Keeps the partition
//-- label private to this component. Returns false when the store is not
//-- running or the statistics could not be read; the outputs stay untouched
//-- in that case.
bool loggerStoreVolumeInfo(size_t* totalBytes, size_t* usedBytes);

//-- Rough LittleFS wear inputs for the settings view's lifetime estimates of
//-- the three configured per-ring rfs synchronisation intervals: the number
//-- of flash blocks on the volume, the number of block-sized writes one
//-- synchronisation of one ring is estimated to cause (staged slot images
//-- plus the file-system metadata they commit) and the program/erase cycle
//-- rating of one flash block. Every ring's estimate pairs its own interval
//-- with the per-ring write figure. The estimate is deliberately pessimistic
//-- (uniform wear over all blocks assumed); the SPA words it as an estimate.
//-- Returns false when the volume is not mounted; the outputs stay untouched
//-- in that case.
bool loggerStoreRfsWearInfo(uint32_t* totalBlocks, uint32_t* blockWritesPerSync,
                            uint32_t* flashWriteCycles);

#endif //-- LOGGER_STORE_H
