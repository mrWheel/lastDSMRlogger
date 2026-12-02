<!--
fileVersion: [1] - 02-12-2026 - 17:30
-->
# Coding Rules

- Always read this file first and apply all rules at the start of every modification.

- Use the Allman coding style.
- Use lowerCamelCase naming for variables and functions.
- Use 2 spaces for indentation.
- Place comments above variables and functions using the format: `//-- `
- Write all comments in English.
- Keep all `.md` files always in English.
- Keep all user-facing and internal code messages in English.
- Keep the `setup()` and `loop()` functions as the last functions in code.
- Keep `Aandewiel` exactly as written in names; never convert it to lowerCamelCase.
- Treat `PROG_VERSION` as a literal string; never convert it to lowerCamelCase.
- In C/C++ code, prefer `std::string` instead of Arduino `String` where possible.
- In C/C++ code, prefer `Serial.printf()` and `snprintf()` where possible.
