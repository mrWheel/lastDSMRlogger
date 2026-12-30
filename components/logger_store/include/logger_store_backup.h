//-- lastDSMRlogger - keeping a ring file before it is rebuilt

#pragma once

#include <stdbool.h>
#include <stddef.h>

//-- Renames the file to the first free backup name and reports that name.
//-- True when the path is free to be created anew: the file was renamed, or
//-- there was none (outName is then empty). False leaves the file untouched.
bool loggerStoreBackupFile(const char* path, unsigned layout, char* outName, size_t outSize);
