//-- lastDSMRlogger - loading of older stored settings blobs

#ifndef LOGGER_SETTINGS_MIGRATE_H
#define LOGGER_SETTINGS_MIGRATE_H

#include <stdbool.h>
#include <stddef.h>

#include "logger_settings.h"

//-- config holds the blobSize bytes read from a stored blob of the current or
//-- an earlier layout; the fields added since then get their defaults. Returns
//-- false, leaving config untouched, for an unknown blob size.
bool loggerSettingsMigrateBlob(loggerSettingsConfig* config, size_t blobSize);

#endif
