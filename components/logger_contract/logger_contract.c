//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_contract.c - energyContract.ini parser, validator, resolver
//-- Date: 2026-12-07 · Build: 1
//--
//-- The bounded INI parser, the all-or-nothing validator and the rate
//-- resolver of the energy contract (see logger_contract.h; the file side -
//-- writer, load/save, activation state - lives in logger_contract_store.c).
//-- Parsing is strictly bounded: every array is sized by the
//-- LOGGER_CONTRACT_*_MAX figures, the document is capped at
//-- LOGGER_CONTRACT_FILE_MAX_BYTES and nothing allocates per line. Rejections
//-- name the section, the property and the line.
//--
//-- The resolver turns one revision's plan of one channel into the final
//-- gross rate(s) the pricing engine consumes: fixed and schedule modes
//-- yield one normalized rate, register mode yields the per-register rates,
//-- dynamic mode hands the channel back to the tariff feed intervals, and
//-- the gas volume correction and the per-unit charges ride along.
//-- ==========================================================================

#include "logger_contract.h"

#include <ctype.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"

//-- --------------------------------------------------------------------------
//-- Small helpers
//-- --------------------------------------------------------------------------

//-- Copies src into dst (NUL terminated), refusing anything that does not
//-- fit. Returns false on overflow.
static bool copyField(char* dst, size_t dstSize, const char* src)
{
  if (strlen(src) >= dstSize)
  {
    return false;
  }

  strcpy(dst, src);
  return true;
}

//-- Parses a bounded integer. Strict: the whole value must be consumed.
static bool parseIntegral(const char* value, long* out)
{
  char* end = NULL;
  long parsed = strtol(value, &end, 10);

  if ((end == value) || (*end != '\0'))
  {
    return false;
  }

  *out = parsed;
  return true;
}

//-- Parses a bounded decimal number (dot separator only).
static bool parseNumber(const char* value, double* out)
{
  char* end = NULL;
  double parsed = strtod(value, &end);

  if ((end == value) || (*end != '\0'))
  {
    return false;
  }

  *out = parsed;
  return true;
}

//-- Days from the civil date (Howard Hinnant's algorithm), the same figure
//-- the receiver and the tariffs component use: the UTC conversions stay
//-- independent of the environment's local time functions.
static int64_t daysFromCivil(int64_t year, unsigned month, unsigned day)
{
  year -= (month <= 2u);

  int64_t era = (year >= 0) ? (year / 400) : ((year - 399) / 400);
  unsigned yearOfEra = (unsigned)(year - era * 400);
  unsigned dayOfYear = (153u * (month + ((month > 2u) ? -3u : 9u)) + 2u) / 5u + day - 1u;
  unsigned dayOfEra = yearOfEra * 365u + yearOfEra / 4u - yearOfEra / 100u + dayOfYear;

  return (era * 146097) + (int64_t)dayOfEra - 719468;
}

//-- The UTC instant of a civil date and clock time read as if it were UTC
//-- (the wall-clock figure an explicit UTC offset is measured against).
static int64_t civilToUnix(int64_t year, unsigned month, unsigned day, unsigned hour,
                           unsigned minute)
{
  return (daysFromCivil(year, month, day) * 86400) + (hour * 3600) + (minute * 60);
}

//-- True when year is a leap year.
static bool isLeapYear(int year)
{
  return ((year % 4) == 0) && ((year % 100) != 0 || (year % 400) == 0);
}

