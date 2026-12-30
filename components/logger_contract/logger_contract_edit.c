//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_contract_edit.c - revision retention and removal
//-- Date: 2026-12-30 · Build: 1
//--
//-- The backend rules of issue #187, section 6. The model functions are pure: no
//-- clock, no files, no locking. loggerContractSaveOperator() applies the same
//-- retention rule to a whole replacement document before it is written; the
//-- write is atomic, so a refused or failed change leaves the document as it was.
//-- ==========================================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "logger_contract.h"

//-- A clock before this was never set (the tariffs' own floor).
#define EDIT_CLOCK_FLOOR 1700000000LL

static int64_t revisionStart(const loggerContractRevision* revision)
{
  return revision->hasEffectiveFrom ? revision->effectiveFromUnix : 0;
}

static int findRevision(const loggerContract* contract, const char* id)
{
  for (int index = 0; index < contract->revisionCount; index++)
  {
    if (strcmp(contract->revisions[index].id, id) == 0)
    {
      return index;
    }
  }

  return -1;
}

//-- The revision before (direction -1) or after (+1) one in time, -1 when none.
static int neighbourRevision(const loggerContract* contract, int index, int direction)
{
  const int64_t from = revisionStart(&contract->revisions[index]);
  int best = -1;

  for (int other = 0; other < contract->revisionCount; other++)
  {
    const int64_t start = revisionStart(&contract->revisions[other]);

    if (((direction > 0) ? (start > from) : (start < from)) &&
        ((best < 0) || ((direction > 0) ? (start < revisionStart(&contract->revisions[best]))
                                        : (start > revisionStart(&contract->revisions[best])))))
    {
      best = other;
    }
  }

  return best;
}

//-- Scheduled: it starts after nowUnix, so it was never in effect.
static bool isFuture(const loggerContractRevision* revision, int64_t nowUnix)
{
  return revisionStart(revision) > nowUnix;
}

//-- The retention rule: the effective end lies at least one calendar year
//-- before nowUnix. Also asked for a coverage tombstone.
static bool retentionExpired(const loggerContract* contract, int index, int64_t nowUnix)
{
  if (nowUnix < EDIT_CLOCK_FLOOR)
  {
    return false;
  }

  const int next = neighbourRevision(contract, index, 1);

  if (next < 0)
  {
    return false;
  }

  //-- One full calendar year after the effective end, in local time.
  time_t end = (time_t)revisionStart(&contract->revisions[next]);
  struct tm parts;
  localtime_r(&end, &parts);
  parts.tm_year += 1;
  parts.tm_isdst = -1;

  return (int64_t)mktime(&parts) <= nowUnix;
}

bool loggerContractRevisionDeletable(const loggerContract* contract, const char* id,
                                     int64_t nowUnix)
{
  if ((contract == NULL) || (id == NULL))
  {
    return false;
  }

  const int index = findRevision(contract, id);

  if ((index < 0) || contract->revisions[index].removed || (nowUnix < EDIT_CLOCK_FLOOR))
  {
    return false;
  }

  //-- A document keeps at least one revision.
  return (contract->revisionCount > 1) && (isFuture(&contract->revisions[index], nowUnix) ||
                                           retentionExpired(contract, index, nowUnix));
}

const char* loggerContractProtectedDrop(const loggerContract* installed,
                                        const loggerContract* candidate, int64_t nowUnix)
{
  for (int index = 0; index < installed->revisionCount; index++)
  {
    const loggerContractRevision* revision = &installed->revisions[index];
    const int kept = findRevision(candidate, revision->id);

    //-- What was never in effect may go; an unset clock cannot tell.
    if ((nowUnix >= EDIT_CLOCK_FLOOR) && isFuture(revision, nowUnix))
    {
      continue;
    }

    //-- Turning a revision into a tombstone drops it just the same, and so
    //-- does rescheduling one that already started into the future (where it
    //-- could then be deleted).
    bool dropped =
        (kept < 0) || (candidate->revisions[kept].removed && !revision->removed) ||
        ((nowUnix >= EDIT_CLOCK_FLOOR) && isFuture(&candidate->revisions[kept], nowUnix));

    if (dropped && !retentionExpired(installed, index, nowUnix))
    {
      return revision->id;
    }
  }

  return NULL;
}

