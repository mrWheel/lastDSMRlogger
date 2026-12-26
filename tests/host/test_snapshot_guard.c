#include "logger_snapshot_guard.h"

#include <stdio.h>

int main(void)
{
  if (loggerStoreSnapshotAllowed(false, false))
  {
    fputs("snapshot ran without a telegram\n", stderr);
    return 1;
  }

  if (loggerStoreSnapshotAllowed(true, true))
  {
    fputs("snapshot ran with a refused negative counter\n", stderr);
    return 1;
  }

  if (loggerStoreSnapshotAllowed(false, true))
  {
    fputs("snapshot ran without a telegram and with a refused counter\n", stderr);
    return 1;
  }

  if (!loggerStoreSnapshotAllowed(true, false))
  {
    fputs("valid snapshot was refused\n", stderr);
    return 1;
  }

  puts("snapshot guard tests passed");
  return 0;
}
