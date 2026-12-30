//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_contract.h - energyContract.ini billing contract model
//-- Date: 2026-12-07 · Build: 1
//--
//-- The authoritative contract source of the logger: energyContract.ini in
//-- the root of the meter store's LittleFS volume. The component owns the
//-- bounded INI parser, the validator, the writer and the revision model
//-- (schema version 1): [Contract] identity and defaults, [Revision.<id>]
//-- activation instants with one plan per channel, [Plan.<id>] the channel
//-- pricing mode, [Rate.<id>] unit prices and tax treatment, [Register.<id>]
//-- meter-register mappings, [Schedule.<id>] time-of-use rules, [Charge.<id>]
//-- and [Tier.<id>] dated charges and tiers, [Settlement.<id>] and
//-- [Demand.<id>] the optional invoice rules.
//--
//-- Validation is all-or-nothing: a document that fails any check is
//-- refused whole with a section, property and line number, and the active
//-- contract stays untouched. Unknown entries of a supported version are
//-- preserved for the writer and flagged as inactive extensions; unknown
//-- calculation rules requested by an enabled plan are rejected. The
//-- firmware prices only what it can price correctly — indexed and hybrid
//-- plans, holiday-specific schedules, netting and demand rules are
//-- rejected with an explicit reason until a future version supports them,
//-- and never priced as something else.
//--
//-- The activation state (the active revision, the activation watermark and
//-- the recovery state) lives beside the file in a small checksummed
//-- contract.state file on the same volume. Without a contract file only the
//-- dynamic feed prices.
//-- ==========================================================================

#ifndef LOGGER_CONTRACT_H
#define LOGGER_CONTRACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "esp_err.h"

//-- --------------------------------------------------------------------------
//-- Documented bounds (enforced by the parser and shown by the SPA)
//-- --------------------------------------------------------------------------

#define LOGGER_CONTRACT_FILE_MAX_BYTES (16u * 1024u) //-- largest accepted file
#define LOGGER_CONTRACT_LINE_MAX 160u                //-- longest accepted line
#define LOGGER_CONTRACT_ID_MAX 32u                   //-- object id length
#define LOGGER_CONTRACT_NAME_MAX 64u                 //-- contract/charge name
#define LOGGER_CONTRACT_TEXT_MAX 48u                 //-- free text fields
#define LOGGER_CONTRACT_SECTIONS_MAX 128u            //-- sections per file
#define LOGGER_CONTRACT_KEYS_PER_SECTION_MAX 32u     //-- keys per section
#define LOGGER_CONTRACT_UNKNOWN_MAX 64u              //-- preserved unknown entries
#define LOGGER_CONTRACT_REVISIONS_MAX 8u             //-- revisions per file
#define LOGGER_CONTRACT_PLANS_MAX 24u                //-- three per revision
#define LOGGER_CONTRACT_RATES_MAX 40u                //-- five per revision
#define LOGGER_CONTRACT_REGISTERS_MAX 32u            //-- four per revision
#define LOGGER_CONTRACT_SCHEDULES_MAX 16u            //-- schedule rules
#define LOGGER_CONTRACT_CHARGES_MAX 16u              //-- charge lines
#define LOGGER_CONTRACT_TIERS_MAX 8u                 //-- tier lines
#define LOGGER_CONTRACT_SETTLEMENTS_MAX 4u           //-- settlement rules
#define LOGGER_CONTRACT_DEMANDS_MAX 4u               //-- demand rules
#define LOGGER_CONTRACT_LIST_MAX 8u                  //-- ids in one list field

//-- --------------------------------------------------------------------------
//-- Enumerations (the accepted value sets of the schema)
//-- --------------------------------------------------------------------------

typedef enum
{
  LOGGER_CONTRACT_CHANNEL_IMPORT = 0,
  LOGGER_CONTRACT_CHANNEL_EXPORT,
  LOGGER_CONTRACT_CHANNEL_GAS,
} loggerContractChannel_t;

