#include "logger_json_guard.h"

#include <stdio.h>

//-- Writes one validation error without requiring a reason buffer.
static bool jsonGuardFail(char* reason, size_t reasonSize, const char* message)
{
  if ((reason != NULL) && (reasonSize > 0u))
  {
    snprintf(reason, reasonSize, "%s", message);
  }

  return false;
}

//-- Validates the structural JSON invariants needed before recursive parsing.
//-- The scan is deliberately independent of cJSON so every caller gets the
//-- same string, escape and depth behaviour before it enters the parser.
bool loggerJsonGuardValidate(const char* json, size_t length, char* reason, size_t reasonSize)
{
  if (json == NULL)
  {
    return jsonGuardFail(reason, reasonSize, "JSON document is missing");
  }

  char expectedClose[LOGGER_JSON_GUARD_MAX_DEPTH];
  size_t depth = 0u;
  bool inString = false;
  bool escaped = false;

  for (size_t index = 0u; index < length; index++)
  {
    unsigned char byte = (unsigned char)json[index];

    if (inString)
    {
      if (escaped)
      {
        escaped = false;
      }
      else if (byte == '\\')
      {
        escaped = true;
      }
      else if (byte == '"')
      {
        inString = false;
      }

      continue;
    }

    if (byte == '"')
    {
      inString = true;
      continue;
    }

    if ((byte == '{') || (byte == '['))
    {
      if (depth >= LOGGER_JSON_GUARD_MAX_DEPTH)
      {
        return jsonGuardFail(reason, reasonSize, "the document nests too deeply");
      }

      expectedClose[depth++] = (byte == '{') ? '}' : ']';
      continue;
    }

    if ((byte == '}') || (byte == ']'))
    {
      if ((depth == 0u) || (expectedClose[depth - 1u] != byte))
      {
        return jsonGuardFail(reason, reasonSize, "unbalanced or mismatched braces or brackets");
      }

      depth--;
    }
  }

  if (inString)
  {
    return jsonGuardFail(reason, reasonSize, "unterminated JSON string");
  }

  if (depth != 0u)
  {
    return jsonGuardFail(reason, reasonSize, "unbalanced braces or brackets");
  }

  return true;
}
