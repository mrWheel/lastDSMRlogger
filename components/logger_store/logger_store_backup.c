//-- lastDSMRlogger - keeping a ring file before it is rebuilt
//--
//-- A ring file that this firmware cannot use is never deleted: it is
//-- renamed to <path>.v<layout>.bak first. The rename is atomic on
//-- LittleFS and needs no free space, so the backup is complete at every
//-- instant and a power cut cannot lose records.

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

#include "logger_store_backup.h"

//-- The most backups of one ring and layout; beyond it nothing is moved.
#define BACKUP_MAX_PER_LAYOUT 9u

bool loggerStoreBackupFile(const char* path, unsigned layout, char* outName, size_t outSize)
{
  struct stat info;

  if (outSize > 0u)
  {
    outName[0] = '\0';
  }

  if (stat(path, &info) != 0)
  {
    //-- Only a file that is really absent needs no backup.
    return errno == ENOENT;
  }

  for (unsigned number = 1u; number <= BACKUP_MAX_PER_LAYOUT; number++)
  {
    int length = (number == 1u) ? snprintf(outName, outSize, "%s.v%u.bak", path, layout)
                                : snprintf(outName, outSize, "%s.v%u.%u.bak", path, layout, number);

    if ((length < 0) || ((size_t)length >= outSize))
    {
      return false;
    }

    //-- rename() replaces its target, so an earlier backup is skipped.
    if (stat(outName, &info) == 0)
    {
      continue;
    }

    return (errno == ENOENT) && (rename(path, outName) == 0);
  }

  return false;
}
