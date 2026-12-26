//-- Snapshot admission rules shared by the store and its host regression test.
#ifndef LOGGER_SNAPSHOT_GUARD_H
#define LOGGER_SNAPSHOT_GUARD_H

#include <stdbool.h>

//-- A snapshot needs an inspectable accepted telegram and no refused counter.
//-- False returns before settings, ring upserts and months backfill are touched.
static inline bool loggerStoreSnapshotAllowed(bool telegramSeen, bool refusedByNegative)
{
  return telegramSeen && !refusedByNegative;
}

#endif //-- LOGGER_SNAPSHOT_GUARD_H