typedef enum
{
  LOGGER_CONTRACT_MODE_FIXED = 0, //-- one rate for the whole channel
  LOGGER_CONTRACT_MODE_REGISTER,  //-- per-register rates (dual tariff)
  LOGGER_CONTRACT_MODE_SCHEDULE,  //-- scheduled time-of-use rules
  LOGGER_CONTRACT_MODE_DYNAMIC,   //-- the legacy tariff feed intervals
} loggerContractPlanMode_t;

typedef enum
{
  LOGGER_CONTRACT_UNIT_KWH = 0,
  LOGGER_CONTRACT_UNIT_MWH,
  LOGGER_CONTRACT_UNIT_M3,
  LOGGER_CONTRACT_UNIT_THERM,
} loggerContractUnit_t;

typedef enum
{
  LOGGER_CONTRACT_BASIS_MARKET = 0, //-- wholesale base price
  LOGGER_CONTRACT_BASIS_RETAIL,     //-- retail subtotal (ex tax)
  LOGGER_CONTRACT_BASIS_GROSS,      //-- final gross payable rate
} loggerContractPriceBasis_t;

typedef enum
{
  LOGGER_CONTRACT_TAX_ADD = 0, //-- add the tax to the net amount
  LOGGER_CONTRACT_TAX_GROSS,   //-- the amount already is gross
  LOGGER_CONTRACT_TAX_ZERO,    //-- zero-rated line
  LOGGER_CONTRACT_TAX_EXEMPT,  //-- outside the taxable base
} loggerContractTaxTreatment_t;

typedef enum
{
  LOGGER_CONTRACT_CHARGE_UNIT = 0,   //-- per-unit charge or credit
  LOGGER_CONTRACT_CHARGE_RECURRING,  //-- recurring amount per period
  LOGGER_CONTRACT_CHARGE_LEVY,       //-- percentage levy on a subtotal
  LOGGER_CONTRACT_CHARGE_ADJUSTMENT, //-- invoice adjustment or advance
} loggerContractChargeBasis_t;

typedef enum
{
  LOGGER_CONTRACT_CATEGORY_VARIABLE_SUPPLY = 0,
  LOGGER_CONTRACT_CATEGORY_FIXED_SUPPLY,
  LOGGER_CONTRACT_CATEGORY_NETWORK,
  LOGGER_CONTRACT_CATEGORY_TAX,
  LOGGER_CONTRACT_CATEGORY_EXPORT_FEE,
  LOGGER_CONTRACT_CATEGORY_CREDIT,
  LOGGER_CONTRACT_CATEGORY_INVOICE_ADJUSTMENT,
} loggerContractChargeCategory_t;

typedef enum
{
  LOGGER_CONTRACT_PERIOD_DAY = 0,
  LOGGER_CONTRACT_PERIOD_MONTH,
  LOGGER_CONTRACT_PERIOD_YEAR,
  LOGGER_CONTRACT_PERIOD_INVOICE,
} loggerContractChargePeriod_t;

typedef enum
{
  LOGGER_CONTRACT_PRORATE_ELAPSED = 0, //-- by actual elapsed time
  LOGGER_CONTRACT_PRORATE_DAYS,        //-- by calendar days
  LOGGER_CONTRACT_PRORATE_PERIODS,     //-- by complete billing periods
} loggerContractProration_t;

typedef enum
{
  LOGGER_CONTRACT_TIER_MARGINAL = 0, //-- marginal prices within each tier
  LOGGER_CONTRACT_TIER_WHOLE_PERIOD, //-- one charge on the total quantity
} loggerContractTierMethod_t;

typedef enum
{
  LOGGER_CONTRACT_MISSING_PENDING = 0, //-- keep the amount pending
  LOGGER_CONTRACT_MISSING_FALLBACK,    //-- fallback rate, marked estimated
} loggerContractMissingPolicy_t;

//-- The price components a rate can declare already included (so the engine
//-- adds them exactly once): supplier markup, network fees, energy tax, VAT.
#define LOGGER_CONTRACT_COMPONENT_MARKUP (1u << 0)
#define LOGGER_CONTRACT_COMPONENT_NETWORK (1u << 1)
#define LOGGER_CONTRACT_COMPONENT_ENERGY_TAX (1u << 2)
#define LOGGER_CONTRACT_COMPONENT_VAT (1u << 3)