//-- The stored document, which may differ from the model in force (a file
//-- copied over the share and then loaded), is protected as well.
static void storedProtectedDrop(const loggerContract* candidate, int64_t nowUnix, char* kept,
                                size_t keptSize)
{
  char* text = heap_caps_malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, MALLOC_CAP_SPIRAM);
  loggerContract* stored = heap_caps_calloc(1, sizeof *stored, MALLOC_CAP_SPIRAM);

  text = (text != NULL) ? text : malloc(LOGGER_CONTRACT_FILE_MAX_BYTES + 1u);
  stored = (stored != NULL) ? stored : calloc(1, sizeof *stored);

  loggerContractParseResult parse;
  size_t length = 0u;

  if ((text == NULL) || (stored == NULL))
  {
    //-- Without the memory to check, nothing may be dropped.
    snprintf(kept, keptSize, "?");
  }
  else if (loggerContractReadRaw(text, LOGGER_CONTRACT_FILE_MAX_BYTES + 1u, &length) &&
           (loggerContractParse(text, length, stored, &parse) == ESP_OK) && parse.ok)
  {
    const char* id = loggerContractProtectedDrop(stored, candidate, nowUnix);

    if (id != NULL)
    {
      snprintf(kept, keptSize, "%s", id);
    }
  }

  free(stored);
  free(text);
}

static int lackCount(uint8_t lacks)
{
  int count = 0;

  for (; lacks != 0u; lacks &= (uint8_t)(lacks - 1u))
  {
    count++;
  }

  return count;
}

bool loggerContractPriceProblem(const loggerContract* installed, const loggerContract* candidate,
                                int64_t nowUnix, char* out, size_t outSize)
{
  int total = 0;
  int totalBefore = 0;
  int live = 0;
  int liveBefore = 0;
  int first = -1;
  int gained = -1;

  for (int index = 0; (installed != NULL) && (index < installed->revisionCount); index++)
  {
    totalBefore += lackCount(loggerContractRevisionLacks(installed, &installed->revisions[index]));
    liveBefore += installed->revisions[index].removed ? 0 : 1;
  }

  for (int index = 0; index < candidate->revisionCount; index++)
  {
    const loggerContractRevision* revision = &candidate->revisions[index];
    const uint8_t lacks = loggerContractRevisionLacks(candidate, revision);
    const int old = (installed != NULL) ? findRevision(installed, revision->id) : -1;
    const uint8_t before =
        (old >= 0) ? loggerContractRevisionLacks(installed, &installed->revisions[old]) : 0u;

    live += revision->removed ? 0 : 1;
    total += lackCount(lacks);
    first = ((first < 0) && (lacks != 0u)) ? index : first;
    gained = ((gained < 0) && ((lacks & (uint8_t)~before) != 0u)) ? index : gained;
  }

  //-- An incomplete document is accepted only as a step towards a complete
  //-- one, or as a pure removal.
  const int refused = (gained >= 0)                                                     ? gained
                      : ((total > 0) && (total >= totalBefore) && (live >= liveBefore)) ? first
                                                                                        : -1;

  if (refused >= 0)
  {
    const uint8_t lacks = loggerContractRevisionLacks(candidate, &candidate->revisions[refused]);
    snprintf(
        out, outSize, "revision %s has no price for %s (0 is a price)",
        candidate->revisions[refused].id,
        (lacks & (LOGGER_CONTRACT_LACKS_IMPORT_T1 | LOGGER_CONTRACT_LACKS_IMPORT_T2))   ? "import"
        : (lacks & (LOGGER_CONTRACT_LACKS_EXPORT_T1 | LOGGER_CONTRACT_LACKS_EXPORT_T2)) ? "export"
                                                                                        : "gas");
    return true;
  }

  //-- A document whose revisions all start later leaves today without a tariff.
  if ((nowUnix >= EDIT_CLOCK_FLOOR) &&
      (loggerContractActiveRevisionAt(candidate, (time_t)nowUnix) == NULL) &&
      ((installed == NULL) || (loggerContractActiveRevisionAt(installed, (time_t)nowUnix) != NULL)))
  {
    snprintf(out, outSize, "no revision is in effect now");
    return true;
  }

  return false;
}

esp_err_t loggerContractSaveOperator(const loggerContract* contract, int64_t nowUnix, char* kept,
                                     size_t keptSize)
{
  if ((contract == NULL) || (kept == NULL) || (keptSize == 0u))
  {
    return ESP_ERR_INVALID_ARG;
  }

  kept[0] = '\0';

  loggerContractLock();
  const loggerContract* active = loggerContractActive();
  const char* id = (active != NULL) ? loggerContractProtectedDrop(active, contract, nowUnix) : NULL;

  if (id != NULL)
  {
    snprintf(kept, keptSize, "%s", id);
  }

  loggerContractUnlock();

  if (kept[0] == '\0')
  {
    storedProtectedDrop(contract, nowUnix, kept, keptSize);
  }

  if (kept[0] != '\0')
  {
    return ESP_ERR_NOT_ALLOWED;
  }

  loggerContractLock();
  const bool incomplete =
      loggerContractPriceProblem(loggerContractActive(), contract, nowUnix, kept, keptSize);
  loggerContractUnlock();

  return incomplete ? ESP_ERR_NOT_SUPPORTED : loggerContractSave(contract);
}

