//-- Transactional imports (issue #142): the real candidate and swap code on the
//-- real ring file store, with storage failures injected. Run from the
//-- repository root (managed_components must be present), in a clean directory
//-- for the binary:
//--
//--   R=managed_components/mrwheel__ring_file_store; C=components
//--   cc -Itests/host/stubs -I$C/logger_store/include -I$R/include -I$R/src \
//--      tests/host/test_import_txn.c $R/src/*.c -o /tmp/test_import_txn
//--   (cd /tmp && ./test_import_txn)

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

//-- The swap's renames fail on demand.
static int renameCalls;
static int renameFailAt;

static int testRename(const char* from, const char* to)
{
  if (++renameCalls == renameFailAt)
  {
    errno = EIO;
    return -1;
  }

  return rename(from, to);
}

#define rename testRename
#include "../../components/logger_store/logger_store_import.c"
#undef rename

#include "rfs_file_io.h"

#define LIVE "hours.rfs"

typedef struct
{
  ringFileKeyFields_t keys;
  loggerMeterRecord meter;
} Row;

static ringFileHandle_t* live;

//-- ---- storage failures: every write after the first writesLeft fails ----

static int writesLeft = -1;

static ssize_t failingWrite(int fd, const void* buffer, size_t count)
{
  if (writesLeft == 0)
  {
    errno = ENOSPC;
    return -1;
  }

  if (writesLeft > 0)
  {
    writesLeft--;
  }

  return write(fd, buffer, count);
}

static bool reopen(void* context)
{
  (void)context;
  const ringFileOpenConfig_t config = {.expectedSchemaId = "YYMMDDhh",
                                       .expectedRecordSize = sizeof(loggerMeterRecord),
                                       .persistMode = RING_FILE_PERSIST_BUFFERED};
  return ringFileOpen(LIVE, &config, &live) == ESP_OK;
}

static uint64_t stamp(int hour)
{
  return 20261227000000ULL + ((uint64_t)hour * 10000ULL);
}

static void freshLive(void)
{
  if (live != NULL)
  {
    ringFileClose(live);
    live = NULL;
  }

  remove(LIVE);
  remove(LIVE ".lck");
  const ringFileConfig_t config = {.maxRecords = 4u,
                                   .schemaId = "YYMMDDhh",
                                   .recordSize = sizeof(loggerMeterRecord),
                                   .persistMode = RING_FILE_PERSIST_BUFFERED};
  assert(ringFileCreate(LIVE, &config, &live) == ESP_OK);

  for (int hour = 10; hour < 13; hour++)
  {
    const loggerMeterRecord record = {.gasDeliveredM3 = (float)hour};
    assert(ringFileAdd(live, stamp(hour), &record) == ESP_OK);
  }
}

//-- The live ring as "hour=gas" pairs, oldest first.
static const char* contents(void)
{
  static char text[128];
  Row row;
  ringFileIterator_t iterator = {0};
  size_t length = 0u;
  text[0] = '\0';
  esp_err_t result = ringFileIteratorBegin(live, &iterator, RING_FILE_ITER_OLDEST, NULL, &row);

  while (result == ESP_OK)
  {
    length += (size_t)snprintf(text + length, sizeof text - length, "%d=%.0f ",
                               (int)(row.keys.usedKey % 100u), row.meter.gasDeliveredM3);
    result = ringFileIteratorNext(live, &iterator, &row);
  }

  return text;
}

//-- The same sequence the import task runs.
static esp_err_t import(loggerPopulateMode_t mode, const int* hours, int count,
                        loggerStoreImportResult* result)
{
  loggerStoreCandidate candidate;
  memset(result, 0, sizeof *result);
  esp_err_t outcome = loggerStoreCandidateBegin(&candidate, LIVE, live, "YYMMDDhh", mode);

  if (outcome != ESP_OK)
  {
    return outcome;
  }

  for (int index = 0; index < count; index++)
  {
    const loggerMeterRecord record = {.gasDeliveredM3 = (float)(100 + hours[index])};

    const esp_err_t edited = loggerStoreCandidateWrite(&candidate, stamp(hours[index]), &record);

    if (edited == ESP_OK)
    {
      result->bucketsWritten++;
    }
    else if (edited != RING_FILE_STORE_ERR_DUPLICATE_KEY)
    {
      result->bucketsRefused++;
    }
  }

  if (!loggerStoreCandidateAcceptable(&candidate, result))
  {
    outcome = ESP_FAIL;
  }
  else if (result->bucketsWritten > 0u)
  {
    outcome = loggerStoreCandidateFinish(&candidate);

    if (outcome == ESP_OK)
    {
      const char* problem = "";
      outcome = loggerStoreSwapRing(LIVE, candidate.path, &live, reopen, NULL, &problem);
    }
  }

  loggerStoreCandidateDiscard(&candidate);
  return outcome;
}

