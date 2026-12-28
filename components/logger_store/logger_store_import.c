//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store_import.c - an import lands completely or not at all
//-- ==========================================================================

#include "logger_store_import.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct
{
  ringFileKeyFields_t keys;
  loggerMeterRecord meter;
} CandidateEntry;

static void removeRingFile(const char* path)
{
  char lockPath[LOGGER_STORE_CANDIDATE_PATH_BYTES + 8];
  snprintf(lockPath, sizeof lockPath, "%s.lck", path);
  (void)unlink(path);
  (void)unlink(lockPath);
}

static esp_err_t copyRecords(ringFileHandle_t* from, ringFileHandle_t* to)
{
  CandidateEntry entry;
  ringFileIterator_t iterator = {0};
  esp_err_t result = ringFileIteratorBegin(from, &iterator, RING_FILE_ITER_OLDEST, NULL, &entry);

  while (result == ESP_OK)
  {
    result = ringFileAdd(to, entry.keys.timeStamp, &entry.meter);

    if (result != ESP_OK)
    {
      return result;
    }

    result = ringFileIteratorNext(from, &iterator, &entry);
  }

  return ((result == RING_FILE_STORE_ERR_ITER_END) || (result == RING_FILE_STORE_ERR_RING_EMPTY))
             ? ESP_OK
             : result;
}

esp_err_t loggerStoreCandidateBegin(loggerStoreCandidate* candidate, const char* livePath,
                                    ringFileHandle_t* live, const char* schemaId,
                                    loggerPopulateMode_t mode)
{
  memset(candidate, 0, sizeof *candidate);
  candidate->schemaId = schemaId;
  candidate->mode = mode;
  snprintf(candidate->path, sizeof candidate->path, "%s%s", livePath, LOGGER_STORE_JOURNAL_SUFFIX);
  removeRingFile(candidate->path);

  ringFileInfo_t info;
  esp_err_t result = ringFileGetInfo(live, &info);

  if (result != ESP_OK)
  {
    return result;
  }

  ringFileConfig_t config;
  memset(&config, 0, sizeof config);
  config.maxRecords = info.capacity;
  config.schemaId = schemaId;
  config.recordSize = sizeof(loggerMeterRecord);
  config.persistMode = RING_FILE_PERSIST_IMMEDIATE;

  result = ringFileCreate(candidate->path, &config, &candidate->handle);

  if ((result == ESP_OK) && (mode != LOGGER_POPULATE_OVERWRITE))
  {
    result = copyRecords(live, candidate->handle);
  }

  if (result != ESP_OK)
  {
    loggerStoreCandidateDiscard(candidate);
  }

  return result;
}

esp_err_t loggerStoreCandidateWrite(loggerStoreCandidate* candidate, uint64_t timeStamp,
                                    const loggerMeterRecord* record)
{
  if (candidate->failure != ESP_OK)
  {
    return candidate->failure;
  }

  esp_err_t result = ESP_OK;
  uint64_t usedKey = 0u;
  ringFileGranularity_t granularity = RING_FILE_GRANULARITY_NONE;
  CandidateEntry stored;

  if (candidate->mode != LOGGER_POPULATE_OVERWRITE)
  {
    result = ringFileGranularityFromSchemaId(candidate->schemaId, &granularity);

    if (result == ESP_OK)
    {
      result = ringFileTimeStampToUsedKey(timeStamp, granularity, &usedKey);
    }

    if (result == ESP_OK)
    {
      result = ringFileReadByKey(candidate->handle, usedKey, &stored);
    }

    if ((candidate->mode == LOGGER_POPULATE_MERGE) && (result == ESP_OK))
    {
      //-- Merge is backfill only. The duplicate code is a skip signal for the
      //-- caller, not a storage failure and not a request to edit the row.
      return RING_FILE_STORE_ERR_DUPLICATE_KEY;
    }

    if ((candidate->mode == LOGGER_POPULATE_MERGE) &&
        ((result == RING_FILE_STORE_ERR_KEY_NOT_FOUND) ||
         (result == RING_FILE_STORE_ERR_RING_EMPTY)))
    {
      result = ESP_OK;
    }
  }

  if (result == ESP_OK)
  {
    result = ringFileEdit(candidate->handle, timeStamp, record);
  }

  if ((result != ESP_OK) && (result != ESP_ERR_INVALID_ARG) &&
      (result != RING_FILE_STORE_ERR_KEY_NOT_FOUND) &&
      (result != RING_FILE_STORE_ERR_BUCKET_OUT_OF_RANGE))
  {
    candidate->failure = result;
  }

  return result;
}

