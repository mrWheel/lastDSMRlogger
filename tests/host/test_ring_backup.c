//-- A ring file is kept before it is rebuilt (issue #191). Run from the
//-- repository root:
//--
//--   cc -Icomponents/logger_store/include tests/host/test_ring_backup.c \
//--      components/logger_store/logger_store_backup.c -o $TMPDIR/trb && $TMPDIR/trb

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "logger_store_backup.h"

static void put(const char* path, const char* text)
{
  FILE* file = fopen(path, "wb");
  assert(file != NULL);
  fputs(text, file);
  fclose(file);
}

static void expect(const char* path, const char* text)
{
  char read[32] = "";
  FILE* file = fopen(path, "rb");
  assert(file != NULL);
  assert(fread(read, 1u, sizeof read - 1u, file) == strlen(text));
  fclose(file);
  assert(strcmp(read, text) == 0);
}

int main(void)
{
  char folder[] = "/tmp/ringbackupXXXXXX";
  char path[64];
  char name[96];
  char tiny[8];

  assert(mkdtemp(folder) != NULL);
  assert(chdir(folder) == 0);
  strcpy(path, "hours.rfs");

  //-- Nothing to keep.
  assert(loggerStoreBackupFile(path, 3u, name, sizeof name) && (name[0] == '\0'));

  //-- Every backup keeps its own contents; none is overwritten.
  for (int number = 1; number <= 9; number++)
  {
    char text[16];
    snprintf(text, sizeof text, "data%d", number);
    put(path, text);
    assert(loggerStoreBackupFile(path, 3u, name, sizeof name));
    assert(access(path, F_OK) != 0);
    expect(name, text);
  }

  expect("hours.rfs.v3.bak", "data1");
  expect("hours.rfs.v3.2.bak", "data2");

  //-- No free name, or a name that does not fit: the file stays.
  put(path, "keep");
  assert(!loggerStoreBackupFile(path, 3u, name, sizeof name));
  expect(path, "keep");
  assert(!loggerStoreBackupFile(path, 4u, tiny, sizeof tiny));
  expect(path, "keep");

  //-- A rename that fails leaves the file.
  assert(mkdir("sub", 0700) == 0);
  put("sub/days.rfs", "days");
  assert(chmod("sub", 0500) == 0);
  assert(!loggerStoreBackupFile("sub/days.rfs", 3u, name, sizeof name));
  expect("sub/days.rfs", "days");
  assert(chmod("sub", 0700) == 0);

  puts("ring backup tests passed");
  return 0;
}