//-- Strictly parses "YYYY-MM-DD HH:mm" (16 characters) into its parts.
static bool parseDateTimeText(const char* text, int* outYear, int* outMonth, int* outDay,
                              int* outHour, int* outMinute)
{
  static const int dayLimits[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};

  if (strlen(text) != 16)
  {
    return false;
  }

  if ((text[4] != '-') || (text[7] != '-') || (text[10] != ' ') || (text[13] != ':'))
  {
    return false;
  }

  static const int digitPos[12] = {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15};

  for (int index = 0; index < 12; index++)
  {
    if (!isdigit((unsigned char)text[digitPos[index]]))
    {
      return false;
    }
  }

  int year =
      (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + (text[3] - '0');
  int month = (text[5] - '0') * 10 + (text[6] - '0');
  int day = (text[8] - '0') * 10 + (text[9] - '0');
  int hour = (text[11] - '0') * 10 + (text[12] - '0');
  int minute = (text[14] - '0') * 10 + (text[15] - '0');

  if ((year < 1970) || (year > 2100))
  {
    return false;
  }

  if ((month < 1) || (month > 12))
  {
    return false;
  }

  int dayLimit = dayLimits[month - 1];

  if ((month == 2) && isLeapYear(year))
  {
    dayLimit = 29;
  }

  if ((day < 1) || (day > dayLimit))
  {
    return false;
  }

  if ((hour > 23) || (minute > 59))
  {
    return false;
  }

  *outYear = year;
  *outMonth = month;
  *outDay = day;
  *outHour = hour;
  *outMinute = minute;
  return true;
}

//-- Parses "HH:MM" (00:00 .. 23:59).
static bool parseClock(const char* value, uint8_t* outHour, uint8_t* outMinute)
{
  if (strlen(value) != 5)
  {
    return false;
  }

  for (int index = 0; index < 5; index++)
  {
    if ((index == 2) && (value[index] != ':'))
    {
      return false;
    }

    if ((index != 2) && !isdigit((unsigned char)value[index]))
    {
      return false;
    }
  }

  unsigned hour = (unsigned)(value[0] - '0') * 10u + (unsigned)(value[1] - '0');
  unsigned minute = (unsigned)(value[3] - '0') * 10u + (unsigned)(value[4] - '0');

  if ((hour > 23u) || (minute > 59u))
  {
    return false;
  }

  *outHour = (uint8_t)hour;
  *outMinute = (uint8_t)minute;
  return true;
}

//-- Parses a comma separated weekday list ("mon,wed,fri") into the bitmask
//-- (bit 0 Monday .. bit 6 Sunday).
static bool parseWeekdays(const char* value, uint8_t* outMask)
{
  static const char* const names[7] = {"mon", "tue", "wed", "thu", "fri", "sat", "sun"};
  uint8_t mask = 0u;
  char buffer[LOGGER_CONTRACT_TEXT_MAX];

  if (!copyField(buffer, sizeof buffer, value))
  {
    return false;
  }

  char* cursor = buffer;

  for (;;)
  {
    char* comma = strchr(cursor, ',');

    if (comma != NULL)
    {
      *comma = '\0';
    }

    bool matched = false;

    for (int index = 0; index < 7; index++)
    {
      if (strcasecmp(cursor, names[index]) == 0)
      {
        mask |= (uint8_t)(1u << index);
        matched = true;
        break;
      }
    }

    if (!matched)
    {
      return false;
    }

    if (comma == NULL)
    {
      break;
    }

    cursor = comma + 1;
  }

  if (mask == 0u)
  {
    return false;
  }

  *outMask = mask;
  return true;
}

//-- Case-insensitive enum table match.
static bool matchEnum(const char* const* names, size_t count, const char* value, int* outIndex)
{
  for (size_t index = 0; index < count; index++)
  {
    if (strcasecmp(value, names[index]) == 0)
    {
      *outIndex = (int)index;
      return true;
    }
  }

  return false;
}

static const char* const channelNames[3] = {"import", "export", "gas"};
static const char* const planModeNames[4] = {"fixed", "register", "schedule", "dynamic"};
static const char* const unitNames[4] = {"kwh", "mwh", "m3", "therm"};
static const char* const basisNames[3] = {"market", "retail", "finalGross"};
static const char* const taxNames[4] = {"add", "gross", "zeroRated", "exempt"};
static const char* const chargeBasisNames[4] = {"unit", "recurring", "levy", "adjustment"};
static const char* const categoryNames[7] = {
    "variableSupply", "fixedSupply", "network", "tax", "exportFee", "credit", "invoiceAdjustment"};
static const char* const periodNames[4] = {"day", "month", "year", "invoice"};
static const char* const prorationNames[3] = {"elapsed", "calendarDays", "completePeriods"};
static const char* const tierMethodNames[2] = {"marginal", "wholePeriod"};
static const char* const missingPolicyNames[2] = {"pending", "fallback"};
static const char* const capStageNames[3] = {"index", "retailSubtotal", "finalGross"};
static const char* const componentNames[4] = {"markup", "network", "energyTax", "vat"};

//-- Forward declarations (the id checks sit with the parser helpers below).
static bool isValidId(const char* value);
static bool isValidRegisterId(const char* value);
static int registerSlotOf(const char* registerId);

//-- --------------------------------------------------------------------------
//-- Local time resolution (device clock's zone is the billing zone)
//-- --------------------------------------------------------------------------

bool loggerContractResolveLocalTime(const char* text, int16_t offsetMinutes, int64_t* outUnix)
{
  int year = 0;
  int month = 0;
  int day = 0;
  int hour = 0;
  int minute = 0;

  if ((text == NULL) || (outUnix == NULL))
  {
    return false;
  }

  if (!parseDateTimeText(text, &year, &month, &day, &hour, &minute))
  {
    return false;
  }

  if (offsetMinutes != LOGGER_CONTRACT_NO_OFFSET)
  {
    if ((offsetMinutes < -720) || (offsetMinutes > 840))
    {
      return false;
    }

    *outUnix = civilToUnix(year, (unsigned)month, (unsigned)day, (unsigned)hour, (unsigned)minute) -
               ((int64_t)offsetMinutes * 60);
    return true;
  }

  //-- No explicit offset: resolve through the device clock's zone. An
  //-- autumn repeated hour resolves through both offsets and is ambiguous;
  //-- a spring-forward hour exists under neither and is refused.
  struct tm parts;
  memset(&parts, 0, sizeof parts);
  parts.tm_year = year - 1900;
  parts.tm_mon = month - 1;
  parts.tm_mday = day;
  parts.tm_hour = hour;
  parts.tm_min = minute;
  parts.tm_sec = 0;

  //-- Each probe is verified by reading the returned instant back as local
  //-- time: the hint mktime was given may be wrong for the date (and the
  //-- libc's normalization of it differs), but the instant itself never
  //-- lies. A local time exists under an interpretation when the clock at
  //-- that instant really shows it under that interpretation's DST flag.
  struct tm summerProbe = parts;
  summerProbe.tm_isdst = 1;
  time_t summer = mktime(&summerProbe);
  bool summerExists = false;

  if (summer != (time_t)-1)
  {
    struct tm clockAtSummer;
    localtime_r(&summer, &clockAtSummer);
    summerExists = (clockAtSummer.tm_hour == hour) && (clockAtSummer.tm_min == minute) &&
                   (clockAtSummer.tm_isdst == 1);
  }

  struct tm winterProbe = parts;
  winterProbe.tm_isdst = 0;
  time_t winter = mktime(&winterProbe);
  bool winterExists = false;

  if (winter != (time_t)-1)
  {
    struct tm clockAtWinter;
    localtime_r(&winter, &clockAtWinter);
    winterExists = (clockAtWinter.tm_hour == hour) && (clockAtWinter.tm_min == minute) &&
                   (clockAtWinter.tm_isdst == 0);
  }

  if (summerExists && winterExists && (summer != winter))
  {
    return false;
  }

  if (summerExists)
  {
    *outUnix = (int64_t)summer;
    return true;
  }

  if (winterExists)
  {
    *outUnix = (int64_t)winter;
    return true;
  }

  return false;
}

void loggerContractFormatLocalTime(int64_t unixTime, int16_t offsetMinutes, char* out,
                                   size_t outSize)
{
  if (out == NULL)
  {
    return;
  }

  if (offsetMinutes == LOGGER_CONTRACT_NO_OFFSET)
  {
    time_t seconds = (time_t)unixTime;
    struct tm parts;
    localtime_r(&seconds, &parts);
    strftime(out, outSize, "%Y-%m-%d %H:%M", &parts);
  }
  else
  {
    time_t seconds = (time_t)(unixTime - ((int64_t)offsetMinutes * 60));
    struct tm parts;
    gmtime_r(&seconds, &parts);
    strftime(out, outSize, "%Y-%m-%d %H:%M", &parts);
  }
}

//-- --------------------------------------------------------------------------
//-- The parser state
//-- --------------------------------------------------------------------------

typedef enum
{
  SEC_CONTRACT = 0,
  SEC_REVISION,
  SEC_PLAN,
  SEC_RATE,
  SEC_REGISTER,
  SEC_SCHEDULE,
  SEC_CHARGE,
  SEC_TIER,
  SEC_SETTLEMENT,
  SEC_DEMAND,
  SEC_UNKNOWN,
} SectionType;

//-- One key of every section (the duplicate-key check indexes these).
typedef enum
{
  KEY_SCHEMA_VERSION = 0,
  KEY_CONTRACT_NAME,
  KEY_CURRENCY,
  KEY_TIMEZONE,
  KEY_DEFAULT_VAT,
  KEY_DECIMALS,
  KEY_ROUNDING_STAGE,
  KEY_ROUNDING_MODE,
  KEY_INVOICE_PERIOD,
  KEY_INVOICE_ANCHOR,
  KEY_EFFECTIVE_FROM,
  KEY_EFFECTIVE_OFFSET,
  KEY_IMPORT_PLAN,
  KEY_EXPORT_PLAN,
  KEY_GAS_PLAN,
  KEY_CHARGE_IDS,
  KEY_REMOVED,
  KEY_CHANNEL,
  KEY_PRICING_MODE,
  KEY_REGISTER_IDS,
  KEY_RATE_ID,
  KEY_SCHEDULE_IDS,
  KEY_SETTLEMENT_INTERVAL,
  KEY_INTERVAL_ANCHOR,
  KEY_SOURCE_MAPPING,
  KEY_GAS_DAY_START,
  KEY_GAS_BILLING_UNIT,
  KEY_GAS_CORRECTION,
  KEY_GAS_ENERGY_PER_M3,
  KEY_MISSING_PRICE,
  KEY_FALLBACK_RATE,
  KEY_MISSING_MEASUREMENT,
  KEY_REGISTER_ID,
  KEY_WEEKDAYS,
  KEY_LOCAL_START,
  KEY_LOCAL_END,
  KEY_HOLIDAY_CALENDAR,
  KEY_HOLIDAY_MODE,
  KEY_RULE_PRIORITY,
  KEY_UNIT_RATE,
  KEY_RATE_UNIT,
  KEY_PRICE_SOURCE,
  KEY_PRICE_BASIS,
  KEY_INCLUDED_COMPONENTS,
  KEY_INDEX_MULTIPLIER,
  KEY_INDEX_OFFSET,
  KEY_RATE_FLOOR,
  KEY_RATE_CAP,
  KEY_CAP_STAGE,
  KEY_VAT_OVERRIDE,
  KEY_INCLUDED_VAT,
  KEY_TAX_TREATMENT,
  KEY_CHARGE_NAME,
  KEY_CHARGE_CATEGORY,
  KEY_CHARGE_BASIS,
  KEY_CHARGE_AMOUNT,
  KEY_CHARGE_UNIT,
  KEY_CHARGE_PERIOD,
  KEY_PRORATION,
  KEY_TAXABLE_COMPONENTS,
  KEY_LEVY_PERCENT,
  KEY_TIER_START,
  KEY_TIER_END,
  KEY_TIER_RATE,
  KEY_TIER_METHOD,
  KEY_TIER_PERIOD,
  KEY_NETTING_MODE,
  KEY_NETTING_PERIOD,
  KEY_NETTING_ORDER,
  KEY_NETTING_RATE_METHOD,
  KEY_SURPLUS_RATE,
  KEY_EXPORT_FEE_RULE,
  KEY_EXPORT_FEE_BASIS,
  KEY_EXPORT_FEE_AMOUNT,
  KEY_DEMAND_WINDOW,
  KEY_DEMAND_SELECTION,
  KEY_MINIMUM_DEMAND,
  KEY_EFFECTIVE_UNTIL,
  KEY_COUNT
} ContractKey;

//-- One opened section: where it sits and which object it filled.
typedef struct
{
  SectionType type;
  uint16_t index;
  uint16_t line;
} SectionRecord;

typedef struct
{
  loggerContract* contract;
  loggerContractParseResult* result;
  SectionType type;
  char sectionName[LOGGER_CONTRACT_ID_MAX + 12];
  uint16_t line;
  uint8_t seenCount;
  uint8_t seen[LOGGER_CONTRACT_KEYS_PER_SECTION_MAX];
  bool known;
  uint16_t objectIndex;
  SectionRecord records[LOGGER_CONTRACT_SECTIONS_MAX];
  uint8_t recordCount;
} ParseState;

//-- Reports the first rejection (section, property and line) and stops the
//-- parse; later problems are not collected (the document is refused whole).
static bool reject(ParseState* state, const char* format, ...)
{
  if (state->result->ok)
  {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(state->result->problem, sizeof state->result->problem, format, arguments);
    va_end(arguments);
    state->result->line = state->line;
    state->result->ok = false;
  }

  return false;
}

//-- The line a section's object sits on (0 when the section is unknown).
static uint16_t lineOf(const ParseState* state, SectionType type, uint16_t index)
{
  for (uint8_t position = 0; position < state->recordCount; position++)
  {
    if ((state->records[position].type == type) && (state->records[position].index == index))
    {
      return state->records[position].line;
    }
  }

  return 0u;
}

//-- Builds "Prefix.<id>" (or "Contract") for one object.
static void sectionNameOf(const loggerContract* contract, SectionType type, uint16_t index,
                          char* out, size_t outSize)
{
  static const char* const prefixes[] = {"Contract",    "Revision.", "Plan.",   "Rate.",
                                         "Register.",   "Schedule.", "Charge.", "Tier.",
                                         "Settlement.", "Demand.",   "?"};
  const char* id = NULL;

  switch (type)
  {
  case SEC_REVISION:
    id = contract->revisions[index].id;
    break;

  case SEC_PLAN:
    id = contract->plans[index].id;
    break;

  case SEC_RATE:
    id = contract->rates[index].id;
    break;

  case SEC_REGISTER:
    id = contract->registers[index].id;
    break;

  case SEC_SCHEDULE:
    id = contract->schedules[index].id;
    break;

  case SEC_CHARGE:
    id = contract->charges[index].id;
    break;

  case SEC_TIER:
    id = contract->tiers[index].id;
    break;

  case SEC_SETTLEMENT:
    id = contract->settlements[index].id;
    break;

  case SEC_DEMAND:
    id = contract->demands[index].id;
    break;

  default:
    break;
  }

  if ((id == NULL) || (type == SEC_CONTRACT))
  {
    snprintf(out, outSize, "%s", prefixes[type]);
  }
  else
  {
    snprintf(out, outSize, "%s%s", prefixes[type], id);
  }
}

//-- Reports a rejection against one object (its section, property and line).
static bool rejectObj(ParseState* state, SectionType type, uint16_t index, const char* format, ...)
{
  char name[LOGGER_CONTRACT_ID_MAX + 12];
  char message[96];
  va_list arguments;

  sectionNameOf(state->contract, type, index, name, sizeof name);
  va_start(arguments, format);
  vsnprintf(message, sizeof message, format, arguments);
  va_end(arguments);

  state->line = lineOf(state, type, index);

  return reject(state, "[%s] %s", name, message);
}

//-- Marks a key seen inside the current section instance (duplicate keys
//-- and the per-section key limit are refused here).
static bool markKey(ParseState* state, ContractKey key, const char* keyName)
{
  for (uint8_t position = 0; position < state->seenCount; position++)
  {
    if (state->seen[position] == (uint8_t)key)
    {
      reject(state, "[%s] duplicate key '%s'", state->sectionName, keyName);
      return false;
    }
  }

  if (state->seenCount >= LOGGER_CONTRACT_KEYS_PER_SECTION_MAX)
  {
    reject(state, "[%s] too many keys (limit %u)", state->sectionName,
           (unsigned)LOGGER_CONTRACT_KEYS_PER_SECTION_MAX);
    return false;
  }

  state->seen[state->seenCount++] = (uint8_t)key;
  return true;
}

//-- Appends an unknown entry (preserved for the writer, flagged inactive).
static bool keepUnknown(ParseState* state, const char* key, const char* value)
{
  loggerContract* contract = state->contract;

  for (uint8_t index = 0; index < contract->unknownCount; index++)
  {
    if ((strcasecmp(contract->unknown[index].section, state->sectionName) == 0) &&
        (strcasecmp(contract->unknown[index].key, key) == 0))
    {
      reject(state, "[%s] duplicate key '%s'", state->sectionName, key);
      return false;
    }
  }

  if (contract->unknownCount >= LOGGER_CONTRACT_UNKNOWN_MAX)
  {
    reject(state, "[%s] too many entries (limit %u)", state->sectionName,
           (unsigned)LOGGER_CONTRACT_UNKNOWN_MAX);
    return false;
  }

  loggerContractUnknown* entry = &contract->unknown[contract->unknownCount++];

  if (!copyField(entry->section, sizeof entry->section, state->sectionName) ||
      !copyField(entry->key, sizeof entry->key, key) ||
      !copyField(entry->value, sizeof entry->value, value))
  {
    contract->unknownCount--;
    reject(state, "[%s] entry too long", state->sectionName);
    return false;
  }

  return true;
}

//-- Shared key handling: duplicate check, number range, bounded copy.
static bool setDouble(ParseState* state, ContractKey key, const char* keyName, const char* value,
                      double min, double max, bool* hasFlag, double* out)
{
  if (!markKey(state, key, keyName))
  {
    return false;
  }

  double parsed;

  if (!parseNumber(value, &parsed))
  {
    reject(state, "[%s] %s must be a number", state->sectionName, keyName);
    return false;
  }

  if ((parsed < min) || (parsed > max))
  {
    reject(state, "[%s] %s must be in %g..%g", state->sectionName, keyName, min, max);
    return false;
  }

  if (hasFlag != NULL)
  {
    *hasFlag = true;
  }

  *out = parsed;
  return true;
}

//-- Shared key handling for integers.
static bool setInt(ParseState* state, ContractKey key, const char* keyName, const char* value,
                   long min, long max, void* out)
{
  if (!markKey(state, key, keyName))
  {
    return false;
  }

  long parsed;

  if (!parseIntegral(value, &parsed))
  {
    reject(state, "[%s] %s must be a whole number", state->sectionName, keyName);
    return false;
  }

  if ((parsed < min) || (parsed > max))
  {
    reject(state, "[%s] %s must be in %ld..%ld", state->sectionName, keyName, min, max);
    return false;
  }

  *(long*)out = parsed;
  return true;
}

//-- Shared key handling for enum values (case-insensitive).
static bool setEnum(ParseState* state, ContractKey key, const char* keyName, const char* value,
                    const char* const* names, size_t count, int* outIndex)
{
  if (!markKey(state, key, keyName))
  {
    return false;
  }

  int index;

  if (!matchEnum(names, count, value, &index))
  {
    reject(state, "[%s] %s '%s' is not a known value", state->sectionName, keyName, value);
    return false;
  }

  *outIndex = index;
  return true;
}

//-- Shared key handling for identifier values.
static bool setIdField(ParseState* state, ContractKey key, const char* keyName, char* dst,
                       size_t dstSize, const char* value)
{
  if (!markKey(state, key, keyName))
  {
    return false;
  }

  if (!isValidId(value))
  {
    reject(state, "[%s] %s must be letters, digits, '_', '-' or '.'", state->sectionName, keyName);
    return false;
  }

  if (!copyField(dst, dstSize, value))
  {
    reject(state, "[%s] %s too long", state->sectionName, keyName);
    return false;
  }

  return true;
}

//-- Shared key handling for free text values.
static bool setText(ParseState* state, ContractKey key, const char* keyName, char* dst,
                    size_t dstSize, const char* value)
{
  if (!markKey(state, key, keyName))
  {
    return false;
  }

  if (!copyField(dst, dstSize, value))
  {
    reject(state, "[%s] %s too long", state->sectionName, keyName);
    return false;
  }

  return true;
}

//-- True when the value is a safe object identifier (letters, digits, '_',
//-- '-' and '.').
static bool isValidId(const char* value)
{
  size_t length = strlen(value);

  //-- The id buffers hold the terminator too.
  if ((length == 0) || (length >= LOGGER_CONTRACT_ID_MAX))
  {
    return false;
  }

  for (size_t index = 0; index < length; index++)
  {
    char character = value[index];

    if (!isalnum((unsigned char)character) && (character != '_') && (character != '-') &&
        (character != '.'))
    {
      return false;
    }
  }

  return true;
}

//-- True when the value is a meter register OBIS code (digits, ':' and '-'
//-- only, at most 15 characters).
static bool isValidRegisterId(const char* value)
{
  size_t length = strlen(value);

  if ((length == 0) || (length > 15))
  {
    return false;
  }

  for (size_t index = 0; index < length; index++)
  {
    char character = value[index];

    if (!isdigit((unsigned char)character) && (character != ':') && (character != '-') &&
        (character != '.'))
    {
      return false;
    }
  }

  return true;
}

//-- Parses a comma separated list of ids into the bounded array (duplicates
//-- and overlong lists are refused). The value lives inside the writable
//-- line buffer and is split in place.
static bool parseIdList(ParseState* state, const char* keyName, const char* value,
                        char list[][LOGGER_CONTRACT_ID_MAX], uint8_t* outCount)
{
  uint8_t count = 0;
  char* cursor = (char*)value;

  for (;;)
  {
    char* comma = strchr(cursor, ',');

    if (comma != NULL)
    {
      *comma = '\0';
    }

    char* start = cursor;

    while (isspace((unsigned char)*start))
    {
      start++;
    }

    char* end = start + strlen(start);

    while ((end > start) && isspace((unsigned char)end[-1]))
    {
      end--;
    }

    *end = '\0';

    if (start[0] == '\0')
    {
      reject(state, "[%s] %s holds an empty id", state->sectionName, keyName);
      return false;
    }

    if (!isValidId(start))
    {
      reject(state, "[%s] %s must hold letters, digits, '_', '-' or '.'", state->sectionName,
             keyName);
      return false;
    }

    for (uint8_t position = 0; position < count; position++)
    {
      if (strcmp(list[position], start) == 0)
      {
        reject(state, "[%s] %s lists '%s' twice", state->sectionName, keyName, start);
        return false;
      }
    }

    if (count >= LOGGER_CONTRACT_LIST_MAX)
    {
      reject(state, "[%s] %s lists too many ids (limit %u)", state->sectionName, keyName,
             (unsigned)LOGGER_CONTRACT_LIST_MAX);
      return false;
    }

    copyField(list[count], LOGGER_CONTRACT_ID_MAX, start);
    count++;

    if (comma == NULL)
    {
      break;
    }

    cursor = comma + 1;
  }

  *outCount = count;
  return true;
}

//-- Parses a comma separated component list ("markup,network,energyTax,vat")
//-- into the LOGGER_CONTRACT_COMPONENT_* bits.
static bool parseComponents(ParseState* state, const char* keyName, const char* value,
                            uint16_t* outBits)
{
  char buffer[64];

  if (!copyField(buffer, sizeof buffer, value))
  {
    reject(state, "[%s] %s too long", state->sectionName, keyName);
    return false;
  }

  uint16_t bits = 0u;
  char* cursor = buffer;

  for (;;)
  {
    char* comma = strchr(cursor, ',');

    if (comma != NULL)
    {
      *comma = '\0';
    }

    int index;

    if (!matchEnum(componentNames, 4, cursor, &index))
    {
      reject(state, "[%s] %s '%s' is not a known component", state->sectionName, keyName, cursor);
      return false;
    }

    uint16_t bit = (uint16_t)(1u << index);

    if ((bits & bit) != 0u)
    {
      reject(state, "[%s] %s lists a component twice", state->sectionName, keyName);
      return false;
    }

    bits |= bit;

    if (comma == NULL)
    {
      break;
    }

    cursor = comma + 1;
  }

  if (bits == 0u)
  {
    reject(state, "[%s] %s must list at least one component", state->sectionName, keyName);
    return false;
  }

  *outBits = bits;
  return true;
}

//-- --------------------------------------------------------------------------
//-- Section handling
//-- --------------------------------------------------------------------------

static bool handleContractKey(ParseState* state, const char* key, const char* value);
static bool handleRevisionKey(ParseState* state, const char* key, const char* value);
static bool handlePlanKey(ParseState* state, const char* key, const char* value);
static bool handleRateKey(ParseState* state, const char* key, const char* value);
static bool handleRegisterKey(ParseState* state, const char* key, const char* value);
static bool handleScheduleKey(ParseState* state, const char* key, const char* value);
static bool handleChargeKey(ParseState* state, const char* key, const char* value);
static bool handleTierKey(ParseState* state, const char* key, const char* value);
static bool handleSettlementKey(ParseState* state, const char* key, const char* value);
static bool handleDemandKey(ParseState* state, const char* key, const char* value);

//-- Opens (or refuses) a section instance and prepares its object.
static bool openSection(ParseState* state, const char* name)
{
  loggerContract* contract = state->contract;
  state->seenCount = 0u;
  state->known = true;

  if (state->recordCount >= LOGGER_CONTRACT_SECTIONS_MAX)
  {
    return reject(state, "too many sections (limit %u)", (unsigned)LOGGER_CONTRACT_SECTIONS_MAX);
  }

  if (strcasecmp(name, "Contract") == 0)
  {
    state->type = SEC_CONTRACT;
    copyField(state->sectionName, sizeof state->sectionName, "Contract");
    state->objectIndex = 0u;
    state->records[state->recordCount].type = SEC_CONTRACT;
    state->records[state->recordCount].index = 0u;
    state->records[state->recordCount].line = state->line;
    state->recordCount++;
    return true;
  }

  static const struct
  {
    const char* prefix;
    SectionType type;
  } prefixes[] = {
      {"Revision.", SEC_REVISION}, {"Plan.", SEC_PLAN},
      {"Rate.", SEC_RATE},         {"Register.", SEC_REGISTER},
      {"Schedule.", SEC_SCHEDULE}, {"Charge.", SEC_CHARGE},
      {"Tier.", SEC_TIER},         {"Settlement.", SEC_SETTLEMENT},
      {"Demand.", SEC_DEMAND},
  };

  for (size_t position = 0; position < (sizeof prefixes / sizeof prefixes[0]); position++)
  {
    size_t prefixLength = strlen(prefixes[position].prefix);

    if ((strncasecmp(name, prefixes[position].prefix, prefixLength) != 0) ||
        (strlen(name) <= prefixLength))
    {
      continue;
    }

    SectionType type = prefixes[position].type;
    const char* id = name + prefixLength;

    if (!isValidId(id))
    {
      return reject(state, "[%s] section id must be letters, digits, '_', '-' or '.'", name);
    }

    copyField(state->sectionName, sizeof state->sectionName, name);

    //-- The per-type limit and the duplicate id check.
    uint16_t index;

    switch (type)
    {
    case SEC_REVISION:
      if (contract->revisionCount >= LOGGER_CONTRACT_REVISIONS_MAX)
      {
        return reject(state, "too many revisions (limit %u)",
                      (unsigned)LOGGER_CONTRACT_REVISIONS_MAX);
      }

      for (index = 0; index < contract->revisionCount; index++)
      {
        if (strcmp(contract->revisions[index].id, id) == 0)
        {
          return reject(state, "duplicate revision id '%s'", id);
        }
      }

      index = contract->revisionCount++;
      copyField(contract->revisions[index].id, sizeof contract->revisions[index].id, id);
      break;

    case SEC_PLAN:
      if (contract->planCount >= LOGGER_CONTRACT_PLANS_MAX)
      {
        return reject(state, "too many plans (limit %u)", (unsigned)LOGGER_CONTRACT_PLANS_MAX);
      }

      for (index = 0; index < contract->planCount; index++)
      {
        if (strcmp(contract->plans[index].id, id) == 0)
        {
          return reject(state, "duplicate plan id '%s'", id);
        }
      }

      index = contract->planCount++;
      copyField(contract->plans[index].id, sizeof contract->plans[index].id, id);
      break;

    case SEC_RATE:
      if (contract->rateCount >= LOGGER_CONTRACT_RATES_MAX)
      {
        return reject(state, "too many rates (limit %u)", (unsigned)LOGGER_CONTRACT_RATES_MAX);
      }

      for (index = 0; index < contract->rateCount; index++)
      {
        if (strcmp(contract->rates[index].id, id) == 0)
        {
          return reject(state, "duplicate rate id '%s'", id);
        }
      }

      index = contract->rateCount++;
      copyField(contract->rates[index].id, sizeof contract->rates[index].id, id);
      break;

    case SEC_REGISTER:
      if (contract->registerCount >= LOGGER_CONTRACT_REGISTERS_MAX)
      {
        return reject(state, "too many register maps (limit %u)",
                      (unsigned)LOGGER_CONTRACT_REGISTERS_MAX);
      }

      for (index = 0; index < contract->registerCount; index++)
      {
        if (strcmp(contract->registers[index].id, id) == 0)
        {
          return reject(state, "duplicate register id '%s'", id);
        }
      }

      index = contract->registerCount++;
      copyField(contract->registers[index].id, sizeof contract->registers[index].id, id);
      break;

    case SEC_SCHEDULE:
      if (contract->scheduleCount >= LOGGER_CONTRACT_SCHEDULES_MAX)
      {
        return reject(state, "too many schedules (limit %u)",
                      (unsigned)LOGGER_CONTRACT_SCHEDULES_MAX);
      }

      for (index = 0; index < contract->scheduleCount; index++)
      {
        if (strcmp(contract->schedules[index].id, id) == 0)
        {
          return reject(state, "duplicate schedule id '%s'", id);
        }
      }

      index = contract->scheduleCount++;
      copyField(contract->schedules[index].id, sizeof contract->schedules[index].id, id);
      break;

    case SEC_CHARGE:
      if (contract->chargeCount >= LOGGER_CONTRACT_CHARGES_MAX)
      {
        return reject(state, "too many charges (limit %u)", (unsigned)LOGGER_CONTRACT_CHARGES_MAX);
      }

      for (index = 0; index < contract->chargeCount; index++)
      {
        if (strcmp(contract->charges[index].id, id) == 0)
        {
          return reject(state, "duplicate charge id '%s'", id);
        }
      }

      index = contract->chargeCount++;
      copyField(contract->charges[index].id, sizeof contract->charges[index].id, id);
      break;

    case SEC_TIER:
      if (contract->tierCount >= LOGGER_CONTRACT_TIERS_MAX)
      {
        return reject(state, "too many tiers (limit %u)", (unsigned)LOGGER_CONTRACT_TIERS_MAX);
      }

      for (index = 0; index < contract->tierCount; index++)
      {
        if (strcmp(contract->tiers[index].id, id) == 0)
        {
          return reject(state, "duplicate tier id '%s'", id);
        }
      }

      index = contract->tierCount++;
      copyField(contract->tiers[index].id, sizeof contract->tiers[index].id, id);
      break;

    case SEC_SETTLEMENT:
      if (contract->settlementCount >= LOGGER_CONTRACT_SETTLEMENTS_MAX)
      {
        return reject(state, "too many settlement rules (limit %u)",
                      (unsigned)LOGGER_CONTRACT_SETTLEMENTS_MAX);
      }

      for (index = 0; index < contract->settlementCount; index++)
      {
        if (strcmp(contract->settlements[index].id, id) == 0)
        {
          return reject(state, "duplicate settlement id '%s'", id);
        }
      }

      index = contract->settlementCount++;
      copyField(contract->settlements[index].id, sizeof contract->settlements[index].id, id);
      break;

    case SEC_DEMAND:
      if (contract->demandCount >= LOGGER_CONTRACT_DEMANDS_MAX)
      {
        return reject(state, "too many demand rules (limit %u)",
                      (unsigned)LOGGER_CONTRACT_DEMANDS_MAX);
      }

      for (index = 0; index < contract->demandCount; index++)
      {
        if (strcmp(contract->demands[index].id, id) == 0)
        {
          return reject(state, "duplicate demand id '%s'", id);
        }
      }

      index = contract->demandCount++;
      copyField(contract->demands[index].id, sizeof contract->demands[index].id, id);
      break;

    default:
      return reject(state, "internal section error");
    }

    state->type = type;
    state->objectIndex = index;
    state->records[state->recordCount].type = type;
    state->records[state->recordCount].index = index;
    state->records[state->recordCount].line = state->line;
    state->recordCount++;
    return true;
  }

  state->type = SEC_UNKNOWN;
  state->known = false;
  state->objectIndex = 0u;
  copyField(state->sectionName, sizeof state->sectionName, name);
  state->records[state->recordCount].type = SEC_UNKNOWN;
  state->records[state->recordCount].index = 0u;
  state->records[state->recordCount].line = state->line;
  state->recordCount++;
  return true;
}

//-- One key=value line of the current section.
static bool handleKey(ParseState* state, const char* key, const char* value)
{
  switch (state->type)
  {
  case SEC_CONTRACT:
    return handleContractKey(state, key, value);

  case SEC_REVISION:
    return handleRevisionKey(state, key, value);

  case SEC_PLAN:
    return handlePlanKey(state, key, value);

  case SEC_RATE:
    return handleRateKey(state, key, value);

  case SEC_REGISTER:
    return handleRegisterKey(state, key, value);

  case SEC_SCHEDULE:
    return handleScheduleKey(state, key, value);

  case SEC_CHARGE:
    return handleChargeKey(state, key, value);

  case SEC_TIER:
    return handleTierKey(state, key, value);

  case SEC_SETTLEMENT:
    return handleSettlementKey(state, key, value);

  case SEC_DEMAND:
    return handleDemandKey(state, key, value);

  default:
    return keepUnknown(state, key, value);
  }
}

static bool handleContractKey(ParseState* state, const char* key, const char* value)
{
  loggerContract* contract = state->contract;

  if (strcasecmp(key, "schemaVersion") == 0)
  {
    long parsed;

    if (!markKey(state, KEY_SCHEMA_VERSION, key))
    {
      return false;
    }

    if (!parseIntegral(value, &parsed) || (parsed < 1) || (parsed > 65535))
    {
      reject(state, "[Contract] schemaVersion must be a number");
      return false;
    }

    contract->schemaVersion = (uint16_t)parsed;

    if (contract->schemaVersion != 1u)
    {
      reject(state, "[Contract] unsupported schemaVersion %ld (this firmware reads version 1)",
             parsed);
      return false;
    }

    return true;
  }

  if (strcasecmp(key, "contractName") == 0)
  {
    return setText(state, KEY_CONTRACT_NAME, key, contract->contractName,
                   sizeof contract->contractName, value);
  }

  if (strcasecmp(key, "contractCurrency") == 0)
  {
    if (!markKey(state, KEY_CURRENCY, key))
    {
      return false;
    }

    if (strlen(value) != 3)
    {
      reject(state, "[Contract] contractCurrency must be a three letter ISO code");
      return false;
    }

    for (int position = 0; position < 3; position++)
    {
      if (!isalpha((unsigned char)value[position]))
      {
        reject(state, "[Contract] contractCurrency must be a three letter ISO code");
        return false;
      }
    }

    copyField(contract->contractCurrency, sizeof contract->contractCurrency, value);
    return true;
  }

  if (strcasecmp(key, "billingTimeZone") == 0)
  {
    return setText(state, KEY_TIMEZONE, key, contract->billingTimeZone,
                   sizeof contract->billingTimeZone, value);
  }

  if (strcasecmp(key, "defaultVatPercent") == 0)
  {
    return setDouble(state, KEY_DEFAULT_VAT, key, value, 0.0, 100.0, &contract->hasDefaultVat,
                     &contract->defaultVatPercent);
  }

  if (strcasecmp(key, "currencyDecimals") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_DECIMALS, key, value, 0, 6, &parsed))
    {
      return false;
    }

    contract->hasCurrencyDecimals = true;
    contract->currencyDecimals = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "roundingStage") == 0)
  {
    int index;

    static const char* const stages[2] = {"perLine", "invoiceTotal"};

    if (!setEnum(state, KEY_ROUNDING_STAGE, key, value, stages, 2, &index))
    {
      return false;
    }

    contract->roundingStage = (uint8_t)index;
    return true;
  }

  if (strcasecmp(key, "roundingMode") == 0)
  {
    int index;

    static const char* const modes[2] = {"halfUp", "halfEven"};

    if (!setEnum(state, KEY_ROUNDING_MODE, key, value, modes, 2, &index))
    {
      return false;
    }

    contract->roundingMode = (uint8_t)index;
    return true;
  }

  if (strcasecmp(key, "invoicePeriod") == 0)
  {
    return setText(state, KEY_INVOICE_PERIOD, key, contract->invoicePeriod,
                   sizeof contract->invoicePeriod, value);
  }

  if (strcasecmp(key, "invoiceAnchor") == 0)
  {
    return setText(state, KEY_INVOICE_ANCHOR, key, contract->invoiceAnchor,
                   sizeof contract->invoiceAnchor, value);
  }

  return keepUnknown(state, key, value);
}

