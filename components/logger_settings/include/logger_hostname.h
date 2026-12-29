//-- ==========================================================================
//-- lastDSMRlogger - P1 smart meter logger
//-- File: logger_hostname.h - hostname rules
//-- Date: 2026-12-29 · Build: 1
//-- ==========================================================================

#ifndef LOGGER_HOSTNAME_H
#define LOGGER_HOSTNAME_H

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "logger_settings.h"

//-- The name a device carries when none is stored.
#define LOGGER_HOSTNAME_DEFAULT "dsmrlogger"

//-- True when the text is a usable hostname: empty (device default) or a
//-- lowercase DNS label of letters, digits and dashes, starting and ending
//-- on an alphanumeric and at most LOGGER_HOSTNAME_MAX - 1 characters long.
static inline bool loggerHostnameOk(const char* text)
{
  size_t length = strlen(text);

  if (length == 0u)
  {
    return true;
  }

  if ((length > (LOGGER_HOSTNAME_MAX - 1u)) || (!isalnum((unsigned char)text[0])) ||
      (!isalnum((unsigned char)text[length - 1u])))
  {
    return false;
  }

  for (size_t index = 0u; index < length; index++)
  {
    char character = text[index];

    if (!islower((unsigned char)character) && !isdigit((unsigned char)character) &&
        (character != '-'))
    {
      return false;
    }
  }

  return true;
}

//-- The hostname a settings file load leaves behind: the device's own one when
//-- it has a valid one, else the default. A file never renames a device.
static inline void loggerHostnameAfterLoad(const char* stored, char* out, size_t outSize)
{
  bool keep = (stored[0] != '\0') && loggerHostnameOk(stored);

  snprintf(out, outSize, "%s", keep ? stored : LOGGER_HOSTNAME_DEFAULT);
}

#endif //-- LOGGER_HOSTNAME_H