//-- --------------------------------------------------------------------------
//-- The model
//-- --------------------------------------------------------------------------

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  char registerId[16]; //-- the OBIS code of the meter register
  char rateId[LOGGER_CONTRACT_ID_MAX];
} loggerContractRegisterMap;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  char rateId[LOGGER_CONTRACT_ID_MAX];
  uint8_t weekdays;       //-- bit 0 Monday .. bit 6 Sunday
  char localStartTime[6]; //-- "HH:MM", inclusive
  char localEndTime[6];   //-- "HH:MM", exclusive (spans midnight)
  char holidayCalendar[LOGGER_CONTRACT_TEXT_MAX];
  uint8_t holidayMode;   //-- 0 any day, 1 holidays, 2 other days, 3 both
  uint16_t rulePriority; //-- higher wins; equal overlaps are errors
} loggerContractSchedule;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  bool hasUnitRate;
  double unitRate;
  loggerContractUnit_t rateUnit;
  loggerContractPriceBasis_t priceBasis;
  char priceSource[LOGGER_CONTRACT_TEXT_MAX];
  uint16_t includedComponents; //-- LOGGER_CONTRACT_COMPONENT_* bits
  bool hasIndexMultiplier;
  double indexMultiplier;
  bool hasIndexOffset;
  double indexOffset;
  bool hasRateFloor;
  double rateFloor;
  bool hasRateCap;
  double rateCap;
  uint8_t capStage; //-- 0 index, 1 retail subtotal, 2 final gross
  bool hasVatOverride;
  double vatPercentOverride;
  bool hasIncludedVat;
  double includedVatPercent;
  loggerContractTaxTreatment_t taxTreatment;
} loggerContractRate;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  loggerContractChannel_t channel;
  loggerContractPlanMode_t pricingMode;
  char registerIds[LOGGER_CONTRACT_LIST_MAX][LOGGER_CONTRACT_ID_MAX];
  uint8_t registerCount;
  char rateId[LOGGER_CONTRACT_ID_MAX]; //-- fixed mode: the one rate
  char scheduleIds[LOGGER_CONTRACT_LIST_MAX][LOGGER_CONTRACT_ID_MAX];
  uint8_t scheduleCount;
  uint16_t settlementIntervalMinutes; //-- 0: the feed's own resolution
  char intervalAnchor[LOGGER_CONTRACT_TEXT_MAX];
  char sourceIntervalMapping[LOGGER_CONTRACT_TEXT_MAX];
  bool hasGasDayStart;
  uint8_t gasDayStartHour; //-- local hour, 0..23
  loggerContractUnit_t gasBillingUnit;
  bool hasGasCorrection;
  double gasVolumeCorrectionFactor;
  bool hasGasEnergyPerM3;
  double gasEnergyPerCorrectedM3;
  loggerContractMissingPolicy_t missingPricePolicy;
  bool hasFallbackUnitRate;
  double fallbackUnitRate;
  loggerContractMissingPolicy_t missingMeasurementPolicy;
} loggerContractPlan;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  char chargeName[LOGGER_CONTRACT_NAME_MAX];
  loggerContractChargeCategory_t category;
  loggerContractChannel_t channel;
  loggerContractChargeBasis_t basis;
  bool hasAmount;
  double amount;             //-- signed: + raises, - lowers
  loggerContractUnit_t unit; //-- unit charges: the quantity unit
  loggerContractChargePeriod_t period;
  loggerContractProration_t proration;
  uint16_t taxableComponents; //-- levy: the taxed subtotal's bits
  bool hasLevyPercent;
  double levyPercent;
  loggerContractTaxTreatment_t taxTreatment;
  bool hasVatOverride;
  double vatPercentOverride;
  bool hasEffectiveFrom;
  int64_t effectiveFromUnix; //-- resolved at validation
  bool hasEffectiveUntil;
  int64_t effectiveUntilUnix;
} loggerContractCharge;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  loggerContractChannel_t channel;
  bool hasTierStart;
  double tierStart;
  bool hasTierEnd;
  double tierEnd;
  bool hasTierRate;
  double tierRate;
  loggerContractTierMethod_t tierMethod;
  loggerContractChargePeriod_t tierPeriod;
  loggerContractUnit_t unit;
} loggerContractTier;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  uint8_t nettingMode; //-- 0 none; >0 rejected by the engine
  loggerContractChargePeriod_t nettingPeriod;
  uint8_t nettingOrder;
  uint8_t nettingRateMethod;
  bool hasSurplusExportRate;
  double surplusExportRate;
  uint8_t exportFeeRule;  //-- 0 none, 1 per unit, 2 recurring, 3 threshold
  uint8_t exportFeeBasis; //-- 0 gross export, 1 surplus export
  bool hasExportFeeAmount;
  double exportFeeAmount;
} loggerContractSettlement;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  uint16_t demandWindowMinutes;
  uint8_t demandSelection;
  bool hasMinimumDemandKw;
  double minimumDemandKw;
} loggerContractDemand;

typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  bool hasEffectiveFrom;
  char effectiveFromText[20]; //-- "YYYY-MM-DD HH:mm" as written
  int64_t effectiveFromUnix;  //-- resolved UTC instant at validation
  bool hasEffectiveOffset;
  int16_t effectiveOffsetMinutes; //-- UTC offset for an ambiguous local time
  char importPlan[LOGGER_CONTRACT_ID_MAX];
  char exportPlan[LOGGER_CONTRACT_ID_MAX];
  char gasPlan[LOGGER_CONTRACT_ID_MAX];
  char chargeIds[LOGGER_CONTRACT_LIST_MAX][LOGGER_CONTRACT_ID_MAX];
  uint8_t chargeCount;
  bool removed; //-- coverage tombstone of a deleted revision
} loggerContractRevision;

//-- One preserved unknown entry of a supported version: written back under
//-- its section with an inactive-extension flag.
typedef struct
{
  char section[LOGGER_CONTRACT_ID_MAX + 12];
  char key[LOGGER_CONTRACT_TEXT_MAX];
  char value[LOGGER_CONTRACT_TEXT_MAX];
} loggerContractUnknown;

typedef struct
{
  uint16_t schemaVersion;
  char contractName[LOGGER_CONTRACT_NAME_MAX];
  char contractCurrency[4]; //-- ISO code, "EUR" default
  char billingTimeZone[LOGGER_CONTRACT_TEXT_MAX];
  bool hasDefaultVat;
  double defaultVatPercent;
  bool hasCurrencyDecimals;
  uint8_t currencyDecimals;
  uint8_t roundingStage; //-- 0 per line, 1 at invoice total
  uint8_t roundingMode;  //-- 0 half up, 1 half even
  char invoicePeriod[LOGGER_CONTRACT_TEXT_MAX];
  char invoiceAnchor[LOGGER_CONTRACT_TEXT_MAX];

  loggerContractRevision revisions[LOGGER_CONTRACT_REVISIONS_MAX];
  uint8_t revisionCount;
  loggerContractPlan plans[LOGGER_CONTRACT_PLANS_MAX];
  uint8_t planCount;
  loggerContractRate rates[LOGGER_CONTRACT_RATES_MAX];
  uint8_t rateCount;
  loggerContractRegisterMap registers[LOGGER_CONTRACT_REGISTERS_MAX];
  uint8_t registerCount;
  loggerContractSchedule schedules[LOGGER_CONTRACT_SCHEDULES_MAX];
  uint8_t scheduleCount;
  loggerContractCharge charges[LOGGER_CONTRACT_CHARGES_MAX];
  uint8_t chargeCount;
  loggerContractTier tiers[LOGGER_CONTRACT_TIERS_MAX];
  uint8_t tierCount;
  loggerContractSettlement settlements[LOGGER_CONTRACT_SETTLEMENTS_MAX];
  uint8_t settlementCount;
  loggerContractDemand demands[LOGGER_CONTRACT_DEMANDS_MAX];
  uint8_t demandCount;
  loggerContractUnknown unknown[LOGGER_CONTRACT_UNKNOWN_MAX];
  uint8_t unknownCount;
} loggerContract;

//-- --------------------------------------------------------------------------
//-- Outcome of one parse
//-- --------------------------------------------------------------------------

