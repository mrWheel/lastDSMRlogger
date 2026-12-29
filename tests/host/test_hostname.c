//-- settings load keeps the device's own hostname (issue #183).
//--
//--   cc -fsanitize=address,undefined -Icomponents/logger_settings/include
//--      -Itests/host/stubs -Imanaged_components/mrwheel__parserdsmr/include
//--      tests/host/test_hostname.c -o /tmp/t && /tmp/t
#include <assert.h>

#include "logger_hostname.h"

static const char* after(const char* stored)
{
  static char name[LOGGER_HOSTNAME_MAX];
  loggerHostnameAfterLoad(stored, name, sizeof name);
  return name;
}

int main(void)
{
  assert(strcmp(after("devlogger"), "devlogger") == 0);
  assert(strcmp(after("meter-2"), "meter-2") == 0);
  assert(strcmp(after(""), LOGGER_HOSTNAME_DEFAULT) == 0);
  assert(strcmp(after("Meter"), LOGGER_HOSTNAME_DEFAULT) == 0);
  assert(strcmp(after("-meter"), LOGGER_HOSTNAME_DEFAULT) == 0);
  assert(strcmp(after("my meter"), LOGGER_HOSTNAME_DEFAULT) == 0);

  printf("hostname tests passed\n");
  return 0;
}