static bool handleRevisionKey(ParseState* state, const char* key, const char* value)
{
  loggerContractRevision* revision = &state->contract->revisions[state->objectIndex];

  if (strcasecmp(key, "effectiveFrom") == 0)
  {
    int year;
    int month;
    int day;
    int hour;
    int minute;

    if (!markKey(state, KEY_EFFECTIVE_FROM, key))
    {
      return false;
    }

    if (!parseDateTimeText(value, &year, &month, &day, &hour, &minute))
    {
      reject(state, "[%s] effectiveFrom must be 'YYYY-MM-DD HH:mm'", state->sectionName);
      return false;
    }

    if (!copyField(revision->effectiveFromText, sizeof revision->effectiveFromText, value))
    {
      reject(state, "[%s] effectiveFrom too long", state->sectionName);
      return false;
    }

    revision->hasEffectiveFrom = true;
    return true;
  }

  if (strcasecmp(key, "effectiveOffsetMinutes") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_EFFECTIVE_OFFSET, key, value, -720, 840, &parsed))
    {
      return false;
    }

    revision->hasEffectiveOffset = true;
    revision->effectiveOffsetMinutes = (int16_t)parsed;
    return true;
  }

  if (strcasecmp(key, "importPlan") == 0)
  {
    return setIdField(state, KEY_IMPORT_PLAN, key, revision->importPlan,
                      sizeof revision->importPlan, value);
  }

  if (strcasecmp(key, "exportPlan") == 0)
  {
    return setIdField(state, KEY_EXPORT_PLAN, key, revision->exportPlan,
                      sizeof revision->exportPlan, value);
  }

  if (strcasecmp(key, "gasPlan") == 0)
  {
    return setIdField(state, KEY_GAS_PLAN, key, revision->gasPlan, sizeof revision->gasPlan, value);
  }

  if (strcasecmp(key, "chargeIds") == 0)
  {
    if (!markKey(state, KEY_CHARGE_IDS, key))
    {
      return false;
    }

    return parseIdList(state, key, value, revision->chargeIds, &revision->chargeCount);
  }

  if (strcasecmp(key, "removed") == 0)
  {
    int index;
    static const char* const answers[2] = {"false", "true"};

    if (!setEnum(state, KEY_REMOVED, key, value, answers, 2, &index))
    {
      return false;
    }

    revision->removed = (index == 1);
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handlePlanKey(ParseState* state, const char* key, const char* value)
{
  loggerContractPlan* plan = &state->contract->plans[state->objectIndex];

  if (strcasecmp(key, "channel") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHANNEL, key, value, channelNames, 3, &index))
    {
      return false;
    }

    plan->channel = (loggerContractChannel_t)index;
    return true;
  }

  if (strcasecmp(key, "pricingMode") == 0)
  {
    int index;

    if (!setEnum(state, KEY_PRICING_MODE, key, value, planModeNames, 4, &index))
    {
      return false;
    }

    plan->pricingMode = (loggerContractPlanMode_t)index;
    return true;
  }

  if (strcasecmp(key, "registerIds") == 0)
  {
    if (!markKey(state, KEY_REGISTER_IDS, key))
    {
      return false;
    }

    return parseIdList(state, key, value, plan->registerIds, &plan->registerCount);
  }

  if (strcasecmp(key, "rateId") == 0)
  {
    return setIdField(state, KEY_RATE_ID, key, plan->rateId, sizeof plan->rateId, value);
  }

  if (strcasecmp(key, "scheduleIds") == 0)
  {
    if (!markKey(state, KEY_SCHEDULE_IDS, key))
    {
      return false;
    }

    return parseIdList(state, key, value, plan->scheduleIds, &plan->scheduleCount);
  }

  if (strcasecmp(key, "settlementIntervalMinutes") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_SETTLEMENT_INTERVAL, key, value, 0, 1440, &parsed))
    {
      return false;
    }

    plan->settlementIntervalMinutes = (uint16_t)parsed;
    return true;
  }

  if (strcasecmp(key, "intervalAnchor") == 0)
  {
    return setText(state, KEY_INTERVAL_ANCHOR, key, plan->intervalAnchor,
                   sizeof plan->intervalAnchor, value);
  }

  if (strcasecmp(key, "sourceIntervalMapping") == 0)
  {
    return setText(state, KEY_SOURCE_MAPPING, key, plan->sourceIntervalMapping,
                   sizeof plan->sourceIntervalMapping, value);
  }

  if (strcasecmp(key, "gasDayStartHour") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_GAS_DAY_START, key, value, 0, 23, &parsed))
    {
      return false;
    }

    plan->hasGasDayStart = true;
    plan->gasDayStartHour = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "gasBillingUnit") == 0)
  {
    int index;

    if (!setEnum(state, KEY_GAS_BILLING_UNIT, key, value, unitNames, 4, &index))
    {
      return false;
    }

    plan->gasBillingUnit = (loggerContractUnit_t)index;
    return true;
  }

  if (strcasecmp(key, "gasVolumeCorrectionFactor") == 0)
  {
    return setDouble(state, KEY_GAS_CORRECTION, key, value, 0.0001, 10.0, &plan->hasGasCorrection,
                     &plan->gasVolumeCorrectionFactor);
  }

  if (strcasecmp(key, "gasEnergyPerCorrectedM3") == 0)
  {
    return setDouble(state, KEY_GAS_ENERGY_PER_M3, key, value, 0.0001, 1000.0,
                     &plan->hasGasEnergyPerM3, &plan->gasEnergyPerCorrectedM3);
  }

  if (strcasecmp(key, "missingPricePolicy") == 0)
  {
    int index;

    if (!setEnum(state, KEY_MISSING_PRICE, key, value, missingPolicyNames, 2, &index))
    {
      return false;
    }

    plan->missingPricePolicy = (loggerContractMissingPolicy_t)index;
    return true;
  }

  if (strcasecmp(key, "fallbackUnitRate") == 0)
  {
    return setDouble(state, KEY_FALLBACK_RATE, key, value, -1000.0, 1000.0,
                     &plan->hasFallbackUnitRate, &plan->fallbackUnitRate);
  }

  if (strcasecmp(key, "missingMeasurementPolicy") == 0)
  {
    int index;

    if (!setEnum(state, KEY_MISSING_MEASUREMENT, key, value, missingPolicyNames, 2, &index))
    {
      return false;
    }

    plan->missingMeasurementPolicy = (loggerContractMissingPolicy_t)index;
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handleRateKey(ParseState* state, const char* key, const char* value)
{
  loggerContractRate* rate = &state->contract->rates[state->objectIndex];

  if (strcasecmp(key, "unitRate") == 0)
  {
    return setDouble(state, KEY_UNIT_RATE, key, value, -10000.0, 10000.0, &rate->hasUnitRate,
                     &rate->unitRate);
  }

  if (strcasecmp(key, "rateUnit") == 0)
  {
    int index;

    if (!setEnum(state, KEY_RATE_UNIT, key, value, unitNames, 4, &index))
    {
      return false;
    }

    rate->rateUnit = (loggerContractUnit_t)index;
    return true;
  }

  if (strcasecmp(key, "priceBasis") == 0)
  {
    int index;

    if (!setEnum(state, KEY_PRICE_BASIS, key, value, basisNames, 3, &index))
    {
      return false;
    }

    rate->priceBasis = (loggerContractPriceBasis_t)index;
    return true;
  }

  if (strcasecmp(key, "priceSource") == 0)
  {
    return setText(state, KEY_PRICE_SOURCE, key, rate->priceSource, sizeof rate->priceSource,
                   value);
  }

  if (strcasecmp(key, "includedComponents") == 0)
  {
    if (!markKey(state, KEY_INCLUDED_COMPONENTS, key))
    {
      return false;
    }

    return parseComponents(state, key, value, &rate->includedComponents);
  }

  if (strcasecmp(key, "indexMultiplier") == 0)
  {
    return setDouble(state, KEY_INDEX_MULTIPLIER, key, value, -1000000.0, 1000000.0,
                     &rate->hasIndexMultiplier, &rate->indexMultiplier);
  }

  if (strcasecmp(key, "indexOffset") == 0)
  {
    return setDouble(state, KEY_INDEX_OFFSET, key, value, -1000000.0, 1000000.0,
                     &rate->hasIndexOffset, &rate->indexOffset);
  }

  if (strcasecmp(key, "rateFloor") == 0)
  {
    return setDouble(state, KEY_RATE_FLOOR, key, value, -1000.0, 1000.0, &rate->hasRateFloor,
                     &rate->rateFloor);
  }

  if (strcasecmp(key, "rateCap") == 0)
  {
    return setDouble(state, KEY_RATE_CAP, key, value, -1000.0, 1000.0, &rate->hasRateCap,
                     &rate->rateCap);
  }

  if (strcasecmp(key, "capStage") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CAP_STAGE, key, value, capStageNames, 3, &index))
    {
      return false;
    }

    rate->capStage = (uint8_t)index;
    return true;
  }

  if (strcasecmp(key, "vatPercentOverride") == 0)
  {
    return setDouble(state, KEY_VAT_OVERRIDE, key, value, 0.0, 100.0, &rate->hasVatOverride,
                     &rate->vatPercentOverride);
  }

  if (strcasecmp(key, "includedVatPercent") == 0)
  {
    return setDouble(state, KEY_INCLUDED_VAT, key, value, 0.0, 100.0, &rate->hasIncludedVat,
                     &rate->includedVatPercent);
  }

  if (strcasecmp(key, "taxTreatment") == 0)
  {
    int index;

    if (!setEnum(state, KEY_TAX_TREATMENT, key, value, taxNames, 4, &index))
    {
      return false;
    }

    rate->taxTreatment = (loggerContractTaxTreatment_t)index;
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handleRegisterKey(ParseState* state, const char* key, const char* value)
{
  loggerContractRegisterMap* map = &state->contract->registers[state->objectIndex];

  if (strcasecmp(key, "registerId") == 0)
  {
    if (!markKey(state, KEY_REGISTER_ID, key))
    {
      return false;
    }

    if (!isValidRegisterId(value))
    {
      reject(state, "[%s] registerId must be an OBIS code (digits, ':' and '-')",
             state->sectionName);
      return false;
    }

    return copyField(map->registerId, sizeof map->registerId, value);
  }

  if (strcasecmp(key, "rateId") == 0)
  {
    return setIdField(state, KEY_RATE_ID, key, map->rateId, sizeof map->rateId, value);
  }

  return keepUnknown(state, key, value);
}

static bool handleScheduleKey(ParseState* state, const char* key, const char* value)
{
  loggerContractSchedule* schedule = &state->contract->schedules[state->objectIndex];

  if (strcasecmp(key, "rateId") == 0)
  {
    return setIdField(state, KEY_RATE_ID, key, schedule->rateId, sizeof schedule->rateId, value);
  }

  if (strcasecmp(key, "weekdays") == 0)
  {
    uint8_t mask;

    if (!markKey(state, KEY_WEEKDAYS, key))
    {
      return false;
    }

    if (!parseWeekdays(value, &mask))
    {
      reject(state, "[%s] weekdays must be a list of mon,tue,wed,thu,fri,sat,sun",
             state->sectionName);
      return false;
    }

    schedule->weekdays = mask;
    return true;
  }

  if (strcasecmp(key, "localStartTime") == 0)
  {
    uint8_t hour;
    uint8_t minute;

    if (!markKey(state, KEY_LOCAL_START, key))
    {
      return false;
    }

    if (!parseClock(value, &hour, &minute))
    {
      reject(state, "[%s] localStartTime must be 'HH:MM'", state->sectionName);
      return false;
    }

    schedule->localStartTime[0] = (char)('0' + (hour / 10u));
    schedule->localStartTime[1] = (char)('0' + (hour % 10u));
    schedule->localStartTime[2] = ':';
    schedule->localStartTime[3] = (char)('0' + (minute / 10u));
    schedule->localStartTime[4] = (char)('0' + (minute % 10u));
    schedule->localStartTime[5] = '\0';
    return true;
  }

  if (strcasecmp(key, "localEndTime") == 0)
  {
    uint8_t hour;
    uint8_t minute;

    if (!markKey(state, KEY_LOCAL_END, key))
    {
      return false;
    }

    if (!parseClock(value, &hour, &minute))
    {
      reject(state, "[%s] localEndTime must be 'HH:MM'", state->sectionName);
      return false;
    }

    schedule->localEndTime[0] = (char)('0' + (hour / 10u));
    schedule->localEndTime[1] = (char)('0' + (hour % 10u));
    schedule->localEndTime[2] = ':';
    schedule->localEndTime[3] = (char)('0' + (minute / 10u));
    schedule->localEndTime[4] = (char)('0' + (minute % 10u));
    schedule->localEndTime[5] = '\0';
    return true;
  }

  if (strcasecmp(key, "holidayCalendar") == 0)
  {
    return setText(state, KEY_HOLIDAY_CALENDAR, key, schedule->holidayCalendar,
                   sizeof schedule->holidayCalendar, value);
  }

  if (strcasecmp(key, "holidayMode") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_HOLIDAY_MODE, key, value, 0, 3, &parsed))
    {
      return false;
    }

    schedule->holidayMode = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "rulePriority") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_RULE_PRIORITY, key, value, 0, 65535, &parsed))
    {
      return false;
    }

    schedule->rulePriority = (uint16_t)parsed;
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handleChargeKey(ParseState* state, const char* key, const char* value)
{
  loggerContractCharge* charge = &state->contract->charges[state->objectIndex];

  if (strcasecmp(key, "chargeName") == 0)
  {
    return setText(state, KEY_CHARGE_NAME, key, charge->chargeName, sizeof charge->chargeName,
                   value);
  }

  if (strcasecmp(key, "category") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHARGE_CATEGORY, key, value, categoryNames, 7, &index))
    {
      return false;
    }

    charge->category = (loggerContractChargeCategory_t)index;
    return true;
  }

  if (strcasecmp(key, "channel") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHANNEL, key, value, channelNames, 3, &index))
    {
      return false;
    }

    charge->channel = (loggerContractChannel_t)index;
    return true;
  }

  if (strcasecmp(key, "basis") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHARGE_BASIS, key, value, chargeBasisNames, 4, &index))
    {
      return false;
    }

    charge->basis = (loggerContractChargeBasis_t)index;
    return true;
  }

  if (strcasecmp(key, "amount") == 0)
  {
    return setDouble(state, KEY_CHARGE_AMOUNT, key, value, -1000000.0, 1000000.0,
                     &charge->hasAmount, &charge->amount);
  }

  if (strcasecmp(key, "unit") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHARGE_UNIT, key, value, unitNames, 4, &index))
    {
      return false;
    }

    charge->unit = (loggerContractUnit_t)index;
    return true;
  }

  if (strcasecmp(key, "period") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHARGE_PERIOD, key, value, periodNames, 4, &index))
    {
      return false;
    }

    charge->period = (loggerContractChargePeriod_t)index;
    return true;
  }

  if (strcasecmp(key, "proration") == 0)
  {
    int index;

    if (!setEnum(state, KEY_PRORATION, key, value, prorationNames, 3, &index))
    {
      return false;
    }

    charge->proration = (loggerContractProration_t)index;
    return true;
  }

  if (strcasecmp(key, "taxableComponents") == 0)
  {
    if (!markKey(state, KEY_TAXABLE_COMPONENTS, key))
    {
      return false;
    }

    return parseComponents(state, key, value, &charge->taxableComponents);
  }

  if (strcasecmp(key, "levyPercent") == 0)
  {
    return setDouble(state, KEY_LEVY_PERCENT, key, value, 0.0, 100.0, &charge->hasLevyPercent,
                     &charge->levyPercent);
  }

  if (strcasecmp(key, "taxTreatment") == 0)
  {
    int index;

    if (!setEnum(state, KEY_TAX_TREATMENT, key, value, taxNames, 4, &index))
    {
      return false;
    }

    charge->taxTreatment = (loggerContractTaxTreatment_t)index;
    return true;
  }

  if (strcasecmp(key, "vatPercentOverride") == 0)
  {
    return setDouble(state, KEY_VAT_OVERRIDE, key, value, 0.0, 100.0, &charge->hasVatOverride,
                     &charge->vatPercentOverride);
  }

  if (strcasecmp(key, "effectiveFrom") == 0)
  {
    int64_t resolved;

    if (!markKey(state, KEY_EFFECTIVE_FROM, key))
    {
      return false;
    }

    if (!loggerContractResolveLocalTime(value, LOGGER_CONTRACT_NO_OFFSET, &resolved))
    {
      reject(state, "[%s] effectiveFrom must be 'YYYY-MM-DD HH:mm' and a real local time",
             state->sectionName);
      return false;
    }

    charge->hasEffectiveFrom = true;
    charge->effectiveFromUnix = resolved;
    return true;
  }

  if (strcasecmp(key, "effectiveUntil") == 0)
  {
    int64_t resolved;

    if (!markKey(state, KEY_EFFECTIVE_UNTIL, key))
    {
      return false;
    }

    if (!loggerContractResolveLocalTime(value, LOGGER_CONTRACT_NO_OFFSET, &resolved))
    {
      reject(state, "[%s] effectiveUntil must be 'YYYY-MM-DD HH:mm' and a real local time",
             state->sectionName);
      return false;
    }

    charge->hasEffectiveUntil = true;
    charge->effectiveUntilUnix = resolved;
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handleTierKey(ParseState* state, const char* key, const char* value)
{
  loggerContractTier* tier = &state->contract->tiers[state->objectIndex];

  if (strcasecmp(key, "channel") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHANNEL, key, value, channelNames, 3, &index))
    {
      return false;
    }

    tier->channel = (loggerContractChannel_t)index;
    return true;
  }

  if (strcasecmp(key, "tierStart") == 0)
  {
    return setDouble(state, KEY_TIER_START, key, value, 0.0, 1000000.0, &tier->hasTierStart,
                     &tier->tierStart);
  }

  if (strcasecmp(key, "tierEnd") == 0)
  {
    return setDouble(state, KEY_TIER_END, key, value, 0.0001, 1000000.0, &tier->hasTierEnd,
                     &tier->tierEnd);
  }

  if (strcasecmp(key, "tierRate") == 0)
  {
    return setDouble(state, KEY_TIER_RATE, key, value, -1000.0, 1000.0, &tier->hasTierRate,
                     &tier->tierRate);
  }

  if (strcasecmp(key, "tierMethod") == 0)
  {
    int index;

    if (!setEnum(state, KEY_TIER_METHOD, key, value, tierMethodNames, 2, &index))
    {
      return false;
    }

    tier->tierMethod = (loggerContractTierMethod_t)index;
    return true;
  }

  if (strcasecmp(key, "period") == 0)
  {
    int index;

    if (!setEnum(state, KEY_TIER_PERIOD, key, value, periodNames, 4, &index))
    {
      return false;
    }

    tier->tierPeriod = (loggerContractChargePeriod_t)index;
    return true;
  }

  if (strcasecmp(key, "unit") == 0)
  {
    int index;

    if (!setEnum(state, KEY_CHARGE_UNIT, key, value, unitNames, 4, &index))
    {
      return false;
    }

    tier->unit = (loggerContractUnit_t)index;
    return true;
  }

  return keepUnknown(state, key, value);
}

