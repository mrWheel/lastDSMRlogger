//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_crashfile.c - crash files on the storage volume
//-- Date: 2026-12-29 · Build: 1
//-- ==========================================================================

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "logger_crashfile.h"

#define PATH_CHARS 64
#define COPY_CHUNK_BYTES 512u
#define BLOCK_BYTES 4096u

#define LOG_NAME "crashLog.txt"
#define LOG_1_NAME "crashLog-1.txt"
#define LOG_2_NAME "crashLog-2.txt"
#define LOG_TMP_NAME "crashLog.tmp"
#define DUMP_NAME "coredump.bin"
#define DUMP_TMP_NAME "coredump.tmp"

static void makePath(char* path, const char* directory, const char* name)
{
  snprintf(path, PATH_CHARS, "%s/%s", directory, name);
}

static bool logHasLine(const char* directory, const char* prefix)
{
  char path[PATH_CHARS];
  makePath(path, directory, LOG_NAME);

  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    return false;
  }

  char line[128];
  bool found = false;
  bool atLineStart = true;

  while (!found && (fgets(line, sizeof line, file) != NULL))
  {
    found = atLineStart && (strncmp(line, prefix, strlen(prefix)) == 0);
    atLineStart = (strchr(line, '\n') != NULL);
  }

  fclose(file);
  return found;
}

bool crashFileLogHasDump(const char* directory, uint32_t dumpId)
{
  char prefix[24];
  snprintf(prefix, sizeof prefix, "dump id: %08" PRIx32, dumpId);
  return logHasLine(directory, prefix);
}

FILE* crashFileLogBegin(const char* directory)
{
  char path[PATH_CHARS];
  makePath(path, directory, LOG_TMP_NAME);
  return fopen(path, "w");
}

void crashFileWriteDumpId(FILE* file, uint32_t dumpId, uint32_t sizeBytes)
{
  fprintf(file, "dump id: %08" PRIx32 " (%" PRIu32 " bytes)\n", dumpId, sizeBytes);
}

//-- stat(), because the LittleFS VFS has no access().
static bool exists(const char* path)
{
  struct stat info;
  return stat(path, &info) == 0;
}

//-- rename() replaces an existing target; a missing source is no error.
static bool shift(const char* directory, const char* from, const char* to)
{
  char source[PATH_CHARS];
  char target[PATH_CHARS];
  makePath(source, directory, from);
  makePath(target, directory, to);

  return !exists(source) || (rename(source, target) == 0);
}

crashFileResult crashFileLogPublish(const char* directory, FILE* file)
{
  char temporary[PATH_CHARS];
  char path[PATH_CHARS];
  makePath(temporary, directory, LOG_TMP_NAME);
  makePath(path, directory, LOG_NAME);

  bool written = (fflush(file) == 0) && !ferror(file);
  written = (fclose(file) == 0) && written;

  if (!written)
  {
    (void)unlink(temporary);
    return CRASHFILE_FAILED;
  }

  //-- Without a current log (a power cut between the renames) the older
  //-- generations stay where they are, so nothing is lost twice.
  if (exists(path))
  {
    if (!shift(directory, LOG_1_NAME, LOG_2_NAME) || !shift(directory, LOG_NAME, LOG_1_NAME))
    {
      (void)unlink(temporary);
      return CRASHFILE_FAILED;
    }
  }

  return (rename(temporary, path) == 0) ? CRASHFILE_OK : CRASHFILE_FAILED;
}

crashFileResult crashFileLogAddDate(const char* directory, uint32_t dumpId, const char* date)
{
  if (!crashFileLogHasDump(directory, dumpId) || logHasLine(directory, "recorded: "))
  {
    return CRASHFILE_UNCHANGED;
  }

  char path[PATH_CHARS];
  makePath(path, directory, LOG_NAME);

  FILE* file = fopen(path, "a");

  if (file == NULL)
  {
    return CRASHFILE_FAILED;
  }

  bool written = (fprintf(file, "recorded: %s\n", date) > 0);
  written = (fclose(file) == 0) && written;

  return written ? CRASHFILE_OK : CRASHFILE_FAILED;
}

//-- Size of the file and its last four bytes; false without such a file.
static bool dumpFileInfo(const char* path, uint32_t* size, uint32_t* tail)
{
  FILE* file = fopen(path, "rb");

  if (file == NULL)
  {
    return false;
  }

  long end = (fseek(file, 0, SEEK_END) == 0) ? ftell(file) : -1;
  *size = (end > 0) ? (uint32_t)end : 0u;
  *tail = 0u;

  if ((end >= (long)sizeof *tail) && (fseek(file, end - (long)sizeof *tail, SEEK_SET) == 0))
  {
    if (fread(tail, 1u, sizeof *tail, file) != sizeof *tail)
    {
      *tail = 0u;
    }
  }

  fclose(file);
  return true;
}

static size_t blocksFor(size_t bytes)
{
  return ((bytes + BLOCK_BYTES - 1u) / BLOCK_BYTES) * BLOCK_BYTES;
}

crashFileResult crashFileSaveDump(const char* directory, uint32_t sizeBytes, uint32_t tailMark,
                                  size_t freeBytes, crashFileReader reader, void* userData)
{
  char path[PATH_CHARS];
  char temporary[PATH_CHARS];
  makePath(path, directory, DUMP_NAME);
  makePath(temporary, directory, DUMP_TMP_NAME);

  //-- A leftover of an interrupted copy only takes up room.
  (void)unlink(temporary);

  uint32_t oldSize = 0u;
  uint32_t oldTail = 0u;
  bool haveOld = dumpFileInfo(path, &oldSize, &oldTail);

  if (haveOld && (oldSize == sizeBytes) && (oldTail == tailMark))
  {
    return CRASHFILE_UNCHANGED;
  }

  size_t needed = blocksFor(sizeBytes) + CRASHFILE_DUMP_MARGIN_BYTES;

  if (freeBytes < needed)
  {
    if (!haveOld || ((freeBytes + blocksFor(oldSize)) < needed) || (unlink(path) != 0))
    {
      return CRASHFILE_NO_SPACE;
    }
  }

  char* chunk = malloc(COPY_CHUNK_BYTES);
  FILE* file = (chunk != NULL) ? fopen(temporary, "wb") : NULL;
  bool written = (file != NULL);

  for (uint32_t offset = 0u; written && (offset < sizeBytes); offset += COPY_CHUNK_BYTES)
  {
    size_t length = sizeBytes - offset;

    if (length > COPY_CHUNK_BYTES)
    {
      length = COPY_CHUNK_BYTES;
    }

    written =
        reader(offset, chunk, length, userData) && (fwrite(chunk, 1u, length, file) == length);
  }

  if (file != NULL)
  {
    written = (fclose(file) == 0) && written;
  }

  free(chunk);

  if (!written || (rename(temporary, path) != 0))
  {
    (void)unlink(temporary);
    return CRASHFILE_FAILED;
  }

  return CRASHFILE_OK;
}

void crashFileRemoveDump(const char* directory)
{
  char path[PATH_CHARS];
  makePath(path, directory, DUMP_NAME);
  (void)unlink(path);
  makePath(path, directory, DUMP_TMP_NAME);
  (void)unlink(path);
}