//-- --------------------------------------------------------------------------
//-- Orphaned definitions
//-- --------------------------------------------------------------------------

static bool listHas(const char (*list)[LOGGER_CONTRACT_ID_MAX], uint8_t count, const char* id)
{
  for (uint8_t index = 0; index < count; index++)
  {
    if (strcmp(list[index], id) == 0)
    {
      return true;
    }
  }

  return false;
}

static bool revisionUsesPlan(const loggerContractRevision* revision, const char* id)
{
  return (strcmp(revision->importPlan, id) == 0) || (strcmp(revision->exportPlan, id) == 0) ||
         (strcmp(revision->gasPlan, id) == 0);
}

//-- The entries preserved under a removed section go with it: written alone they
//-- would form an empty definition.
static void dropUnknown(loggerContract* contract, const char* type, const char* id)
{
  char section[LOGGER_CONTRACT_ID_MAX + 12];
  snprintf(section, sizeof section, "%s.%s", type, id);
  uint8_t kept = 0u;

  for (uint8_t index = 0; index < contract->unknownCount; index++)
  {
    if (strcmp(contract->unknown[index].section, section) != 0)
    {
      contract->unknown[kept++] = contract->unknown[index];
    }
  }

  contract->unknownCount = kept;
}

//-- Removes the marked entries of one definition array, keeping the order.
#define SWEEP(array, count, mask, type)                                                            \
  do                                                                                               \
  {                                                                                                \
    uint8_t kept = 0u;                                                                             \
                                                                                                   \
    for (uint8_t index = 0; index < contract->count; index++)                                      \
    {                                                                                              \
      if ((mask) & ((uint64_t)1u << index))                                                        \
      {                                                                                            \
        dropUnknown(contract, type, contract->array[index].id);                                    \
      }                                                                                            \
      else                                                                                         \
      {                                                                                            \
        contract->array[kept++] = contract->array[index];                                          \
      }                                                                                            \
    }                                                                                              \
                                                                                                   \
    contract->count = kept;                                                                        \
  } while (0)