typedef struct
{
  bool ok;           //-- the document parsed and validated whole
  char problem[128]; //-- first rejection, with section/property/line
  uint16_t line;     //-- the line the problem sits on
} loggerContractParseResult;

//-- --------------------------------------------------------------------------
//-- Operations
//-- --------------------------------------------------------------------------

//-- Parses and validates a bounded INI document (exactly length bytes, NUL
//-- terminated). On success the model lands in outContract and the result is
//-- ok; on any rejection the model stays untouched and result->problem names
//-- section, property and line. Never allocates: every array is bounded by
//-- the LOGGER_CONTRACT_*_MAX figures above.
esp_err_t loggerContractParse(const char* text, size_t length, loggerContract* outContract,
                              loggerContractParseResult* outResult);

//-- Serialises the model back into a bounded INI document (CRLF, UTF-8,
//-- unknown entries preserved with an inactive-extension flag). Writes at
//-- most outSize bytes; returns the bytes written or a negative ESP error
//-- when the document does not fit.
int loggerContractWrite(const loggerContract* contract, char* out, size_t outSize);

//-- Reads energyContract.ini from the meter store's volume root. ESP_OK with
//-- *outInstalled false when no file is installed (legacy pricing stands).
//-- A file that fails to parse leaves the previous model untouched and
//-- returns the parse error through outResult.
esp_err_t loggerContractLoad(loggerContract* outContract, bool* outInstalled,
                             loggerContractParseResult* outResult);

//-- Reads the file text itself (bounded) for the web handlers. False when
//-- no file is installed or it cannot be read.
bool loggerContractReadRaw(char* out, size_t outSize, size_t* outLength);

//-- Writes the model to the volume through a temporary file, fsync and a
//-- rename, with the previous file kept as the last-known-good backup
//-- until the new one is durable. The activation state survives the write.
esp_err_t loggerContractSave(const loggerContract* contract);

//-- Removes the installed file (and its backup and state) so the device
//-- falls back to the legacy NVS tariff settings.
esp_err_t loggerContractRemove(void);

//-- True when a contract file is installed and parses (the legacy pricing
//-- stands while this is false).
bool loggerContractInstalled(void);

//-- The active revision of a loaded contract at an instant: the revision
//-- whose effectiveFrom is the latest at-or-before the instant (revisions
//-- without an effectiveFrom activate from the beginning of time). NULL
//-- when no revision qualifies. The pointer stays valid while the contract
//-- model is untouched.
const loggerContractRevision* loggerContractActiveRevisionAt(const loggerContract* contract,
                                                             time_t instant);

//-- Resolves a plan reference of a revision to its plan (NULL when the
//-- reference is empty or unknown).
const loggerContractPlan* loggerContractFindPlan(const loggerContract* contract,
                                                 const char* planId);

//-- Resolves a rate, register map and schedule reference by id (NULL when
//-- unknown).
const loggerContractRate* loggerContractFindRate(const loggerContract* contract,
                                                 const char* rateId);
const loggerContractRegisterMap* loggerContractFindRegister(const loggerContract* contract,
                                                            const char* registerId);
const loggerContractSchedule* loggerContractFindSchedule(const loggerContract* contract,
                                                         const char* scheduleId);

//-- --------------------------------------------------------------------------
//-- Rate resolution for the pricing engine
//-- --------------------------------------------------------------------------

//-- The sentinel loggerContractResolveLocalTime takes for "no explicit UTC
//-- offset": the local time is resolved through the device clock's zone and
//-- an ambiguous (autumn) or nonexistent (spring) local time is refused.
#define LOGGER_CONTRACT_NO_OFFSET (-32768)