static bool handleSettlementKey(ParseState* state, const char* key, const char* value)
{
  loggerContractSettlement* settlement = &state->contract->settlements[state->objectIndex];

  if (strcasecmp(key, "nettingMode") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_NETTING_MODE, key, value, 0, 255, &parsed))
    {
      return false;
    }

    settlement->nettingMode = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "nettingPeriod") == 0)
  {
    int index;

    if (!setEnum(state, KEY_NETTING_PERIOD, key, value, periodNames, 4, &index))
    {
      return false;
    }

    settlement->nettingPeriod = (loggerContractChargePeriod_t)index;
    return true;
  }

  if (strcasecmp(key, "nettingOrder") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_NETTING_ORDER, key, value, 0, 255, &parsed))
    {
      return false;
    }

    settlement->nettingOrder = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "nettingRateMethod") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_NETTING_RATE_METHOD, key, value, 0, 255, &parsed))
    {
      return false;
    }

    settlement->nettingRateMethod = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "surplusExportRate") == 0)
  {
    return setDouble(state, KEY_SURPLUS_RATE, key, value, -1000.0, 1000.0,
                     &settlement->hasSurplusExportRate, &settlement->surplusExportRate);
  }

  if (strcasecmp(key, "exportFeeRule") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_EXPORT_FEE_RULE, key, value, 0, 3, &parsed))
    {
      return false;
    }

    settlement->exportFeeRule = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "exportFeeBasis") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_EXPORT_FEE_BASIS, key, value, 0, 1, &parsed))
    {
      return false;
    }

    settlement->exportFeeBasis = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "exportFeeAmount") == 0)
  {
    return setDouble(state, KEY_EXPORT_FEE_AMOUNT, key, value, -1000000.0, 1000000.0,
                     &settlement->hasExportFeeAmount, &settlement->exportFeeAmount);
  }

  return keepUnknown(state, key, value);
}

static bool handleDemandKey(ParseState* state, const char* key, const char* value)
{
  loggerContractDemand* demand = &state->contract->demands[state->objectIndex];

  if (strcasecmp(key, "demandWindowMinutes") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_DEMAND_WINDOW, key, value, 1, 1440, &parsed))
    {
      return false;
    }

    demand->demandWindowMinutes = (uint16_t)parsed;
    return true;
  }

  if (strcasecmp(key, "demandSelection") == 0)
  {
    long parsed;

    if (!setInt(state, KEY_DEMAND_SELECTION, key, value, 0, 255, &parsed))
    {
      return false;
    }

    demand->demandSelection = (uint8_t)parsed;
    return true;
  }

  if (strcasecmp(key, "minimumDemandKw") == 0)
  {
    return setDouble(state, KEY_MINIMUM_DEMAND, key, value, 0.0, 1000000.0,
                     &demand->hasMinimumDemandKw, &demand->minimumDemandKw);
  }

  return keepUnknown(state, key, value);
}

//-- --------------------------------------------------------------------------
//-- The validator
//-- --------------------------------------------------------------------------

//-- The index of one object by id (-1 when unknown).
static int findPlanIndex(const loggerContract* contract, const char* id)
{
  for (uint8_t index = 0; index < contract->planCount; index++)
  {
    if (strcmp(contract->plans[index].id, id) == 0)
    {
      return (int)index;
    }
  }

  return -1;
}

static int findRateIndex(const loggerContract* contract, const char* id)
{
  for (uint8_t index = 0; index < contract->rateCount; index++)
  {
    if (strcmp(contract->rates[index].id, id) == 0)
    {
      return (int)index;
    }
  }

  return -1;
}

static int findRegisterIndex(const loggerContract* contract, const char* id)
{
  for (uint8_t index = 0; index < contract->registerCount; index++)
  {
    if (strcmp(contract->registers[index].id, id) == 0)
    {
      return (int)index;
    }
  }

  return -1;
}

static int findScheduleIndex(const loggerContract* contract, const char* id)
{
  for (uint8_t index = 0; index < contract->scheduleCount; index++)
  {
    if (strcmp(contract->schedules[index].id, id) == 0)
    {
      return (int)index;
    }
  }

  return -1;
}

static int findChargeIndex(const loggerContract* contract, const char* id)
{
  for (uint8_t index = 0; index < contract->chargeCount; index++)
  {
    if (strcmp(contract->charges[index].id, id) == 0)
    {
      return (int)index;
    }
  }

  return -1;
}