//-- Drops what only the released revision reached: plans, then their register
//-- maps, schedules and rates, and its charges. Definitions something else
//-- still references stay, as do ones that were unused before.
static void sweepReleased(loggerContract* contract, const loggerContractRevision* released)
{
  uint64_t planMask = 0u;
  uint64_t registerMask = 0u;
  uint64_t scheduleMask = 0u;
  uint64_t rateMask = 0u;
  uint64_t chargeMask = 0u;

  for (uint8_t plan = 0; plan < contract->planCount; plan++)
  {
    bool used = !revisionUsesPlan(released, contract->plans[plan].id);

    for (uint8_t index = 0; index < contract->revisionCount; index++)
    {
      used = used || revisionUsesPlan(&contract->revisions[index], contract->plans[plan].id);
    }

    planMask |= used ? 0u : ((uint64_t)1u << plan);
  }

  for (uint8_t item = 0; item < contract->registerCount; item++)
  {
    const char* id = contract->registers[item].id;
    bool gone = false;
    bool kept = false;

    for (uint8_t plan = 0; plan < contract->planCount; plan++)
    {
      const loggerContractPlan* entry = &contract->plans[plan];

      if (listHas(entry->registerIds, entry->registerCount, id))
      {
        ((planMask >> plan) & 1u) ? (gone = true) : (kept = true);
      }
    }

    registerMask |= (gone && !kept) ? ((uint64_t)1u << item) : 0u;
  }

  for (uint8_t item = 0; item < contract->scheduleCount; item++)
  {
    const char* id = contract->schedules[item].id;
    bool gone = false;
    bool kept = false;

    for (uint8_t plan = 0; plan < contract->planCount; plan++)
    {
      const loggerContractPlan* entry = &contract->plans[plan];

      if (listHas(entry->scheduleIds, entry->scheduleCount, id))
      {
        ((planMask >> plan) & 1u) ? (gone = true) : (kept = true);
      }
    }

    scheduleMask |= (gone && !kept) ? ((uint64_t)1u << item) : 0u;
  }

  for (uint8_t item = 0; item < contract->rateCount; item++)
  {
    const char* id = contract->rates[item].id;
    bool gone = false;
    bool kept = false;

    for (uint8_t plan = 0; plan < contract->planCount; plan++)
    {
      if (strcmp(contract->plans[plan].rateId, id) == 0)
      {
        ((planMask >> plan) & 1u) ? (gone = true) : (kept = true);
      }
    }

    for (uint8_t index = 0; index < contract->registerCount; index++)
    {
      if (strcmp(contract->registers[index].rateId, id) == 0)
      {
        ((registerMask >> index) & 1u) ? (gone = true) : (kept = true);
      }
    }

    for (uint8_t index = 0; index < contract->scheduleCount; index++)
    {
      if (strcmp(contract->schedules[index].rateId, id) == 0)
      {
        ((scheduleMask >> index) & 1u) ? (gone = true) : (kept = true);
      }
    }

    rateMask |= (gone && !kept) ? ((uint64_t)1u << item) : 0u;
  }

  for (uint8_t item = 0; item < contract->chargeCount; item++)
  {
    const char* id = contract->charges[item].id;
    bool used = !listHas(released->chargeIds, released->chargeCount, id);

    for (uint8_t index = 0; index < contract->revisionCount; index++)
    {
      used = used || listHas(contract->revisions[index].chargeIds,
                             contract->revisions[index].chargeCount, id);
    }

    chargeMask |= used ? 0u : ((uint64_t)1u << item);
  }

  SWEEP(plans, planCount, planMask, "Plan");
  SWEEP(registers, registerCount, registerMask, "Register");
  SWEEP(schedules, scheduleCount, scheduleMask, "Schedule");
  SWEEP(rates, rateCount, rateMask, "Rate");
  SWEEP(charges, chargeCount, chargeMask, "Charge");
}

static void dropRevision(loggerContract* contract, int index)
{
  dropUnknown(contract, "Revision", contract->revisions[index].id);
  memmove(&contract->revisions[index], &contract->revisions[index + 1],
          (size_t)(contract->revisionCount - index - 1) * sizeof contract->revisions[0]);
  contract->revisionCount--;
}

esp_err_t loggerContractDeleteRevision(loggerContract* contract, const char* id, int64_t nowUnix)
{
  if ((contract == NULL) || (id == NULL))
  {
    return ESP_ERR_INVALID_ARG;
  }

  int index = findRevision(contract, id);

  if (index < 0)
  {
    return ESP_ERR_NOT_FOUND;
  }

  if (!loggerContractRevisionDeletable(contract, id, nowUnix))
  {
    return ESP_ERR_INVALID_STATE;
  }

  loggerContractRevision released = contract->revisions[index];

  //-- A scheduled revision never priced anything: it goes completely and the
  //-- one before it simply continues.
  if (isFuture(&released, nowUnix))
  {
    dropRevision(contract, index);
    sweepReleased(contract, &released);
    return ESP_OK;
  }

  //-- The revision becomes a coverage tombstone: its start stays, so the one
  //-- before it does not stretch over the removed interval.
  loggerContractRevision* tombstone = &contract->revisions[index];
  tombstone->importPlan[0] = '\0';
  tombstone->exportPlan[0] = '\0';
  tombstone->gasPlan[0] = '\0';
  memset(tombstone->chargeIds, 0, sizeof tombstone->chargeIds);
  tombstone->chargeCount = 0u;
  tombstone->removed = true;
  dropUnknown(contract, "Revision", released.id);
  sweepReleased(contract, &released);

  //-- Adjacent tombstones are one interval.
  const int next = neighbourRevision(contract, index, 1);

  if ((next >= 0) && contract->revisions[next].removed)
  {
    dropRevision(contract, next);
    index -= (next < index) ? 1 : 0;
  }

  const int previous = neighbourRevision(contract, index, -1);

  //-- Nothing precedes the first revision, so nothing can stretch over it.
  if ((previous < 0) || contract->revisions[previous].removed)
  {
    dropRevision(contract, index);
  }

  return ESP_OK;
}

const char* loggerContractMissingRevision(const loggerContract* installed,
                                          const loggerContract* candidate)
{
  for (uint8_t index = 0; index < installed->revisionCount; index++)
  {
    if (findRevision(candidate, installed->revisions[index].id) < 0)
    {
      return installed->revisions[index].id;
    }
  }

  return NULL;
}