bool loggerStoreCandidateAcceptable(const loggerStoreCandidate* candidate,
                                    const loggerStoreImportResult* result)
{
  const bool turnedAway = (result->bucketsRefused + result->rowsRejected) > 0u;

  if (candidate->failure != ESP_OK)
  {
    return false;
  }

  if (candidate->mode == LOGGER_POPULATE_OVERWRITE)
  {
    return !turnedAway && (result->bucketsWritten > 0u);
  }

  return !turnedAway || (result->bucketsWritten > 0u);
}

esp_err_t loggerStoreCandidateFinish(loggerStoreCandidate* candidate)
{
  ringFileInfo_t written;
  esp_err_t result = ringFileGetInfo(candidate->handle, &written);

  ringFileClose(candidate->handle);
  candidate->handle = NULL;

  if (result != ESP_OK)
  {
    return result;
  }

  ringFileOpenConfig_t config;
  memset(&config, 0, sizeof config);
  config.expectedSchemaId = candidate->schemaId;
  config.expectedRecordSize = sizeof(loggerMeterRecord);
  config.readOnly = true;

  ringFileHandle_t* check = NULL;
  result = ringFileOpen(candidate->path, &config, &check);

  if (result != ESP_OK)
  {
    return result;
  }

  ringFileInfo_t stored;
  result = ringFileGetInfo(check, &stored);
  ringFileClose(check);

  if ((result == ESP_OK) && (stored.count != written.count))
  {
    result = ESP_ERR_INVALID_SIZE;
  }

  return result;
}

void loggerStoreCandidateDiscard(loggerStoreCandidate* candidate)
{
  if (candidate->handle != NULL)
  {
    ringFileClose(candidate->handle);
    candidate->handle = NULL;
  }

  removeRingFile(candidate->path);
}

esp_err_t loggerStoreSwapRing(const char* livePath, const char* journalPath,
                              ringFileHandle_t** live, bool (*reopen)(void* context), void* context,
                              const char** outProblem)
{
  char backupPath[LOGGER_STORE_CANDIDATE_PATH_BYTES];
  snprintf(backupPath, sizeof backupPath, "%s%s", livePath, LOGGER_STORE_BACKUP_SUFFIX);

  //-- Each crash moment leaves a state the boot recovery resolves to the old
  //-- or the new ring.
  (void)ringFileSync(*live);
  ringFileClose(*live);
  *live = NULL;

  (void)unlink(backupPath);

  if (rename(livePath, backupPath) != 0)
  {
    (void)reopen(context);
    *outProblem = "the live ring could not be moved aside: the old ring stays in place";
    return ESP_FAIL;
  }

  if (rename(journalPath, livePath) != 0)
  {
    (void)rename(backupPath, livePath);
    (void)reopen(context);
    *outProblem = "the new ring could not be published: the old ring was restored";
    return ESP_FAIL;
  }

  if (!reopen(context))
  {
    (void)unlink(livePath);
    (void)rename(backupPath, livePath);
    (void)reopen(context);
    *outProblem = "the new ring could not be opened: the old ring was restored";
    return ESP_FAIL;
  }

  (void)unlink(backupPath);
  return ESP_OK;
}
