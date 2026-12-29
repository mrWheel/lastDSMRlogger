//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_crashfile.h - crash files on the storage volume
//-- Date: 2026-12-29 · Build: 1
//--
//-- File handling for crashLog.txt (three generations) and coredump.bin.
//-- Plain stdio only, so the host test runs the same code.
//-- ==========================================================================

#ifndef LOGGER_CRASHFILE_H
#define LOGGER_CRASHFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

//-- Room kept free on the volume beside coredump.bin, for the ring files,
//-- exports and settings.
#define CRASHFILE_DUMP_MARGIN_BYTES (32u * 1024u)

typedef enum
{
  CRASHFILE_OK = 0,
  CRASHFILE_UNCHANGED, //-- the file already holds this dump
  CRASHFILE_NO_SPACE,
  CRASHFILE_FAILED,
} crashFileResult;

//-- True when <directory>/crashLog.txt describes the dump with this id.
bool crashFileLogHasDump(const char* directory, uint32_t dumpId);

//-- Opens the temporary file a new log is written into.
FILE* crashFileLogBegin(const char* directory);

//-- The line that identifies the dump; write it near the top of the log.
void crashFileWriteDumpId(FILE* file, uint32_t dumpId, uint32_t sizeBytes);

//-- Closes the temporary file and, when it was written completely, shifts
//-- the generations and puts it in place as crashLog.txt.
crashFileResult crashFileLogPublish(const char* directory, FILE* file);

//-- Appends the "recorded:" line to crashLog.txt when it describes this dump
//-- and carries no such line yet.
crashFileResult crashFileLogAddDate(const char* directory, uint32_t dumpId, const char* date);

//-- Copies length bytes at offset of the stored dump into out.
typedef bool (*crashFileReader)(uint32_t offset, void* out, size_t length, void* userData);

//-- Makes <directory>/coredump.bin hold the dump of sizeBytes ending in
//-- tailMark. freeBytes is the free space of the volume.
crashFileResult crashFileSaveDump(const char* directory, uint32_t sizeBytes, uint32_t tailMark,
                                  size_t freeBytes, crashFileReader reader, void* userData);

void crashFileRemoveDump(const char* directory);

#endif //-- LOGGER_CRASHFILE_H