//-- The contract's own rate of one channel at one instant: ratePerUnit (fixed
//-- and schedule modes) or registerRate per register slot (register mode).
//-- A dynamic-mode plan reports dynamic and resolves only to its fallback
//-- rate. unitChargeRate (registerUnitCharge) carries the per-unit charges
//-- that the rate does not already include. Consumers of a price use
//-- loggerContractResolvePrices below.
typedef struct
{
  bool resolved;                //-- a rate is usable for the instant
  bool estimated;               //-- priced through the fallback policy
  bool dynamic;                 //-- the tariff feed prices this channel
  bool hasRegisterRate;         //-- register mode: registerRate below is filled
  double ratePerUnit;           //-- normalized rate per unit (fixed/schedule)
  double registerRate[4];       //-- normalized rate per unit per register slot
  uint8_t registerMask;         //-- bit n: registerRate[n] is configured
  double registerUnitCharge[4]; //-- per-unit charges beside registerRate[n]
  loggerContractUnit_t unit;    //-- the billing unit of the rates above
  double gasCorrectionFactor;   //-- gas: volume correction factor (default 1)
  double gasEnergyPerUnit;      //-- gas: billing units per corrected m3 (m3: 1)
  double unitChargeRate;        //-- per-unit charges on top, per unitChargeUnit
  loggerContractUnit_t unitChargeUnit;
  bool hasUnitCharge;
  char planId[LOGGER_CONTRACT_ID_MAX];
  char rateId[LOGGER_CONTRACT_ID_MAX];
} loggerContractResolvedChannel;

//-- Resolves the channel of one revision at one instant: the active
//-- revision's plan of the channel, its mode's rate(s), normalized to the
//-- final gross amount (VAT and components applied once), the gas volume
//-- correction and the per-unit charges. False when no revision or no plan
//-- covers the instant, or when the plan's unit needs a conversion figure
//-- the document does not carry (a pending price stays pending).
bool loggerContractResolveChannel(const loggerContract* contract, loggerContractChannel_t channel,
                                  int64_t instantUnix, loggerContractResolvedChannel* out);

//-- --------------------------------------------------------------------------
//-- The single price resolver
//-- --------------------------------------------------------------------------

#define LOGGER_CONTRACT_CHANNEL_COUNT 3

typedef enum
{
  LOGGER_CONTRACT_PRICE_UNAVAILABLE = 0, //-- unpriced, never zero
  LOGGER_CONTRACT_PRICE_CONTRACT,
  LOGGER_CONTRACT_PRICE_DYNAMIC,
} loggerContractPriceSource_t;

//-- The dynamic tariff interval covering one instant, copied from the tariff
//-- schedule by the caller. Prices are final gross per kWh (gas: per m3).
typedef struct
{
  char currency[4];
  bool hasPrice[LOGGER_CONTRACT_CHANNEL_COUNT]; //-- by loggerContractChannel_t
  double price[LOGGER_CONTRACT_CHANNEL_COUNT];
} loggerContractDynamicPrice;

//-- One channel's effective final gross price per metered unit (kWh or m3).
//-- Index 0 is register T1, 1 is T2; gas fills both alike. An export price is
//-- the credit per kWh.
typedef struct
{
  loggerContractPriceSource_t source[2];
  double price[2];
  bool estimated;       //-- a plan's fallbackUnitRate priced it
  bool dynamicFallback; //-- dynamic is enabled but did not price it
  bool dynamicRejected; //-- a dynamic price was refused: currency mismatch
} loggerContractChannelPrice;

typedef struct
{
  char revisionId[LOGGER_CONTRACT_ID_MAX]; //-- empty: no revision in effect
  char currency[4];
  loggerContractChannelPrice channel[LOGGER_CONTRACT_CHANNEL_COUNT];
} loggerContractPrices;

//-- The one answer to "what does a unit cost at this instant". Per channel:
//-- the dynamic price when enabled and given in the contract's currency, else
//-- the active revision's rate plus its per-unit charges, else unavailable.
//-- contract and dynamic may be NULL. Pure: no clock, no locking (hold
//-- loggerContractLock around it when passing the installed model).
void loggerContractResolvePrices(const loggerContract* contract, int64_t instantUnix,
                                 bool dynamicEnabled, const loggerContractDynamicPrice* dynamic,
                                 loggerContractPrices* out);

//-- The first instant after instantUnix at which the contract's prices may
//-- change (revision, per-unit charge date or time-of-use edge); INT64_MAX
//-- when none. Dynamic interval edges are the caller's.
int64_t loggerContractNextPriceBoundary(const loggerContract* contract, int64_t instantUnix);

//-- The fixed costs of [fromUnix, toUnix): the sum of the recurring charges.
typedef struct
{
  double amount;
  bool configured; //-- a recurring charge applies somewhere in the interval
  bool complete;   //-- one applies everywhere in the interval
} loggerContractFixedCosts;

