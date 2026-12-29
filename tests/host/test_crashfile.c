//-- Crash log rotation and the coredump.bin copy (issue #181).
//--
//--   cc -fsanitize=address,undefined -Icomponents/logger_coredump/include
//--      tests/host/test_crashfile.c -o /tmp/t && /tmp/t
#include <assert.h>
#include <sys/stat.h>

#include "../../components/logger_coredump/logger_crashfile.c"

static char dir[] = "/tmp/crashfileXXXXXX";

static const char* contents(const char* name)
{
  static char text[256];
  char path[PATH_CHARS];
  makePath(path, dir, name);
  FILE* file = fopen(path, "r");

  if (file == NULL)
  {
    return NULL;
  }

  size_t length = fread(text, 1u, sizeof text - 1u, file);
  text[length] = '\0';
  fclose(file);
  return text;
}

static void publish(uint32_t id)
{
  FILE* file = crashFileLogBegin(dir);
  assert(file != NULL);
  crashFileWriteDumpId(file, id, 100u);
  assert(crashFileLogPublish(dir, file) == CRASHFILE_OK);
}

static bool holds(const char* name, const char* id)
{
  const char* text = contents(name);
  return (text != NULL) && (strstr(text, id) != NULL);
}

static uint8_t source[10000];
static bool failRead;

static bool readSource(uint32_t offset, void* out, size_t length, void* userData)
{
  (void)userData;
  memcpy(out, source + offset, length);
  return !failRead;
}

static uint32_t tailOf(uint32_t size)
{
  uint32_t tail;
  memcpy(&tail, source + size - sizeof tail, sizeof tail);
  return tail;
}

static crashFileResult save(uint32_t size, size_t freeBytes)
{
  return crashFileSaveDump(dir, size, tailOf(size), freeBytes, readSource, NULL);
}

static long fileSize(const char* name)
{
  char path[PATH_CHARS];
  struct stat info;
  makePath(path, dir, name);
  return (stat(path, &info) == 0) ? (long)info.st_size : -1;
}

int main(void)
{
  assert(mkdtemp(dir) != NULL);

  assert(!crashFileLogHasDump(dir, 1u));
  publish(1u);
  assert(crashFileLogHasDump(dir, 1u) && !crashFileLogHasDump(dir, 2u));
  assert(contents(LOG_1_NAME) == NULL);

  publish(2u);
  publish(3u);
  publish(4u);
  assert(holds(LOG_NAME, "00000004") && holds(LOG_1_NAME, "00000003"));
  assert(holds(LOG_2_NAME, "00000002"));
  assert(contents(LOG_TMP_NAME) == NULL);

  //-- Power cut after the current log was shifted: nothing older is lost.
  assert(shift(dir, LOG_NAME, LOG_1_NAME));
  publish(5u);
  assert(holds(LOG_NAME, "00000005") && holds(LOG_1_NAME, "00000004"));
  assert(holds(LOG_2_NAME, "00000002"));

  assert(crashFileLogAddDate(dir, 4u, "x") == CRASHFILE_UNCHANGED);
  assert(crashFileLogAddDate(dir, 5u, "2026-12-29 10:00") == CRASHFILE_OK);
  assert(crashFileLogAddDate(dir, 5u, "later") == CRASHFILE_UNCHANGED);
  assert(holds(LOG_NAME, "recorded: 2026-12-29 10:00") && !holds(LOG_NAME, "later"));

  for (size_t index = 0u; index < sizeof source; index++)
  {
    source[index] = (uint8_t)(index * 7u);
  }

  const size_t plenty = 200u * 1024u;
  assert(save(9000u, plenty) == CRASHFILE_OK);
  assert(fileSize(DUMP_NAME) == 9000 && fileSize(DUMP_TMP_NAME) == -1);
  assert(save(9000u, plenty) == CRASHFILE_UNCHANGED);

  //-- A failed copy keeps the old file and leaves no partial one.
  failRead = true;
  assert(save(10000u, plenty) == CRASHFILE_FAILED);
  assert(fileSize(DUMP_NAME) == 9000 && fileSize(DUMP_TMP_NAME) == -1);
  failRead = false;

  //-- Too full even without the old file: it stays.
  assert(save(10000u, 1024u) == CRASHFILE_NO_SPACE);
  assert(fileSize(DUMP_NAME) == 9000);

  //-- Room only once the old file has gone.
  assert(save(10000u, CRASHFILE_DUMP_MARGIN_BYTES) == CRASHFILE_OK);
  assert(fileSize(DUMP_NAME) == 10000);

  crashFileRemoveDump(dir);
  assert(fileSize(DUMP_NAME) == -1);
  assert(save(10000u, CRASHFILE_DUMP_MARGIN_BYTES) == CRASHFILE_NO_SPACE);

  printf("crash file tests passed\n");
  return 0;
}
