//-- Shared JSON structural pre-scan for every cJSON entry point.
#ifndef LOGGER_JSON_GUARD_H
#define LOGGER_JSON_GUARD_H

#include <stdbool.h>
#include <stddef.h>

//-- Valid tariff and ringfile documents need at most three and four levels.
//-- Six leaves headroom while keeping recursive cJSON stacks bounded.
#define LOGGER_JSON_GUARD_MAX_DEPTH 6u

//-- Validates string termination, bracket matching and the structural depth.
//-- Brackets inside quoted strings and escaped quotes do not affect depth.
//-- On failure, reason receives a short English explanation when supplied.
bool loggerJsonGuardValidate(const char* json, size_t length, char* reason, size_t reasonSize);

#endif //-- LOGGER_JSON_GUARD_H
