//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_store_import.h - an import lands completely or not at all
//--
//-- The import writes into a candidate ring beside the live one; the live
//-- file is only replaced, by two renames, once the candidate is complete.
//-- The candidate and backup names are the editor's, so the boot recovery of
//-- an interrupted Save covers an interrupted import too.
//-- ==========================================================================

#ifndef LOGGER_STORE_IMPORT_H
#define LOGGER_STORE_IMPORT_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "logger_store.h"
#include "ring_file_store.h"

#define LOGGER_STORE_JOURNAL_SUFFIX ".edit.tmp"
#define LOGGER_STORE_BACKUP_SUFFIX ".bak"
#define LOGGER_STORE_CANDIDATE_PATH_BYTES 96

typedef struct
{
  ringFileHandle_t* handle;
  char path[LOGGER_STORE_CANDIDATE_PATH_BYTES];
  const char* schemaId;
  loggerPopulateMode_t mode;
  esp_err_t failure; //-- the first storage failure, ESP_OK while sound
} loggerStoreCandidate;

//-- Creates the candidate of one ring: empty for overwrite, else a copy of
//-- the live records.
esp_err_t loggerStoreCandidateBegin(loggerStoreCandidate* candidate, const char* livePath,
                                    ringFileHandle_t* live, const char* schemaId,
                                    loggerPopulateMode_t mode);

//-- Writes one imported record. A refusal (a period outside the ring window,
//-- or unknown in update mode) concerns that row only; any other error is a
//-- storage failure that sticks to the candidate. In merge mode an existing
//-- period returns RING_FILE_STORE_ERR_DUPLICATE_KEY as a skip signal; the
//-- caller leaves that record untouched and does not count it as written.
esp_err_t loggerStoreCandidateWrite(loggerStoreCandidate* candidate, uint64_t timeStamp,
                                    const loggerMeterRecord* record);

//-- Whether the candidate may replace the live ring: never after a storage
//-- failure; an overwrite only without a single refused or rejected line;
//-- any mode only when not everything was turned away.
bool loggerStoreCandidateAcceptable(const loggerStoreCandidate* candidate,
                                    const loggerStoreImportResult* result);

//-- Closes the candidate and checks that it reopens with the same records.
esp_err_t loggerStoreCandidateFinish(loggerStoreCandidate* candidate);

//-- Closes and removes the candidate.
void loggerStoreCandidateDiscard(loggerStoreCandidate* candidate);

//-- Replaces the live ring file by the finished, closed ring at journalPath:
//-- closes *live, renames live to backup and journal to live, and reopens
//-- through reopen (which sets *live). On failure the old ring is put back and
//-- outProblem names the step.
esp_err_t loggerStoreSwapRing(const char* livePath, const char* journalPath,
                              ringFileHandle_t** live, bool (*reopen)(void* context), void* context,
                              const char** outProblem);

#endif //-- LOGGER_STORE_IMPORT_H