//-- The minute intervals one schedule rule covers; a window that wraps
//-- midnight splits into two intervals.
static uint8_t scheduleIntervals(const loggerContractSchedule* rule, int starts[2], int ends[2])
{
  //-- Both time fields are two-digit HH:mm; the format was validated when
  //-- the rule parsed, so the digits are guaranteed to be present here.
  uint8_t startHour = 0;
  uint8_t startMinute = 0;
  uint8_t endHour = 0;
  uint8_t endMinute = 0;
  parseClock(rule->localStartTime, &startHour, &startMinute);
  parseClock(rule->localEndTime, &endHour, &endMinute);
  int start = startHour * 60 + startMinute;
  int end = endHour * 60 + endMinute;

  if (start == end)
  {
    starts[0] = 0;
    ends[0] = 0;
    return 0;
  }

  if (start < end)
  {
    starts[0] = start;
    ends[0] = end;
    return 1;
  }

  starts[0] = start;
  ends[0] = 1440;
  starts[1] = 0;
  ends[1] = end;
  return 2;
}

//-- True when two rules share a weekday and their minute intervals
//-- intersect.
static bool schedulesOverlap(const loggerContractSchedule* first,
                             const loggerContractSchedule* second)
{
  if ((first->weekdays & second->weekdays) == 0u)
  {
    return false;
  }

  int firstStarts[2];
  int firstEnds[2];
  int secondStarts[2];
  int secondEnds[2];
  uint8_t firstCount = scheduleIntervals(first, firstStarts, firstEnds);
  uint8_t secondCount = scheduleIntervals(second, secondStarts, secondEnds);

  for (uint8_t firstIndex = 0; firstIndex < firstCount; firstIndex++)
  {
    for (uint8_t secondIndex = 0; secondIndex < secondCount; secondIndex++)
    {
      int overlapStart = (firstStarts[firstIndex] > secondStarts[secondIndex])
                             ? firstStarts[firstIndex]
                             : secondStarts[secondIndex];
      int overlapEnd = (firstEnds[firstIndex] < secondEnds[secondIndex]) ? firstEnds[firstIndex]
                                                                         : secondEnds[secondIndex];

      if (overlapStart < overlapEnd)
      {
        return true;
      }
    }
  }

  return false;
}

//-- The all-or-nothing validation pass: reference resolution, the enabled
//-- object checks (unsupported rules requested by an enabled plan are
//-- refused with an explicit reason), schedule and tier consistency and the
//-- revision activation instants.
static bool validateModel(ParseState* state)
{
  loggerContract* contract = state->contract;

  if (contract->revisionCount == 0u)
  {
    reject(state, "the document needs at least one revision");
    return false;
  }

  if (contract->contractCurrency[0] == '\0')
  {
    copyField(contract->contractCurrency, sizeof contract->contractCurrency, "EUR");
  }

  if (!contract->hasCurrencyDecimals)
  {
    contract->currencyDecimals = 2u;
  }

  //-- Which objects an enabled revision reaches (the ones whose unsupported
  //-- rules the firmware must refuse rather than silently ignore).
  uint32_t planMask = 0u;
  uint64_t rateMask = 0u;
  uint16_t scheduleMask = 0u;

  for (uint8_t revision = 0; revision < contract->revisionCount; revision++)
  {
    const char* planIds[3] = {contract->revisions[revision].importPlan,
                              contract->revisions[revision].exportPlan,
                              contract->revisions[revision].gasPlan};

    for (uint8_t channel = 0; channel < 3; channel++)
    {
      if (planIds[channel][0] == '\0')
      {
        continue;
      }

      int planIndex = findPlanIndex(contract, planIds[channel]);

      if (planIndex < 0)
      {
        return rejectObj(state, SEC_REVISION, revision, "%sPlan '%s' not found",
                         (channel == 0)   ? "import"
                         : (channel == 1) ? "export"
                                          : "gas",
                         planIds[channel]);
      }

      if (contract->plans[planIndex].channel != (loggerContractChannel_t)channel)
      {
        return rejectObj(state, SEC_REVISION, revision, "%sPlan '%s' is a %s plan",
                         (channel == 0)   ? "import"
                         : (channel == 1) ? "export"
                                          : "gas",
                         planIds[channel], channelNames[contract->plans[planIndex].channel]);
      }

      planMask |= (1u << planIndex);
    }
  }

  //-- Structural checks for every plan: an inactive plan may sit unused,
  //-- but a plan that exists must not contradict itself (its references
  //-- resolve, its registers belong to its channel, its gas unit carries
  //-- its conversion figure, its fallback policy carries its rate).
  for (uint8_t plan = 0; plan < contract->planCount; plan++)
  {
    const loggerContractPlan* entry = &contract->plans[plan];

    switch (entry->pricingMode)
    {
    case LOGGER_CONTRACT_MODE_FIXED:
    {
      int rateIndex = findRateIndex(contract, entry->rateId);

      if ((entry->rateId[0] == '\0') || (rateIndex < 0))
      {
        return rejectObj(state, SEC_PLAN, plan, "rateId '%s' not found", entry->rateId);
      }

      break;
    }

    case LOGGER_CONTRACT_MODE_REGISTER:
    {
      if (entry->registerCount == 0u)
      {
        return rejectObj(state, SEC_PLAN, plan, "register mode needs at least one registerIds");
      }

      loggerContractUnit_t unitConsistent = LOGGER_CONTRACT_UNIT_KWH;
      bool hasUnitConsistent = false;

      for (uint8_t position = 0; position < entry->registerCount; position++)
      {
        int registerIndex = findRegisterIndex(contract, entry->registerIds[position]);

        if (registerIndex < 0)
        {
          return rejectObj(state, SEC_PLAN, plan, "registerId '%s' not found",
                           entry->registerIds[position]);
        }

        const loggerContractRegisterMap* map = &contract->registers[registerIndex];
        int slot = registerSlotOf(map->registerId);
        bool slotAllowed = (entry->channel == LOGGER_CONTRACT_CHANNEL_GAS) ? (slot == 4)
                           : (entry->channel == LOGGER_CONTRACT_CHANNEL_IMPORT)
                               ? ((slot == 0) || (slot == 1))
                               : ((slot == 2) || (slot == 3));

        if (!slotAllowed)
        {
          return rejectObj(state, SEC_PLAN, plan,
                           "register '%s' (OBIS %s) does not belong to the %s registers", map->id,
                           map->registerId, channelNames[entry->channel]);
        }

        int rateIndex = findRateIndex(contract, map->rateId);

        if (rateIndex < 0)
        {
          return rejectObj(state, SEC_PLAN, plan,
                           "register '%s' references rate '%s' which "
                           "is not found",
                           entry->registerIds[position], map->rateId);
        }

        if (position == 0u)
        {
          unitConsistent = contract->rates[rateIndex].rateUnit;
          hasUnitConsistent = true;
        }
        else if (hasUnitConsistent && (contract->rates[rateIndex].rateUnit != unitConsistent))
        {
          return rejectObj(state, SEC_PLAN, plan,
                           "all rates of a register plan must share one rateUnit");
        }
      }

      break;
    }

    case LOGGER_CONTRACT_MODE_SCHEDULE:
    {
      if (entry->scheduleCount == 0u)
      {
        return rejectObj(state, SEC_PLAN, plan, "schedule mode needs at least one scheduleIds");
      }

      for (uint8_t position = 0; position < entry->scheduleCount; position++)
      {
        int scheduleIndex = findScheduleIndex(contract, entry->scheduleIds[position]);

        if (scheduleIndex < 0)
        {
          return rejectObj(state, SEC_PLAN, plan, "scheduleId '%s' not found",
                           entry->scheduleIds[position]);
        }
      }

      break;
    }

    case LOGGER_CONTRACT_MODE_DYNAMIC:
      break;
    }

    if ((entry->channel == LOGGER_CONTRACT_CHANNEL_GAS) &&
        (entry->gasBillingUnit != LOGGER_CONTRACT_UNIT_M3) && (!entry->hasGasEnergyPerM3))
    {
      return rejectObj(state, SEC_PLAN, plan,
                       "gasEnergyPerCorrectedM3 is required when the billing unit is not m3");
    }

    if ((entry->missingPricePolicy == LOGGER_CONTRACT_MISSING_FALLBACK) &&
        (!entry->hasFallbackUnitRate))
    {
      return rejectObj(state, SEC_PLAN, plan,
                       "missingPricePolicy 'fallback' needs fallbackUnitRate");
    }

    if ((entry->settlementIntervalMinutes != 0u) &&
        (entry->pricingMode != LOGGER_CONTRACT_MODE_DYNAMIC))
    {
      return rejectObj(state, SEC_PLAN, plan,
                       "settlementIntervalMinutes only applies to dynamic plans");
    }
  }

  //-- The rates and schedules the enabled plans reach (the unsupported-rule
  //-- checks below only refuse what an enabled plan actually requests).
  for (uint8_t plan = 0; plan < contract->planCount; plan++)
  {
    if ((planMask & (1u << plan)) == 0u)
    {
      continue;
    }

    const loggerContractPlan* entry = &contract->plans[plan];

    if (entry->pricingMode == LOGGER_CONTRACT_MODE_FIXED)
    {
      int rateIndex = findRateIndex(contract, entry->rateId);

      if (rateIndex >= 0)
      {
        rateMask |= ((uint64_t)1u << rateIndex);
      }
    }
    else if (entry->pricingMode == LOGGER_CONTRACT_MODE_REGISTER)
    {
      for (uint8_t position = 0; position < entry->registerCount; position++)
      {
        int registerIndex = findRegisterIndex(contract, entry->registerIds[position]);

        if (registerIndex < 0)
        {
          continue;
        }

        int rateIndex = findRateIndex(contract, contract->registers[registerIndex].rateId);

        if (rateIndex >= 0)
        {
          rateMask |= ((uint64_t)1u << rateIndex);
        }
      }
    }
    else if (entry->pricingMode == LOGGER_CONTRACT_MODE_SCHEDULE)
    {
      for (uint8_t position = 0; position < entry->scheduleCount; position++)
      {
        int scheduleIndex = findScheduleIndex(contract, entry->scheduleIds[position]);

        if (scheduleIndex >= 0)
        {
          scheduleMask |= (uint16_t)(1u << scheduleIndex);
        }
      }
    }
  }

  //-- Rates.
  for (uint8_t rate = 0; rate < contract->rateCount; rate++)
  {
    const loggerContractRate* entry = &contract->rates[rate];
    bool enabled = ((rateMask & ((uint64_t)1u << rate)) != 0u);

    if (enabled && (entry->priceBasis == LOGGER_CONTRACT_BASIS_MARKET))
    {
      return rejectObj(state, SEC_RATE, rate,
                       "market price basis is not supported by this firmware version");
    }

    if (enabled && (entry->hasIndexMultiplier || entry->hasIndexOffset))
    {
      return rejectObj(state, SEC_RATE, rate,
                       "indexed prices are not supported by this firmware version");
    }

    //-- A rate without an amount must never price as zero.
    if (enabled && !entry->hasUnitRate)
    {
      return rejectObj(state, SEC_RATE, rate, "unitRate is required");
    }

    if (entry->hasRateFloor && entry->hasRateCap && (entry->rateFloor > entry->rateCap))
    {
      return rejectObj(state, SEC_RATE, rate, "rateFloor must not exceed rateCap");
    }

    if ((entry->priceBasis == LOGGER_CONTRACT_BASIS_RETAIL) &&
        (entry->taxTreatment == LOGGER_CONTRACT_TAX_ADD) && (!entry->hasVatOverride) &&
        (!contract->hasDefaultVat))
    {
      return rejectObj(state, SEC_RATE, rate,
                       "defaultVatPercent or vatPercentOverride is required for a retail rate "
                       "with taxTreatment 'add'");
    }
  }

  //-- Schedules: rate reference, holiday support and equal-priority overlaps
  //-- inside one plan.
  for (uint8_t schedule = 0; schedule < contract->scheduleCount; schedule++)
  {
    const loggerContractSchedule* entry = &contract->schedules[schedule];
    int rateIndex = findRateIndex(contract, entry->rateId);

    if ((entry->rateId[0] == '\0') || (rateIndex < 0))
    {
      return rejectObj(state, SEC_SCHEDULE, schedule, "rateId '%s' not found", entry->rateId);
    }

    if (((scheduleMask & (uint16_t)(1u << schedule)) != 0u) && (entry->holidayMode != 0u))
    {
      return rejectObj(state, SEC_SCHEDULE, schedule,
                       "holiday-specific schedules are not supported by this firmware version "
                       "(holidayMode must be 0)");
    }

    if ((entry->localStartTime[0] == '\0') || (entry->localEndTime[0] == '\0'))
    {
      return rejectObj(state, SEC_SCHEDULE, schedule,
                       "schedules need localStartTime and localEndTime");
    }

    uint8_t startHour = 0u;
    uint8_t startMinute = 0u;
    uint8_t endHour = 0u;
    uint8_t endMinute = 0u;

    if (!parseClock(entry->localStartTime, &startHour, &startMinute) ||
        !parseClock(entry->localEndTime, &endHour, &endMinute))
    {
      return rejectObj(state, SEC_SCHEDULE, schedule,
                       "localStartTime and localEndTime must be 'HH:MM'");
    }
  }

  for (uint8_t plan = 0; plan < contract->planCount; plan++)
  {
    const loggerContractPlan* entry = &contract->plans[plan];

    if (entry->pricingMode != LOGGER_CONTRACT_MODE_SCHEDULE)
    {
      continue;
    }

    for (uint8_t first = 0; first < entry->scheduleCount; first++)
    {
      for (uint8_t second = first + 1; second < entry->scheduleCount; second++)
      {
        int firstIndex = findScheduleIndex(contract, entry->scheduleIds[first]);
        int secondIndex = findScheduleIndex(contract, entry->scheduleIds[second]);

        if ((firstIndex < 0) || (secondIndex < 0))
        {
          continue;
        }

        const loggerContractSchedule* firstRule = &contract->schedules[firstIndex];
        const loggerContractSchedule* secondRule = &contract->schedules[secondIndex];

        if ((firstRule->rulePriority == secondRule->rulePriority) &&
            schedulesOverlap(firstRule, secondRule))
        {
          return rejectObj(state, SEC_PLAN, plan,
                           "schedules '%s' and '%s' overlap on the same days with the same "
                           "rulePriority",
                           firstRule->id, secondRule->id);
        }
      }
    }
  }

  //-- Charges.
  for (uint8_t charge = 0; charge < contract->chargeCount; charge++)
  {
    const loggerContractCharge* entry = &contract->charges[charge];

    switch (entry->basis)
    {
    case LOGGER_CONTRACT_CHARGE_UNIT:
      if (!entry->hasAmount)
      {
        return rejectObj(state, SEC_CHARGE, charge, "unit charges need an amount");
      }

      if ((entry->unit == LOGGER_CONTRACT_UNIT_KWH) || (entry->unit == LOGGER_CONTRACT_UNIT_MWH))
      {
        if (entry->channel == LOGGER_CONTRACT_CHANNEL_GAS)
        {
          return rejectObj(state, SEC_CHARGE, charge, "a gas charge cannot be priced per kWh");
        }
      }
      else if ((entry->channel != LOGGER_CONTRACT_CHANNEL_GAS))
      {
        return rejectObj(state, SEC_CHARGE, charge,
                         "an electricity charge cannot be priced per gas volume");
      }

      break;

    case LOGGER_CONTRACT_CHARGE_RECURRING:
      if (!entry->hasAmount)
      {
        return rejectObj(state, SEC_CHARGE, charge, "recurring charges need an amount");
      }

      break;

    case LOGGER_CONTRACT_CHARGE_LEVY:
      if ((entry->taxableComponents == 0u) || (!entry->hasLevyPercent))
      {
        return rejectObj(state, SEC_CHARGE, charge,
                         "levy charges need taxableComponents and levyPercent");
      }

      break;

    case LOGGER_CONTRACT_CHARGE_ADJUSTMENT:
      if (!entry->hasAmount)
      {
        return rejectObj(state, SEC_CHARGE, charge, "adjustments need an amount");
      }

      break;
    }

    if (entry->hasEffectiveFrom && entry->hasEffectiveUntil &&
        (entry->effectiveFromUnix >= entry->effectiveUntilUnix))
    {
      return rejectObj(state, SEC_CHARGE, charge, "effectiveFrom must be before effectiveUntil");
    }

    if ((entry->taxTreatment == LOGGER_CONTRACT_TAX_ADD) && (!entry->hasVatOverride) &&
        (!contract->hasDefaultVat))
    {
      return rejectObj(state, SEC_CHARGE, charge,
                       "defaultVatPercent or vatPercentOverride is required for taxTreatment "
                       "'add'");
    }
  }

  //-- Tiers: every (channel, method, period) group tiles its quantity axis
  //-- without gaps or overlaps and ends open.
  for (uint8_t group = 0; group < contract->tierCount; group++)
  {
    uint8_t members[LOGGER_CONTRACT_TIERS_MAX];
    uint8_t memberCount = 0u;

    for (uint8_t candidate = 0; candidate < contract->tierCount; candidate++)
    {
      const loggerContractTier* first = &contract->tiers[group];
      const loggerContractTier* second = &contract->tiers[candidate];

      if ((first->channel == second->channel) && (first->tierMethod == second->tierMethod) &&
          (first->tierPeriod == second->tierPeriod))
      {
        members[memberCount++] = candidate;
      }
    }

    if (memberCount == 0u)
    {
      continue;
    }

    //-- Insertion sort by the tier start.
    for (uint8_t index = 1; index < memberCount; index++)
    {
      uint8_t key = members[index];
      int8_t position = (int8_t)index - 1;

      while ((position >= 0) &&
             (contract->tiers[members[position]].hasTierStart
                  ? contract->tiers[members[position]].tierStart
                  : 0.0) >
                 (contract->tiers[key].hasTierStart ? contract->tiers[key].tierStart : 0.0))
      {
        members[position + 1] = members[position];
        position--;
      }

      members[position + 1] = key;
    }

    for (uint8_t position = 0; position < memberCount; position++)
    {
      const loggerContractTier* entry = &contract->tiers[members[position]];

      if (!entry->hasTierRate)
      {
        return rejectObj(state, SEC_TIER, members[position], "tiers need a tierRate");
      }

      double start = entry->hasTierStart ? entry->tierStart : 0.0;

      if (position == 0u)
      {
        if (start != 0.0)
        {
          return rejectObj(state, SEC_TIER, members[position],
                           "the first tier of a group must start at 0");
        }
      }
      else
      {
        const loggerContractTier* previous = &contract->tiers[members[position - 1]];

        if (!previous->hasTierEnd)
        {
          return rejectObj(state, SEC_TIER, members[position],
                           "tier '%s' follows an open-ended tier", entry->id);
        }

        if (start != previous->tierEnd)
        {
          return rejectObj(state, SEC_TIER, members[position],
                           "tiers must tile without gaps or overlaps (starts at %g after %g)",
                           start, previous->tierEnd);
        }
      }

      if ((position + 1u == memberCount) && entry->hasTierEnd)
      {
        return rejectObj(state, SEC_TIER, members[position],
                         "the last tier of a group must be open-ended");
      }
    }
  }

  //-- Settlement: netting is a requested calculation the firmware cannot
  //-- run; refuse it explicitly instead of silently not netting.
  for (uint8_t settlement = 0; settlement < contract->settlementCount; settlement++)
  {
    if (contract->settlements[settlement].nettingMode != 0u)
    {
      return rejectObj(state, SEC_SETTLEMENT, settlement,
                       "netting is not supported by this firmware version (nettingMode must "
                       "be 0)");
    }
  }

  //-- Revisions: resolve the activation instants and the plan references.
  for (uint8_t revision = 0; revision < contract->revisionCount; revision++)
  {
    loggerContractRevision* entry = &contract->revisions[revision];

    if (entry->hasEffectiveFrom)
    {
      int16_t offset =
          entry->hasEffectiveOffset ? entry->effectiveOffsetMinutes : LOGGER_CONTRACT_NO_OFFSET;
      int64_t resolved = 0;

      if (!loggerContractResolveLocalTime(entry->effectiveFromText, offset, &resolved))
      {
        return rejectObj(state, SEC_REVISION, revision,
                         "effectiveFrom '%s' is not a resolvable local time (an ambiguous "
                         "autumn hour needs effectiveOffsetMinutes; a spring-forward hour "
                         "does not exist)",
                         entry->effectiveFromText);
      }

      entry->effectiveFromUnix = resolved;
    }

    if (entry->removed && ((entry->importPlan[0] != '\0') || (entry->exportPlan[0] != '\0') ||
                           (entry->gasPlan[0] != '\0') || (entry->chargeCount != 0u)))
    {
      return rejectObj(state, SEC_REVISION, revision,
                       "a removed revision has no plans and no chargeIds");
    }

    for (uint8_t charge = 0; charge < entry->chargeCount; charge++)
    {
      int chargeIndex = findChargeIndex(contract, entry->chargeIds[charge]);

      if (chargeIndex < 0)
      {
        return rejectObj(state, SEC_REVISION, revision, "chargeId '%s' not found",
                         entry->chargeIds[charge]);
      }

      const loggerContractCharge* chargeEntry = &contract->charges[chargeIndex];

      if ((chargeEntry->basis == LOGGER_CONTRACT_CHARGE_UNIT) &&
          (chargeEntry->channel == LOGGER_CONTRACT_CHANNEL_GAS) && (entry->gasPlan[0] != '\0'))
      {
        const loggerContractPlan* gasPlan = loggerContractFindPlan(contract, entry->gasPlan);

        if ((gasPlan != NULL) && (chargeEntry->unit != gasPlan->gasBillingUnit))
        {
          return rejectObj(state, SEC_REVISION, revision,
                           "gas unit charge '%s' must be priced per the gas billing unit (%s)",
                           chargeEntry->id, unitNames[gasPlan->gasBillingUnit]);
        }
      }
    }

    for (uint8_t other = 0; other < revision; other++)
    {
      const loggerContractRevision* previous = &contract->revisions[other];
      int64_t firstFrom = previous->hasEffectiveFrom ? previous->effectiveFromUnix : 0;
      int64_t secondFrom = entry->hasEffectiveFrom ? entry->effectiveFromUnix : 0;

      if (firstFrom == secondFrom)
      {
        return rejectObj(state, SEC_REVISION, revision,
                         "revisions '%s' and '%s' activate at the same instant", previous->id,
                         entry->id);
      }
    }
  }

  return true;
}