void loggerContractResolveFixedCosts(const loggerContract* contract, int64_t fromUnix,
                                     int64_t toUnix, loggerContractFixedCosts* out);

//-- One recurring charge accrued over an interval, for the all-in amount.
typedef struct
{
  char id[LOGGER_CONTRACT_ID_MAX];
  char name[LOGGER_CONTRACT_NAME_MAX];
  loggerContractChargeCategory_t category;
  loggerContractChannel_t channel;
  double amount; //-- prorated EUR amount over [fromUnix, toUnix)
} loggerContractChargeAccrual;

//-- The recurring charges of the revision active at the interval's start
//-- that overlap it, prorated (elapsed/calendarDays/completePeriods over
//-- local civil day/month/year periods; an interval spanning several periods
//-- accrues each of them; invoice-period charges are invoice
//-- lines and stay out). Unit and levy charges ride with the quantities in
//-- ResolveChannel; adjustments belong to the invoice. Returns the count.
uint8_t loggerContractResolveCharges(const loggerContract* contract, int64_t fromUnix,
                                     int64_t toUnix, loggerContractChargeAccrual* out,
                                     uint8_t maxOut);

//-- --------------------------------------------------------------------------
//-- The installed singleton (pricing reads it, the web save path writes it)
//-- --------------------------------------------------------------------------

//-- Installs a validated model as the active singleton under the guard
//-- mutex. The model stays installed until the next install or remove.
esp_err_t loggerContractInstall(const loggerContract* contract);

//-- The active singleton while a valid model is installed (NULL otherwise).
const loggerContract* loggerContractActive(void);

//-- The guard mutex around install/active: the pricing resolve path holds
//-- it across a resolve, the install path across the swap.
void loggerContractLock(void);
void loggerContractUnlock(void);

//-- Resolves "YYYY-MM-DD HH:mm" (billing timezone handled by the caller
//-- through the offset) into UTC seconds. The optional offsetMinutes
//-- disambiguates an ambiguous local time (the autumn repeated hour); a
//-- nonexistent spring-forward local time is refused. False on any failure.
bool loggerContractResolveLocalTime(const char* text, int16_t offsetMinutes, int64_t* outUnix);

//-- Formats UTC seconds back into "YYYY-MM-DD HH:mm" using the offset.
void loggerContractFormatLocalTime(int64_t unixTime, int16_t offsetMinutes, char* out,
                                   size_t outSize);

//-- --------------------------------------------------------------------------
//-- Activation state (contract.state beside the INI file)
//-- --------------------------------------------------------------------------

typedef struct
{
  char activeRevision[LOGGER_CONTRACT_ID_MAX]; //-- the revision in effect
  int64_t watermarkUnix;                       //-- last activation processed
  uint32_t checksum;                           //-- pin of the state above
} loggerContractState;

//-- Loads the activation state (all-zero when none exists).
esp_err_t loggerContractLoadState(loggerContractState* outState);

//-- Persists the activation state atomically (temporary file, fsync,
//-- rename). Call after an activation or a save that changes the revision
//-- set.
esp_err_t loggerContractSaveState(const loggerContractState* state);

//-- --------------------------------------------------------------------------
//-- Effective terms and the one-time migration of the legacy price settings
//-- --------------------------------------------------------------------------

//-- What the contract charges at one instant (dynamic feed left out): import
//-- T1, T2, export T1, T2, gas and the fixed costs of the local calendar month.
//-- NAN where the contract does not say.
#define LOGGER_CONTRACT_TERMS 6

typedef struct
{
  double value[LOGGER_CONTRACT_TERMS];
} loggerContractTerms;

void loggerContractTermsAt(const loggerContract* contract, int64_t instantUnix,
                           loggerContractTerms* out);

typedef enum
{
  LOGGER_CONTRACT_MIGRATE_NONE = 0, //-- nothing to migrate: load the file as usual
  LOGGER_CONTRACT_MIGRATE_WAIT,     //-- needs a usable clock first
  LOGGER_CONTRACT_MIGRATE_COMMIT,   //-- install the model, then set the marker
  LOGGER_CONTRACT_MIGRATE_FAILED,   //-- nothing durable; retried at the next boot
} loggerContractMigrateResult;

