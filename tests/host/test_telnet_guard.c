//-- cc -Icomponents/logger_telnet/include tests/host/test_telnet_guard.c
#include <assert.h>
#include <stdio.h>

#include "telnet_guard.h"

int main(void)
{
  static const char* const files[] = {"baseline.state", "contract.state", "fixed.state",
                                      "pricing.aux", "ringlayout.ver"};

  for (int index = 0; index < 5; index++)
  {
    const char* warning = telnetGuardWarning(files[index]);
    assert(warning != NULL);

    for (int other = 0; other < index; other++)
    {
      assert(warning != telnetGuardWarning(files[other]));
    }

    assert(telnetGuardConfirmed(files[index], "yes"));
    assert(telnetGuardConfirmed(files[index], "YES"));
    assert(telnetGuardConfirmed(files[index], "Yes"));
    assert(!telnetGuardConfirmed(files[index], "y"));
    assert(!telnetGuardConfirmed(files[index], "Y"));
    assert(!telnetGuardConfirmed(files[index], ""));
    assert(!telnetGuardConfirmed(files[index], "yes please"));
  }

  assert(telnetGuardWarning("/ringlayout.ver") != NULL);
  assert(telnetGuardWarning("./fixed.state") != NULL);
  assert(telnetGuardWarning("hours.json") == NULL);
  assert(telnetGuardWarning("pricing.aux.tmp") == NULL);
  assert(telnetGuardConfirmed("hours.json", "y"));
  assert(!telnetGuardConfirmed("hours.json", "n"));

  puts("telnet guard tests passed");
  return 0;
}
