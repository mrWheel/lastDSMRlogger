#include "logger_json_guard.h"

#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void expectValid(const char* name, const char* json)
{
  char reason[160] = "";

  if (!loggerJsonGuardValidate(json, strlen(json), reason, sizeof reason))
  {
    fprintf(stderr, "%s: expected valid, got: %s\n", name, reason);
    failures++;
  }
}

static void expectInvalid(const char* name, const char* json)
{
  char reason[160] = "";

  if (loggerJsonGuardValidate(json, strlen(json), reason, sizeof reason))
  {
    fprintf(stderr, "%s: expected invalid, but the guard accepted it\n", name);
    failures++;
  }
}

static void expectParseDepth(const char* name, const char* json, bool shouldParse)
{
  char reason[160] = "";
  bool safe = loggerJsonGuardValidate(json, strlen(json), reason, sizeof reason);
  cJSON* root = safe ? cJSON_Parse(json) : NULL;

  if (shouldParse != (root != NULL))
  {
    fprintf(stderr, "%s: unexpected parse result (guard=%d)\n", name, safe ? 1 : 0);
    failures++;
  }

  cJSON_Delete(root);
}

static void expectDeepDocumentRejected(void)
{
  const size_t depth = 999u;
  const size_t length = (depth * 2u) + 1u;
  char* json = (char*)malloc(length + 1u);

  if (json == NULL)
  {
    fprintf(stderr, "999 nested levels: could not allocate the regression document\n");
    failures++;
    return;
  }

  for (size_t index = 0u; index < depth; index++)
  {
    json[index] = '[';
    json[length - 1u - index] = ']';
  }

  json[depth] = '0';
  json[length] = '\0';
  expectInvalid("999 nested levels", json);
  free(json);
}

int main(void)
{
  expectValid("empty object", "{}");
  expectValid("tariff shape", "{\"schemaVersion\":1,\"intervals\":[{\"start\":1}]}");
  expectValid("brackets in strings", "{\"text\":\"}]}{[\",\"nested\":[1]}");
  expectValid("escaped quotes and backslashes", "{\"text\":\"\\\\\\\"}]}\"}");
  expectValid("depth six", "[[[[[[0]]]]]]");
  expectInvalid("depth seven", "[[[[[[[0]]]]]]]");
  expectInvalid("naive guard bypass", "[ \"}\", [[[[[[0]]]]]], \"{\" ]");
  expectInvalid("unterminated string", "{\"text\":\"abc}");
  expectInvalid("escaped terminal quote", "{\"text\":\"abc\\\"}");
  expectInvalid("mismatched brackets", "{\"text\":[1}]}");
  expectInvalid("extra closing bracket", "{}]");

  expectParseDepth("valid depth six", "[[[[[[0]]]]]]", true);
  expectParseDepth("rejected depth seven", "[[[[[[[0]]]]]]]", false);
  expectDeepDocumentRejected();

  if (failures != 0)
  {
    fprintf(stderr, "%d JSON guard test(s) failed\n", failures);
    return 1;
  }

  puts("JSON guard tests passed");
  return 0;
}