//-- --------------------------------------------------------------------------
//-- The parse entry point
//-- --------------------------------------------------------------------------

esp_err_t loggerContractParse(const char* text, size_t length, loggerContract* outContract,
                              loggerContractParseResult* outResult)
{
  if ((text == NULL) || (outContract == NULL) || (outResult == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  memset(outResult, 0, sizeof *outResult);
  outResult->ok = true;
  memset(outContract, 0, sizeof *outContract);

  if (length == 0)
  {
    outResult->ok = false;
    copyField(outResult->problem, sizeof outResult->problem, "empty document");
    return ESP_OK;
  }

  if (length > LOGGER_CONTRACT_FILE_MAX_BYTES)
  {
    outResult->ok = false;
    copyField(outResult->problem, sizeof outResult->problem, "document over the size limit");
    return ESP_OK;
  }

  ParseState state;
  memset(&state, 0, sizeof state);
  state.contract = outContract;
  state.result = outResult;
  state.type = SEC_UNKNOWN;

  //-- A working copy: the parser trims and splits lines in place.
  char* buffer = (char*)malloc(length + 1);

  if (buffer == NULL)
  {
    return ESP_ERR_NO_MEM;
  }

  memcpy(buffer, text, length);
  buffer[length] = '\0';

  //-- Strip a UTF-8 BOM.
  char* cursor = buffer;

  if ((length >= 3u) && ((unsigned char)buffer[0] == 0xEFu) &&
      ((unsigned char)buffer[1] == 0xBBu) && ((unsigned char)buffer[2] == 0xBFu))
  {
    cursor += 3;
  }

  uint16_t lineNumber = 0u;
  bool sawSection = false;

  for (char* line = cursor;;)
  {
    char* newline = strchr(line, '\n');
    size_t rawLength = (newline != NULL) ? (size_t)(newline - line) : strlen(line);

    if ((rawLength > 0) && (line[rawLength - 1] == '\r'))
    {
      rawLength--;
    }

    lineNumber++;
    state.line = lineNumber;

    if (rawLength > LOGGER_CONTRACT_LINE_MAX)
    {
      reject(&state, "line %u is longer than the limit", lineNumber);
      break;
    }

    //-- Trim the line into a scratch buffer (the key/value pointers below
    //-- live inside it and stay writable for the in-place list splitting).
    char trimmed[LOGGER_CONTRACT_LINE_MAX + 1];
    memcpy(trimmed, line, rawLength);
    trimmed[rawLength] = '\0';

    char* start = trimmed;

    while (isspace((unsigned char)*start))
    {
      start++;
    }

    char* end = start + strlen(start);

    while ((end > start) && isspace((unsigned char)end[-1]))
    {
      end--;
    }

    *end = '\0';

    if ((start[0] == '\0') || (start[0] == ';'))
    {
      //-- Empty line or whole-line comment.
    }
    else if (start[0] == '[')
    {
      size_t nameLength = strlen(start);

      if ((nameLength < 3) || (start[nameLength - 1] != ']'))
      {
        reject(&state, "line %u is a malformed section", lineNumber);
        break;
      }

      start[nameLength - 1] = '\0';
      start++;

      if (!openSection(&state, start))
      {
        break;
      }

      sawSection = true;
    }
    else
    {
      char* equals = strchr(start, '=');

      if (equals == NULL)
      {
        reject(&state, "line %u is not a Key=Value pair", lineNumber);
        break;
      }

      *equals = '\0';
      char* key = start;
      char* value = equals + 1;

      char* keyEnd = key + strlen(key);

      while ((keyEnd > key) && isspace((unsigned char)keyEnd[-1]))
      {
        keyEnd--;
      }

      *keyEnd = '\0';

      while (isspace((unsigned char)*value))
      {
        value++;
      }

      char* valueEnd = value + strlen(value);

      while ((valueEnd > value) && isspace((unsigned char)valueEnd[-1]))
      {
        valueEnd--;
      }

      *valueEnd = '\0';

      //-- An inline comment: a ';' ends the value (no schema value needs a
      //-- semicolon, and the comment never reaches the model).
      char* comment = strchr(value, ';');

      if (comment != NULL)
      {
        *comment = '\0';
        char* commentTrim = comment;

        while ((commentTrim > value) && isspace((unsigned char)commentTrim[-1]))
        {
          commentTrim--;
        }

        *commentTrim = '\0';
      }

      if (key[0] == '\0')
      {
        reject(&state, "line %u has an empty key", lineNumber);
        break;
      }

      if (!handleKey(&state, key, value))
      {
        break;
      }
    }

    if (newline == NULL)
    {
      break;
    }

    line = newline + 1;
  }

  free(buffer);

  if (!outResult->ok)
  {
    return ESP_OK;
  }

  if (!sawSection)
  {
    outResult->ok = false;
    copyField(outResult->problem, sizeof outResult->problem, "document holds no sections");
    return ESP_OK;
  }

  if (!validateModel(&state))
  {
    return ESP_OK;
  }

  return ESP_OK;
}

//-- --------------------------------------------------------------------------
//-- Public lookups
//-- --------------------------------------------------------------------------

const loggerContractRevision* loggerContractActiveRevisionAt(const loggerContract* contract,
                                                             time_t instant)
{
  if (contract == NULL)
  {
    return NULL;
  }

  const loggerContractRevision* best = NULL;
  int64_t bestFrom = INT64_MIN;

  for (uint8_t index = 0; index < contract->revisionCount; index++)
  {
    const loggerContractRevision* candidate = &contract->revisions[index];
    int64_t from = candidate->hasEffectiveFrom ? candidate->effectiveFromUnix : 0;

    if ((from <= (int64_t)instant) && (from >= bestFrom))
    {
      best = candidate;
      bestFrom = from;
    }
  }

  return best;
}

const loggerContractPlan* loggerContractFindPlan(const loggerContract* contract, const char* planId)
{
  if ((contract == NULL) || (planId == NULL))
  {
    return NULL;
  }

  int index = findPlanIndex(contract, planId);
  return (index < 0) ? NULL : &contract->plans[index];
}

const loggerContractRate* loggerContractFindRate(const loggerContract* contract, const char* rateId)
{
  if ((contract == NULL) || (rateId == NULL))
  {
    return NULL;
  }

  int index = findRateIndex(contract, rateId);
  return (index < 0) ? NULL : &contract->rates[index];
}

const loggerContractRegisterMap* loggerContractFindRegister(const loggerContract* contract,
                                                            const char* registerId)
{
  if ((contract == NULL) || (registerId == NULL))
  {
    return NULL;
  }

  int index = findRegisterIndex(contract, registerId);
  return (index < 0) ? NULL : &contract->registers[index];
}

const loggerContractSchedule* loggerContractFindSchedule(const loggerContract* contract,
                                                         const char* scheduleId)
{
  if ((contract == NULL) || (scheduleId == NULL))
  {
    return NULL;
  }

  int index = findScheduleIndex(contract, scheduleId);
  return (index < 0) ? NULL : &contract->schedules[index];
}

//-- --------------------------------------------------------------------------
//-- Rate resolution for the pricing engine
//-- --------------------------------------------------------------------------

//-- The register slot of one OBIS code (0..3 for the four tariff registers,
//-- 4 for the gas volume register, -1 for anything else).
static int registerSlotOf(const char* registerId)
{
  if (strcmp(registerId, "1-0:1.8.1") == 0)
  {
    return 0;
  }

  if (strcmp(registerId, "1-0:1.8.2") == 0)
  {
    return 1;
  }

  if (strcmp(registerId, "1-0:2.8.1") == 0)
  {
    return 2;
  }

  if (strcmp(registerId, "1-0:2.8.2") == 0)
  {
    return 3;
  }

  if (strcmp(registerId, "0-1:24.2.1") == 0)
  {
    return 4;
  }

  return -1;
}

//-- Normalizes one rate to its final gross amount: the VAT of a retail rate
//-- is added once (unless the rate declares it included), the floor and cap
//-- clamp at their declared stage. False when the rate cannot be priced
//-- (market basis, or a missing VAT figure).
static bool normalizeRate(const loggerContract* contract, const loggerContractRate* rate,
                          double* outRate)
{
  if ((rate == NULL) || (rate->priceBasis == LOGGER_CONTRACT_BASIS_MARKET))
  {
    return false;
  }

  double value = rate->unitRate;

  if (rate->capStage == 0u)
  {
    if (rate->hasRateFloor && (value < rate->rateFloor))
    {
      value = rate->rateFloor;
    }

    if (rate->hasRateCap && (value > rate->rateCap))
    {
      value = rate->rateCap;
    }
  }

  if (rate->priceBasis == LOGGER_CONTRACT_BASIS_RETAIL)
  {
    if (rate->capStage == 1u)
    {
      if (rate->hasRateFloor && (value < rate->rateFloor))
      {
        value = rate->rateFloor;
      }

      if (rate->hasRateCap && (value > rate->rateCap))
      {
        value = rate->rateCap;
      }
    }

    bool vatAdds = (rate->taxTreatment == LOGGER_CONTRACT_TAX_ADD) &&
                   ((rate->includedComponents & LOGGER_CONTRACT_COMPONENT_VAT) == 0u);

    if (vatAdds)
    {
      double vat = 0.0;

      if (rate->hasVatOverride)
      {
        vat = rate->vatPercentOverride;
      }
      else if (contract->hasDefaultVat)
      {
        vat = contract->defaultVatPercent;
      }
      else
      {
        return false;
      }

      value *= (1.0 + (vat / 100.0));
    }
  }

  if (rate->capStage == 2u)
  {
    if (rate->hasRateFloor && (value < rate->rateFloor))
    {
      value = rate->rateFloor;
    }

    if (rate->hasRateCap && (value > rate->rateCap))
    {
      value = rate->rateCap;
    }
  }

  *outRate = value;
  return true;
}

//-- The winning schedule rule of one plan at one instant (device-local
//-- time), or NULL when no rule covers the instant.
static const loggerContractSchedule*
winningSchedule(const loggerContract* contract, const loggerContractPlan* plan, int64_t instantUnix)
{
  time_t seconds = (time_t)instantUnix;
  struct tm parts;
  localtime_r(&seconds, &parts);

  //-- tm_wday counts Sunday as 0; the mask counts Monday as bit 0.
  uint8_t weekdayBit = (uint8_t)(1u << ((parts.tm_wday + 6) % 7));
  int minuteOfDay = parts.tm_hour * 60 + parts.tm_min;

  const loggerContractSchedule* best = NULL;

  for (uint8_t position = 0; position < plan->scheduleCount; position++)
  {
    const loggerContractSchedule* rule =
        loggerContractFindSchedule(contract, plan->scheduleIds[position]);

    if ((rule == NULL) || ((rule->weekdays & weekdayBit) == 0u))
    {
      continue;
    }

    if (rule->holidayMode != 0u)
    {
      continue;
    }

    int starts[2];
    int ends[2];
    uint8_t count = scheduleIntervals(rule, starts, ends);
    bool covers = false;

    for (uint8_t index = 0; index < count; index++)
    {
      if ((minuteOfDay >= starts[index]) && (minuteOfDay < ends[index]))
      {
        covers = true;
        break;
      }
    }

    if (!covers)
    {
      continue;
    }

    if ((best == NULL) || (rule->rulePriority > best->rulePriority))
    {
      best = rule;
    }
  }

  return best;
}

//-- The factor that turns a price per unit "from" into a price per unit "to".
//-- False for units that do not convert into each other.
static bool priceUnitFactor(loggerContractUnit_t from, loggerContractUnit_t to, double* outFactor)
{
  if (from == to)
  {
    *outFactor = 1.0;
  }
  else if ((from == LOGGER_CONTRACT_UNIT_MWH) && (to == LOGGER_CONTRACT_UNIT_KWH))
  {
    *outFactor = 0.001;
  }
  else if ((from == LOGGER_CONTRACT_UNIT_KWH) && (to == LOGGER_CONTRACT_UNIT_MWH))
  {
    *outFactor = 1000.0;
  }
  else
  {
    return false;
  }

  return true;
}

//-- The gross factor of a charge: VAT on top for taxTreatment 'add'.
static double chargeGrossFactor(const loggerContract* contract, const loggerContractCharge* charge)
{
  if (charge->taxTreatment != LOGGER_CONTRACT_TAX_ADD)
  {
    return 1.0;
  }

  double vat = charge->hasVatOverride
                   ? charge->vatPercentOverride
                   : (contract->hasDefaultVat ? contract->defaultVatPercent : 0.0);
  return 1.0 + (vat / 100.0);
}

//-- The per-unit charges of one channel effective at the instant, gross, per
//-- kWh for electricity and per billing unit for gas. A charge whose component
//-- the rate declares included stays out, so nothing is charged twice.
static double unitChargeAt(const loggerContract* contract, const loggerContractRevision* revision,
                           loggerContractChannel_t channel, int64_t instantUnix,
                           uint16_t includedComponents, loggerContractResolvedChannel* out)
{
  double total = 0.0;

  for (uint8_t position = 0; position < revision->chargeCount; position++)
  {
    const int chargeIndex = findChargeIndex(contract, revision->chargeIds[position]);

    if (chargeIndex < 0)
    {
      continue;
    }

    const loggerContractCharge* charge = &contract->charges[chargeIndex];

    if ((charge->basis != LOGGER_CONTRACT_CHARGE_UNIT) || (charge->channel != channel) ||
        (!charge->hasAmount))
    {
      continue;
    }

    if ((charge->hasEffectiveFrom && (charge->effectiveFromUnix > instantUnix)) ||
        (charge->hasEffectiveUntil && (charge->effectiveUntilUnix <= instantUnix)))
    {
      continue;
    }

    if (((charge->category == LOGGER_CONTRACT_CATEGORY_VARIABLE_SUPPLY) &&
         (includedComponents & LOGGER_CONTRACT_COMPONENT_MARKUP)) ||
        ((charge->category == LOGGER_CONTRACT_CATEGORY_NETWORK) &&
         (includedComponents & LOGGER_CONTRACT_COMPONENT_NETWORK)) ||
        ((charge->category == LOGGER_CONTRACT_CATEGORY_TAX) &&
         (includedComponents & LOGGER_CONTRACT_COMPONENT_ENERGY_TAX)))
    {
      continue;
    }

    double amount = charge->amount * chargeGrossFactor(contract, charge);
    out->unitChargeUnit = charge->unit;

    if ((channel != LOGGER_CONTRACT_CHANNEL_GAS) && (charge->unit == LOGGER_CONTRACT_UNIT_MWH))
    {
      amount *= 0.001;
      out->unitChargeUnit = LOGGER_CONTRACT_UNIT_KWH;
    }

    total += amount;
    out->hasUnitCharge = true;
  }

  return total;
}

//-- A plan's fallbackUnitRate (final gross, per kWh or gas billing unit).
static bool useFallbackRate(const loggerContract* contract, const loggerContractRevision* revision,
                            const loggerContractPlan* plan, int64_t instantUnix,
                            loggerContractResolvedChannel* out)
{
  if ((plan->missingPricePolicy != LOGGER_CONTRACT_MISSING_FALLBACK) || !plan->hasFallbackUnitRate)
  {
    return false;
  }

  out->ratePerUnit = plan->fallbackUnitRate;
  out->unit = (plan->channel == LOGGER_CONTRACT_CHANNEL_GAS) ? plan->gasBillingUnit
                                                             : LOGGER_CONTRACT_UNIT_KWH;
  out->unitChargeRate = unitChargeAt(contract, revision, plan->channel, instantUnix, 0u, out);
  out->estimated = true;
  out->resolved = true;
  return true;
}

//-- A rate that can price a channel billed per 'unit'.
static bool rateUsable(const loggerContract* contract, const char* rateId,
                       loggerContractUnit_t unit)
{
  const loggerContractRate* rate = loggerContractFindRate(contract, rateId);
  double value = 0.0;
  double factor = 1.0;

  return (rate != NULL) && normalizeRate(contract, rate, &value) &&
         priceUnitFactor(rate->rateUnit, unit, &factor);
}

//-- True when the rules of a time-of-use plan leave no minute of the week out.
static bool weekCovered(const loggerContract* contract, const loggerContractPlan* plan)
{
  for (int day = 0; day < 7; day++)
  {
    int covered = 0; //-- minutes from midnight without a hole
    bool grew = true;

    while (grew && (covered < 1440))
    {
      grew = false;

      for (uint8_t position = 0; position < plan->scheduleCount; position++)
      {
        const loggerContractSchedule* rule =
            loggerContractFindSchedule(contract, plan->scheduleIds[position]);

        if ((rule == NULL) || (rule->holidayMode != 0u) || ((rule->weekdays & (1u << day)) == 0u))
        {
          continue;
        }

        int starts[2];
        int ends[2];
        const uint8_t count = scheduleIntervals(rule, starts, ends);

        for (uint8_t index = 0; index < count; index++)
        {
          if ((starts[index] <= covered) && (ends[index] > covered))
          {
            covered = ends[index];
            grew = true;
          }
        }
      }
    }

    if (covered < 1440)
    {
      return false;
    }
  }

  return true;
}

//-- The price gaps of one channel's plan, as the two register bits (1: T1).
static uint8_t planLacks(const loggerContract* contract, loggerContractChannel_t channel,
                         const char* planId)
{
  const loggerContractPlan* plan = loggerContractFindPlan(contract, planId);
  const bool gas = (channel == LOGGER_CONTRACT_CHANNEL_GAS);
  const uint8_t all = gas ? 1u : 3u;

  if ((plan == NULL) || (plan->channel != channel))
  {
    return all;
  }

  const loggerContractUnit_t unit = gas ? plan->gasBillingUnit : LOGGER_CONTRACT_UNIT_KWH;
  const bool fallback =
      (plan->missingPricePolicy == LOGGER_CONTRACT_MISSING_FALLBACK) && plan->hasFallbackUnitRate;

  switch (plan->pricingMode)
  {
  case LOGGER_CONTRACT_MODE_DYNAMIC:
    return fallback ? 0u : all;

  case LOGGER_CONTRACT_MODE_FIXED:
    return rateUsable(contract, plan->rateId, unit) ? 0u : all;

  case LOGGER_CONTRACT_MODE_SCHEDULE:
    for (uint8_t position = 0; position < plan->scheduleCount; position++)
    {
      const loggerContractSchedule* rule =
          loggerContractFindSchedule(contract, plan->scheduleIds[position]);

      if ((rule == NULL) || !rateUsable(contract, rule->rateId, unit))
      {
        return all;
      }
    }

    return (fallback || weekCovered(contract, plan)) ? 0u : all;

  case LOGGER_CONTRACT_MODE_REGISTER:
  {
    uint8_t lacks = all;
    const int firstSlot = gas ? 4 : (channel == LOGGER_CONTRACT_CHANNEL_EXPORT) ? 2 : 0;

    for (uint8_t position = 0; position < plan->registerCount; position++)
    {
      const loggerContractRegisterMap* map =
          loggerContractFindRegister(contract, plan->registerIds[position]);
      const int offset = (map != NULL) ? registerSlotOf(map->registerId) - firstSlot : -1;

      if ((offset >= 0) && (offset < (gas ? 1 : 2)) && rateUsable(contract, map->rateId, unit))
      {
        lacks &= (uint8_t)~(1u << offset);
      }
    }

    return lacks;
  }

  default:
    return all;
  }
}

uint8_t loggerContractRevisionLacks(const loggerContract* contract,
                                    const loggerContractRevision* revision)
{
  if (revision->removed)
  {
    return 0u;
  }

  return (
      uint8_t)(planLacks(contract, LOGGER_CONTRACT_CHANNEL_IMPORT, revision->importPlan) |
               (planLacks(contract, LOGGER_CONTRACT_CHANNEL_EXPORT, revision->exportPlan) << 2) |
               (planLacks(contract, LOGGER_CONTRACT_CHANNEL_GAS, revision->gasPlan) << 4));
}

bool loggerContractResolveChannel(const loggerContract* contract, loggerContractChannel_t channel,
                                  int64_t instantUnix, loggerContractResolvedChannel* out)
{
  if ((contract == NULL) || (out == NULL))
  {
    return false;
  }

  memset(out, 0, sizeof *out);
  out->gasCorrectionFactor = 1.0;
  out->gasEnergyPerUnit = 1.0;

  const loggerContractRevision* revision = loggerContractActiveRevisionAt(contract, instantUnix);

  if (revision == NULL)
  {
    return false;
  }

  const char* planId = (channel == LOGGER_CONTRACT_CHANNEL_IMPORT)   ? revision->importPlan
                       : (channel == LOGGER_CONTRACT_CHANNEL_EXPORT) ? revision->exportPlan
                                                                     : revision->gasPlan;

  const loggerContractPlan* plan = loggerContractFindPlan(contract, planId);

  if ((plan == NULL) || (plan->channel != channel))
  {
    return false;
  }

  copyField(out->planId, sizeof out->planId, plan->id);

  if (channel == LOGGER_CONTRACT_CHANNEL_GAS)
  {
    out->gasCorrectionFactor = plan->hasGasCorrection ? plan->gasVolumeCorrectionFactor : 1.0;

    if (plan->gasBillingUnit == LOGGER_CONTRACT_UNIT_M3)
    {
      out->gasEnergyPerUnit = 1.0;
    }
    else if (plan->hasGasEnergyPerM3)
    {
      out->gasEnergyPerUnit = plan->gasEnergyPerCorrectedM3;
    }
    else
    {
      return false;
    }
  }

  if (plan->pricingMode == LOGGER_CONTRACT_MODE_DYNAMIC)
  {
    out->dynamic = true;
    return useFallbackRate(contract, revision, plan, instantUnix, out);
  }

  switch (plan->pricingMode)
  {
  case LOGGER_CONTRACT_MODE_FIXED:
  {
    const loggerContractRate* rate = loggerContractFindRate(contract, plan->rateId);
    double normalized = 0.0;

    if ((rate == NULL) || (!normalizeRate(contract, rate, &normalized)))
    {
      return false;
    }

    out->ratePerUnit = normalized;
    out->unit = rate->rateUnit;
    out->unitChargeRate =
        unitChargeAt(contract, revision, channel, instantUnix, rate->includedComponents, out);
    copyField(out->rateId, sizeof out->rateId, rate->id);
    out->resolved = true;
    return true;
  }

  case LOGGER_CONTRACT_MODE_REGISTER:
  {
    bool any = false;
    loggerContractUnit_t unit = LOGGER_CONTRACT_UNIT_KWH;

    for (uint8_t position = 0; position < plan->registerCount; position++)
    {
      const loggerContractRegisterMap* map =
          loggerContractFindRegister(contract, plan->registerIds[position]);

      if (map == NULL)
      {
        continue;
      }

      int slot = registerSlotOf(map->registerId);

      if (slot < 0)
      {
        continue;
      }

      const loggerContractRate* rate = loggerContractFindRate(contract, map->rateId);
      double normalized = 0.0;

      if ((rate == NULL) || (!normalizeRate(contract, rate, &normalized)))
      {
        continue;
      }

      if ((channel == LOGGER_CONTRACT_CHANNEL_GAS) && (slot == 4))
      {
        out->ratePerUnit = normalized;
        out->unitChargeRate =
            unitChargeAt(contract, revision, channel, instantUnix, rate->includedComponents, out);
        unit = rate->rateUnit;
        copyField(out->rateId, sizeof out->rateId, rate->id);
        any = true;
        continue;
      }

      if (slot > 3)
      {
        continue;
      }

      out->registerRate[slot] = normalized;
      out->registerUnitCharge[slot] =
          unitChargeAt(contract, revision, channel, instantUnix, rate->includedComponents, out);
      out->registerMask |= (uint8_t)(1u << slot);
      unit = rate->rateUnit;
      copyField(out->rateId, sizeof out->rateId, rate->id);
      any = true;
    }

    if (!any)
    {
      return false;
    }

    out->unit = unit;
    out->hasRegisterRate = true;
    out->resolved = true;
    return true;
  }

  case LOGGER_CONTRACT_MODE_SCHEDULE:
  {
    const loggerContractSchedule* rule = winningSchedule(contract, plan, instantUnix);

    if (rule != NULL)
    {
      const loggerContractRate* rate = loggerContractFindRate(contract, rule->rateId);
      double normalized = 0.0;

      if ((rate == NULL) || (!normalizeRate(contract, rate, &normalized)))
      {
        return false;
      }

      out->ratePerUnit = normalized;
      out->unit = rate->rateUnit;
      out->unitChargeRate =
          unitChargeAt(contract, revision, channel, instantUnix, rate->includedComponents, out);
      copyField(out->rateId, sizeof out->rateId, rate->id);
      out->resolved = true;
      return true;
    }

    return useFallbackRate(contract, revision, plan, instantUnix, out);
  }

  default:
    return false;
  }
}

//-- Fills one channel from the contract's own rates.
static void contractChannelPrice(const loggerContract* contract, loggerContractChannel_t channel,
                                 int64_t instantUnix, loggerContractChannelPrice* out)
{
  loggerContractResolvedChannel resolved;

  if (!loggerContractResolveChannel(contract, channel, instantUnix, &resolved))
  {
    return;
  }

  const bool gas = (channel == LOGGER_CONTRACT_CHANNEL_GAS);
  const loggerContractPlan* plan = loggerContractFindPlan(contract, resolved.planId);
  double factor = 1.0;

  if ((plan == NULL) ||
      !priceUnitFactor(resolved.unit, gas ? plan->gasBillingUnit : LOGGER_CONTRACT_UNIT_KWH,
                       &factor))
  {
    return;
  }

  //-- A charge on the bill lowers the credit of an exported unit.
  const double chargeSign = (channel == LOGGER_CONTRACT_CHANNEL_EXPORT) ? -1.0 : 1.0;
  const int firstSlot = (channel == LOGGER_CONTRACT_CHANNEL_EXPORT) ? 2 : 0;

  for (int index = 0; index < 2; index++)
  {
    double rate = resolved.ratePerUnit;
    double charge = resolved.unitChargeRate;

    if (resolved.hasRegisterRate && !gas)
    {
      const int slot = firstSlot + index;

      if ((resolved.registerMask & (1u << slot)) == 0u)
      {
        continue;
      }

      rate = resolved.registerRate[slot];
      charge = resolved.registerUnitCharge[slot];
    }

    double price = (rate * factor) + (chargeSign * charge);

    if (gas)
    {
      price *= resolved.gasEnergyPerUnit * resolved.gasCorrectionFactor;
    }

    out->price[index] = price;
    out->source[index] = LOGGER_CONTRACT_PRICE_CONTRACT;
    out->estimated = resolved.estimated;
  }
}

void loggerContractResolvePrices(const loggerContract* contract, int64_t instantUnix,
                                 bool dynamicEnabled, const loggerContractDynamicPrice* dynamic,
                                 loggerContractPrices* out)
{
  if (out == NULL)
  {
    return;
  }

  memset(out, 0, sizeof *out);

  const loggerContractRevision* revision =
      loggerContractActiveRevisionAt(contract, (time_t)instantUnix);

  if (revision != NULL)
  {
    copyField(out->revisionId, sizeof out->revisionId, revision->id);
  }

  if (contract != NULL)
  {
    copyField(out->currency, sizeof out->currency, contract->contractCurrency);
  }
  else if (dynamicEnabled && (dynamic != NULL))
  {
    memcpy(out->currency, dynamic->currency, sizeof out->currency - 1u);
  }

  for (int channel = 0; channel < LOGGER_CONTRACT_CHANNEL_COUNT; channel++)
  {
    loggerContractChannelPrice* price = &out->channel[channel];

    if (dynamicEnabled && (dynamic != NULL) && dynamic->hasPrice[channel])
    {
      if ((contract == NULL) ||
          (strncasecmp(dynamic->currency, contract->contractCurrency, 3) == 0))
      {
        for (int index = 0; index < 2; index++)
        {
          price->source[index] = LOGGER_CONTRACT_PRICE_DYNAMIC;
          price->price[index] = dynamic->price[channel];
        }

        continue;
      }

      price->dynamicRejected = true;
    }

    price->dynamicFallback = dynamicEnabled;
    contractChannelPrice(contract, (loggerContractChannel_t)channel, instantUnix, price);
  }
}

//-- Local midnight starting the civil day, month or year that holds instant,
//-- moved by the given number of such periods.
static int64_t civilPeriodStart(int64_t instant, loggerContractChargePeriod_t period, int offset)
{
  time_t seconds = (time_t)instant;
  struct tm parts;
  localtime_r(&seconds, &parts);
  parts.tm_hour = 0;
  parts.tm_min = 0;
  parts.tm_sec = 0;
  parts.tm_isdst = -1;

  if (period == LOGGER_CONTRACT_PERIOD_DAY)
  {
    parts.tm_mday += offset;
  }
  else if (period == LOGGER_CONTRACT_PERIOD_MONTH)
  {
    parts.tm_mday = 1;
    parts.tm_mon += offset;
  }
  else
  {
    parts.tm_mday = 1;
    parts.tm_mon = 0;
    parts.tm_year += offset;
  }

  return (int64_t)mktime(&parts);
}

//-- How many charge periods of the recurring charge fall into [from, to),
//-- the charge running over [activeFrom, activeUntil). Elapsed prorates by
//-- time, calendarDays gives every active day an equal share of its period (a
//-- window inside a day takes its part of that day, so hour rows add up to the
//-- day) and completePeriods counts only whole periods.
static double recurringFraction(loggerContractChargePeriod_t period,
                                loggerContractProration_t proration, int64_t from, int64_t to,
                                int64_t activeFrom, int64_t activeUntil)
{
  int64_t start = (from > activeFrom) ? from : activeFrom;
  int64_t end = (to < activeUntil) ? to : activeUntil;
  double fraction = 0.0;

  if (end <= start)
  {
    return 0.0;
  }

  for (int64_t periodStart = civilPeriodStart(start, period, 0); periodStart < end;)
  {
    int64_t periodEnd = civilPeriodStart(periodStart, period, 1);

    if (periodEnd <= periodStart)
    {
      break;
    }

    int64_t sliceStart = (start > periodStart) ? start : periodStart;
    int64_t sliceEnd = (end < periodEnd) ? end : periodEnd;

    if (proration == LOGGER_CONTRACT_PRORATE_ELAPSED)
    {
      fraction += (double)(sliceEnd - sliceStart) / (double)(periodEnd - periodStart);
    }
    else if (proration == LOGGER_CONTRACT_PRORATE_PERIODS)
    {
      if ((sliceStart == periodStart) && (sliceEnd == periodEnd))
      {
        fraction += 1.0;
      }
    }
    else
    {
      //-- Rounded: a DST change makes a day 23 or 25 hours long.
      int64_t periodDays = (periodEnd - periodStart + 43200) / 86400;

      for (int64_t day = civilPeriodStart(sliceStart, LOGGER_CONTRACT_PERIOD_DAY, 0);
           day < sliceEnd;)
      {
        int64_t nextDay = civilPeriodStart(day, LOGGER_CONTRACT_PERIOD_DAY, 1);
        int64_t dayFrom = (activeFrom > day) ? activeFrom : day;
        int64_t dayUntil = (activeUntil < nextDay) ? activeUntil : nextDay;
        int64_t partFrom = (sliceStart > day) ? sliceStart : day;
        int64_t partUntil = (sliceEnd < nextDay) ? sliceEnd : nextDay;

        if ((nextDay <= day) || (dayUntil <= dayFrom))
        {
          break;
        }

        fraction +=
            (double)(partUntil - partFrom) / (double)(dayUntil - dayFrom) / (double)periodDays;
        day = nextDay;
      }
    }

    periodStart = periodEnd;
  }

  return fraction;
}

//-- The first revision start after instant, INT64_MAX when there is none. A
//-- revision without effectiveFrom starts at the epoch, as in
//-- loggerContractActiveRevisionAt.
static int64_t nextRevisionStart(const loggerContract* contract, int64_t instant)
{
  int64_t next = INT64_MAX;

  for (uint8_t index = 0; index < contract->revisionCount; index++)
  {
    const loggerContractRevision* revision = &contract->revisions[index];
    int64_t from = revision->hasEffectiveFrom ? revision->effectiveFromUnix : 0;

    if ((from > instant) && (from < next))
    {
      next = from;
    }
  }

  return next;
}

static bool revisionHasCharge(const loggerContract* contract,
                              const loggerContractRevision* revision, int chargeIndex)
{
  for (uint8_t position = 0; position < revision->chargeCount; position++)
  {
    if (findChargeIndex(contract, revision->chargeIds[position]) == chargeIndex)
    {
      return true;
    }
  }

  return false;
}

//-- The periods of one recurring charge inside [from, to): it runs while the
//-- revision in effect lists it, within its own effective dates. Consecutive
//-- revisions that keep the charge form one run.
static double chargeFraction(const loggerContract* contract, int chargeIndex, int64_t from,
                             int64_t to)
{
  const loggerContractCharge* charge = &contract->charges[chargeIndex];
  int64_t chargeFrom = charge->hasEffectiveFrom ? charge->effectiveFromUnix : INT64_MIN;
  int64_t chargeUntil = charge->hasEffectiveUntil ? charge->effectiveUntilUnix : INT64_MAX;
  int64_t runFrom = INT64_MAX;
  double fraction = 0.0;

  for (int64_t at = nextRevisionStart(contract, INT64_MIN); at != INT64_MAX;)
  {
    const loggerContractRevision* revision = loggerContractActiveRevisionAt(contract, (time_t)at);
    int64_t next = nextRevisionStart(contract, at);
    bool listed = (revision != NULL) && revisionHasCharge(contract, revision, chargeIndex);

    if (listed && (runFrom == INT64_MAX))
    {
      runFrom = at;
    }

    if ((runFrom != INT64_MAX) && (!listed || (next == INT64_MAX)))
    {
      int64_t runUntil = listed ? INT64_MAX : at;
      fraction += recurringFraction(charge->period, charge->proration, from, to,
                                    (runFrom > chargeFrom) ? runFrom : chargeFrom,
                                    (runUntil < chargeUntil) ? runUntil : chargeUntil);
      runFrom = INT64_MAX;
    }

    at = next;
  }

  return fraction;
}

uint8_t loggerContractResolveCharges(const loggerContract* contract, int64_t fromUnix,
                                     int64_t toUnix, loggerContractChargeAccrual* out,
                                     uint8_t maxOut)
{
  uint8_t count = 0u;

  if ((contract == NULL) || (out == NULL) || (maxOut == 0u) || (toUnix <= fromUnix))
  {
    return 0u;
  }

  for (uint8_t chargeIndex = 0; (chargeIndex < contract->chargeCount) && (count < maxOut);
       chargeIndex++)
  {
    const loggerContractCharge* charge = &contract->charges[chargeIndex];

    if ((charge->basis != LOGGER_CONTRACT_CHARGE_RECURRING) || (!charge->hasAmount) ||
        (charge->period == LOGGER_CONTRACT_PERIOD_INVOICE))
    {
      continue;
    }

    double fraction = chargeFraction(contract, chargeIndex, fromUnix, toUnix);

    if (fraction <= 0.0)
    {
      continue;
    }

    loggerContractChargeAccrual* accrual = &out[count];
    copyField(accrual->id, sizeof accrual->id, charge->id);
    copyField(accrual->name, sizeof accrual->name,
              (charge->chargeName[0] != '\0') ? charge->chargeName : charge->id);
    accrual->category = charge->category;
    accrual->channel = charge->channel;
    accrual->amount = charge->amount * chargeGrossFactor(contract, charge) * fraction;
    count++;
  }

  return count;
}

//-- Lowers *next to candidate when that lies after instant.
static void takeBoundary(int64_t candidate, int64_t instant, int64_t* next)
{
  if ((candidate > instant) && (candidate < *next))
  {
    *next = candidate;
  }
}

//-- The next local occurrence of a minute of day, today or tomorrow. Each DST
//-- reading counts only when the clock really shows that time, so the repeated
//-- autumn hour yields both edges.
static void takeClockBoundary(int minuteOfDay, int64_t instant, int64_t* next)
{
  time_t seconds = (time_t)instant;
  struct tm today;
  localtime_r(&seconds, &today);

  for (int day = 0; day < 2; day++)
  {
    for (int summer = 0; summer < 2; summer++)
    {
      struct tm parts = today;
      parts.tm_mday += day;
      parts.tm_hour = minuteOfDay / 60;
      parts.tm_min = minuteOfDay % 60;
      parts.tm_sec = 0;
      parts.tm_isdst = summer;
      const time_t candidate = mktime(&parts);
      struct tm shown;
      localtime_r(&candidate, &shown);

      if ((shown.tm_hour == ((minuteOfDay / 60) % 24)) && (shown.tm_min == (minuteOfDay % 60)))
      {
        takeBoundary((int64_t)candidate, instant, next);
      }
    }
  }
}

int64_t loggerContractNextPriceBoundary(const loggerContract* contract, int64_t instantUnix)
{
  if (contract == NULL)
  {
    return INT64_MAX;
  }

  int64_t next = nextRevisionStart(contract, instantUnix);
  const loggerContractRevision* revision =
      loggerContractActiveRevisionAt(contract, (time_t)instantUnix);

  if (revision == NULL)
  {
    return next;
  }

  for (uint8_t position = 0; position < revision->chargeCount; position++)
  {
    const int chargeIndex = findChargeIndex(contract, revision->chargeIds[position]);

    if ((chargeIndex < 0) || (contract->charges[chargeIndex].basis != LOGGER_CONTRACT_CHARGE_UNIT))
    {
      continue;
    }

    const loggerContractCharge* charge = &contract->charges[chargeIndex];

    if (charge->hasEffectiveFrom)
    {
      takeBoundary(charge->effectiveFromUnix, instantUnix, &next);
    }

    if (charge->hasEffectiveUntil)
    {
      takeBoundary(charge->effectiveUntilUnix, instantUnix, &next);
    }
  }

  const char* planIds[LOGGER_CONTRACT_CHANNEL_COUNT] = {revision->importPlan, revision->exportPlan,
                                                        revision->gasPlan};

  for (int channel = 0; channel < LOGGER_CONTRACT_CHANNEL_COUNT; channel++)
  {
    const loggerContractPlan* plan = loggerContractFindPlan(contract, planIds[channel]);

    if ((plan == NULL) || (plan->pricingMode != LOGGER_CONTRACT_MODE_SCHEDULE))
    {
      continue;
    }

    //-- Midnight changes the weekday.
    takeClockBoundary(0, instantUnix, &next);

    for (uint8_t position = 0; position < plan->scheduleCount; position++)
    {
      const loggerContractSchedule* rule =
          loggerContractFindSchedule(contract, plan->scheduleIds[position]);

      if (rule == NULL)
      {
        continue;
      }

      int starts[2];
      int ends[2];
      const uint8_t count = scheduleIntervals(rule, starts, ends);

      for (uint8_t index = 0; index < count; index++)
      {
        takeClockBoundary(starts[index], instantUnix, &next);
        takeClockBoundary(ends[index], instantUnix, &next);
      }
    }
  }

  return next;
}

//-- True for a charge the fixed costs are made of.
static bool isRecurringCost(const loggerContractCharge* charge)
{
  return (charge->basis == LOGGER_CONTRACT_CHARGE_RECURRING) && charge->hasAmount &&
         (charge->period != LOGGER_CONTRACT_PERIOD_INVOICE);
}

void loggerContractResolveFixedCosts(const loggerContract* contract, int64_t fromUnix,
                                     int64_t toUnix, loggerContractFixedCosts* out)
{
  if (out == NULL)
  {
    return;
  }

  memset(out, 0, sizeof *out);

  if ((contract == NULL) || (toUnix <= fromUnix))
  {
    return;
  }

  for (uint8_t index = 0; index < contract->chargeCount; index++)
  {
    const loggerContractCharge* charge = &contract->charges[index];

    if (isRecurringCost(charge))
    {
      out->amount += charge->amount * chargeGrossFactor(contract, charge) *
                     chargeFraction(contract, index, fromUnix, toUnix);
    }
  }

  //-- Coverage: walk the stretches between revision starts and charge dates.
  out->complete = true;

  for (int64_t at = fromUnix; at < toUnix;)
  {
    const loggerContractRevision* revision = loggerContractActiveRevisionAt(contract, (time_t)at);
    int64_t next = nextRevisionStart(contract, at);
    bool applies = false;

    for (uint8_t index = 0; index < contract->chargeCount; index++)
    {
      const loggerContractCharge* charge = &contract->charges[index];

      if (!isRecurringCost(charge))
      {
        continue;
      }

      if (charge->hasEffectiveFrom)
      {
        takeBoundary(charge->effectiveFromUnix, at, &next);
      }

      if (charge->hasEffectiveUntil)
      {
        takeBoundary(charge->effectiveUntilUnix, at, &next);
      }

      if ((revision != NULL) && revisionHasCharge(contract, revision, index) &&
          (!charge->hasEffectiveFrom || (charge->effectiveFromUnix <= at)) &&
          (!charge->hasEffectiveUntil || (charge->effectiveUntilUnix > at)))
      {
        applies = true;
      }
    }

    out->configured = out->configured || applies;
    out->complete = out->complete && applies;
    at = next;
  }
}

//-- --------------------------------------------------------------------------
//-- The installed singleton
//-- --------------------------------------------------------------------------

//-- The installed model lives in PSRAM when the target has one: the struct
//-- is close to 29 KiB and internal RAM is far too scarce for it next to
//-- the Wi-Fi, web and SMB stacks (an internal-RAM singleton starved the
//-- SMB client buffers once). The model is only read by the pricing task
//-- under the contract mutex, so PSRAM latency costs nothing measurable.
static loggerContract* activeContract = NULL;
static SemaphoreHandle_t contractMutex;

esp_err_t loggerContractInstall(const loggerContract* contract)
{
  if (contract == NULL)
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (activeContract == NULL)
  {
    activeContract = heap_caps_malloc(sizeof(loggerContract), MALLOC_CAP_SPIRAM);

    if (activeContract == NULL)
    {
      activeContract = malloc(sizeof(loggerContract));
    }

    if (activeContract == NULL)
    {
      return ESP_ERR_NO_MEM;
    }
  }

  loggerContractLock();
  memcpy(activeContract, contract, sizeof(loggerContract));
  loggerContractUnlock();
  return ESP_OK;
}

const loggerContract* loggerContractActive(void)
{
  return activeContract;
}

void loggerContractLock(void)
{
  if (contractMutex == NULL)
  {
    contractMutex = xSemaphoreCreateMutex();
  }

  if (contractMutex != NULL)
  {
    xSemaphoreTake(contractMutex, portMAX_DELAY);
  }
}

void loggerContractUnlock(void)
{
  if (contractMutex != NULL)
  {
    xSemaphoreGive(contractMutex);
  }
}