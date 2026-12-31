#pragma once

#include <stdbool.h>
#include <string.h>
#include <strings.h>

//-- The state files of the logger: deleting one is explained first and only
//-- a full "yes" confirms it.
typedef struct
{
  const char* name;
  const char* warning;
} telnetGuardedFile;

//-- The warning for a guarded file, NULL for every other file. Any spelling
//-- with a directory part ("/x", "./x") counts as the file itself.
static inline const char* telnetGuardWarning(const char* fileName)
{
  static const telnetGuardedFile guarded[] = {
      {"baseline.state", "It records up to which meter readings consumption has been priced.\r\n"
                         "The running logger writes it again at the next ring synchronisation.\r\n"
                         "If it restarts before that, the consumption while it was off stays\r\n"
                         "unpriced."},
      {"contract.state", "It records the energy contract revision in effect and when it was\r\n"
                         "stamped. It is written again when the contract is next loaded.\r\n"
                         "Stored amounts and the contract itself are not changed."},
      {"fixed.state", "It records the fixed costs built up in the current hour, day and month.\r\n"
                      "If the logger restarts before writing it again, those are estimated\r\n"
                      "from the ring records and can come out wrong."},
      {"pricing.aux", "It holds the billing details of the stored periods: time covered,\r\n"
                      "unpriced and estimated marks, currency and the repeated autumn hour.\r\n"
                      "The running logger writes it again when a period closes. If it restarts\r\n"
                      "before that, these details are lost. Stored amounts remain."},
      {"ringlayout.ver",
       "WARNING: without this file the next restart treats the ring files as an\r\n"
       "old layout. The hour, day and month history is moved to backup files\r\n"
       "(*.bak) and the logger starts with EMPTY rings."},
  };

  const char* slash = strrchr(fileName, '/');
  const char* leaf = (slash != NULL) ? slash + 1 : fileName;

  for (size_t index = 0u; index < sizeof guarded / sizeof guarded[0]; index++)
  {
    if (strcmp(leaf, guarded[index].name) == 0)
    {
      return guarded[index].warning;
    }
  }

  return NULL;
}

//-- Whether an answer confirms a delete: a guarded file takes only "yes",
//-- any other file "y" too. Letter case does not matter.
static inline bool telnetGuardConfirmed(const char* fileName, const char* answer)
{
  return (strcasecmp(answer, "yes") == 0) ||
         ((telnetGuardWarning(fileName) == NULL) && (strcasecmp(answer, "y") == 0));
}