//-- Turns the legacy price settings into the authoritative contract. outModel
//-- receives the model to price with (COMMIT, and FAILED when revisionCount is
//-- not zero). A contract file that conflicts with the live settings is kept
//-- as energyContract.imported.ini until the operator accepts or dismisses it.
//-- The caller records the success with loggerSettingsSetPricingMigrated().
loggerContractMigrateResult loggerContractMigrate(int64_t nowUnix, loggerContract* outModel);

//-- True when the last migration attempt of this boot failed.
bool loggerContractMigrationFailed(void);

//-- The preserved document awaiting the operator: its text (false when none).
bool loggerContractImportedRead(char* out, size_t outSize, size_t* outLength);

//-- Ends the review: the preserved file is renamed to
//-- energyContract.original.ini. Accepting saves the document first.
esp_err_t loggerContractImportedResolve(void);

//-- Copies a file through a temporary file and a rename.
esp_err_t loggerContractCopyFile(const char* from, const char* to);

//-- --------------------------------------------------------------------------
//-- Revision retention and removal
//-- --------------------------------------------------------------------------

//-- True for a scheduled revision (starts after nowUnix) and for one whose
//-- effective end lies at least one calendar year before nowUnix. False for the
//-- only revision and for an unset clock.
bool loggerContractRevisionDeletable(const loggerContract* contract, const char* id,
                                     int64_t nowUnix);

//-- Removes a deletable revision and the definitions only it used. A historical
//-- one leaves a coverage tombstone where an earlier revision would otherwise
//-- stretch over it; a scheduled one goes completely.
//-- ESP_ERR_NOT_FOUND for an unknown id, ESP_ERR_INVALID_STATE when the
//-- retention rule forbids it; the model is then untouched.
esp_err_t loggerContractDeleteRevision(loggerContract* contract, const char* id, int64_t nowUnix);

//-- The first revision (or tombstone) of installed that candidate drops although
//-- the retention rule protects it; NULL when none. Scheduled revisions may be
//-- dropped; moving a started one into the future counts as dropping it. nowUnix
//-- before the clock floor protects everything.
const char* loggerContractProtectedDrop(const loggerContract* installed,
                                        const loggerContract* candidate, int64_t nowUnix);

//-- The prices a revision lacks: a tariff must always apply, 0 included. A
//-- dynamic plan needs its fallback rate, a time-of-use plan a fallback or
//-- rules for the whole week. 0 for a removed revision.
#define LOGGER_CONTRACT_LACKS_IMPORT_T1 (1u << 0)
#define LOGGER_CONTRACT_LACKS_IMPORT_T2 (1u << 1)
#define LOGGER_CONTRACT_LACKS_EXPORT_T1 (1u << 2)
#define LOGGER_CONTRACT_LACKS_EXPORT_T2 (1u << 3)
#define LOGGER_CONTRACT_LACKS_GAS (1u << 4)

uint8_t loggerContractRevisionLacks(const loggerContract* contract,
                                    const loggerContractRevision* revision);

//-- Why candidate may not be saved over installed (may be NULL) for want of a
//-- price; false when it may. A revision may not gain a gap. A document that
//-- is already incomplete can be repaired one revision at a time.
bool loggerContractPriceProblem(const loggerContract* installed, const loggerContract* candidate,
                                int64_t nowUnix, char* out, size_t outSize);

//-- The save of every operator path: loggerContractSave(), refused with
//-- ESP_ERR_NOT_ALLOWED (the protected id in kept) when the document would
//-- drop a protected revision of the contract in force or of the stored file,
//-- and with ESP_ERR_NOT_SUPPORTED (the reason in kept) when it lacks a price.
esp_err_t loggerContractSaveOperator(const loggerContract* contract, int64_t nowUnix, char* kept,
                                     size_t keptSize);

//-- The first revision id of installed that candidate lacks, NULL when none.
const char* loggerContractMissingRevision(const loggerContract* installed,
                                          const loggerContract* candidate);

#endif //-- LOGGER_CONTRACT_H