static void expect(const char* want)
{
  if (strcmp(contents(), want) != 0)
  {
    printf("ring holds '%s', want '%s'\n", contents(), want);
    exit(1);
  }

  assert(access(LIVE LOGGER_STORE_JOURNAL_SUFFIX, F_OK) != 0);
  assert(access(LIVE LOGGER_STORE_BACKUP_SUFFIX, F_OK) != 0);
}

#define BEFORE "10=10 11=11 12=12 "

int main(void)
{
  loggerStoreImportResult result;
  const int fresh[] = {13, 14};
  const int backfill[] = {9, 11};
  const int tooOld[] = {13, 2};
  const int unknown[] = {11, 20};

  freshLive();
  assert(import(LOGGER_POPULATE_OVERWRITE, fresh, 2, &result) == ESP_OK);
  expect("13=113 14=114 ");

  freshLive();
  assert(import(LOGGER_POPULATE_MERGE, backfill, 2, &result) == ESP_OK);
  expect("9=109 10=10 11=11 12=12 ");

  //-- Merge is backfill only: an existing period is left untouched, not edited.
  freshLive();
  const int existing[] = {11};
  assert(import(LOGGER_POPULATE_MERGE, existing, 1, &result) == ESP_OK);
  expect("10=10 11=11 12=12 ");
  assert(result.bucketsWritten == 0u);
  assert(result.bucketsRefused == 0u);

  //-- One refused row: an overwrite changes nothing, a merge keeps the rest.
  freshLive();
  assert(import(LOGGER_POPULATE_OVERWRITE, tooOld, 2, &result) != ESP_OK);
  expect(BEFORE);
  assert(import(LOGGER_POPULATE_MERGE, tooOld, 2, &result) == ESP_OK);
  assert(result.bucketsRefused == 1u);
  expect("10=10 11=11 12=12 13=113 ");

  //-- Update mode: an unknown key is refused; nothing but refusals fails.
  freshLive();
  assert(import(LOGGER_POPULATE_UPDATE, unknown, 2, &result) == ESP_OK);
  expect("10=10 11=111 12=12 ");
  assert(import(LOGGER_POPULATE_UPDATE, unknown + 1, 1, &result) != ESP_OK);
  expect("10=10 11=111 12=12 ");

  //-- An empty overwrite never empties the ring.
  freshLive();
  assert(import(LOGGER_POPULATE_OVERWRITE, fresh, 0, &result) != ESP_OK);
  expect(BEFORE);

  //-- The volume fails at every possible write: the old ring or a failure,
  //-- never a partial ring.
  const rfsIoHooks_t hooks = {.write = failingWrite};

  for (int mode = LOGGER_POPULATE_MERGE; mode <= LOGGER_POPULATE_OVERWRITE; mode++)
  {
    const int rows[] = {11, 12, 13};
    int failures = 0;

    for (int allowed = 0;; allowed++)
    {
      freshLive();
      assert(ringFileSync(live) == ESP_OK);
      ringFileStoreSetIoHooks(&hooks);
      writesLeft = allowed;
      const esp_err_t outcome = import((loggerPopulateMode_t)mode, rows, 3, &result);
      writesLeft = -1;
      ringFileStoreSetIoHooks(NULL);

      if (outcome == ESP_OK)
      {
        break;
      }

      expect(BEFORE);
      failures++;
    }

    assert(failures > 3);
    printf("mode %d: %d failure points left the ring untouched\n", mode, failures);
  }

  //-- Either rename of the swap failing restores the old ring.
  for (int failAt = 1; failAt <= 2; failAt++)
  {
    freshLive();
    renameCalls = 0;
    renameFailAt = failAt;
    assert(import(LOGGER_POPULATE_OVERWRITE, fresh, 2, &result) != ESP_OK);
    renameFailAt = 0;
    expect(BEFORE);
  }

  ringFileClose(live);
  remove(LIVE);
  puts("import transaction tests passed");
  return 0;
}
