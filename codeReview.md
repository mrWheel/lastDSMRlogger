# Code review: lastDSMRlogger

Buildnumber: 3
Last update-date: 2026-12-28

Audience: senior software engineers.

- **Verification of the fixes:** `main`, commit `0cdddcb`, issues #132-#147 except #136 (reverted, closed as not planned). #148 was not re-checked.
- **Original review:** branch `issue130-csv-export`, commit `9b53328`, kept below under "Original review".

## Verdict

Eleven of the fifteen issues are correctly implemented; #144, #139 and #147 were repaired after the verification (PR #168 and #169, v1.4.20). Four are still only partly solved.

Still to fix, in this order:

1. **#143:** a plain `GET /ws` and an ini upload bypass the new protection.
2. **#135, #145, #140:** wrong contract totals, a web server that can still be blocked, and no ring sync while no telegram is retained.

| Issue | Subject | Result | Worst remaining item |
|---|---|---|---|
| #132 | Late gas rotates price buckets | Correct | Low |
| #133 | JSON nesting depth | Correct | None |
| #134 | Settings migration | Correct | Low |
| #135 | Recurring contract charges | **Partly** | High |
| #137 | Wi-Fi backoff and adapter restart | Correct | Low |
| #138 | Empty profile id, version, notes | Correct | Low to medium |
| #139 | Ring sync intervals | Correct (repaired) | None |
| #140 | Snapshot without telegram | **Partly** (issue solved, regression) | Medium |
| #141 | CSV populate validation | Correct | Medium (spec behaviour) |
| #142 | Transactional imports | Correct | None blocking |
| #143 | Origin/Host validation | **Partly** | High |
| #144 | WebSocket body limit | Correct (repaired) | Low |
| #145 | Slow or idle web clients | **Partly** | High |
| #146 | Editor job lifetime | Correct | None blocking |
| #147 | Duplicate rows in exports | Correct (repaired) | None |

## Verification method and limits

- The firmware builds with ESP-IDF 6.0.2 without compiler warnings (32 % of the app slot free).
- All tests in `tests/host` pass. They did not catch any of the defects below. Several Python tests only search the source for strings.
- "Reproduced" means confirmed with an additional host program; "read" means source analysis only.
- During the verification nothing was flashed or run on a device; the stack overflow in #144 followed from frame sizes in the ELF; its runtime symptom was not observed. The line numbers below refer to commit `0cdddcb`.

## Needs attention

### #143 - High: two bypasses

1. **Plain `GET /ws` (read).** The guard is only the pre-handshake callback (`logger_web.c:6006-6012`), which ESP-IDF calls for upgrade requests only. `handleWebSocket` registers the client and claims control before checking the method (`:5033-5077`), so an `<img src=".../ws">` on any page evicts the user's session. **Fix:** reject `HTTP_GET` before `wsClientAdd`.
2. **Ini upload (read).** `applySettingsFromIni` starts from the stored settings, password included (near `:1812`). Posting only a new `brokerUrl` to `/api/v3/config` sends the stored password to the new broker. **Fix:** move the changed-broker check into `applySettingsCandidate`; clear the password unless the ini supplies one.
3. **Medium (reproduced):** only the IP, `hostname` and `hostname.local` are accepted. `dsmrlogger.lan`, `dsmrlogger.fritz.box`, `dsmrlogger.local.`, a reverse proxy name and an mDNS conflict name get 403. Consider a configurable alias.
4. Low: when the broker changes, the password is cleared but the save only reports success.

### #135 - High: contract totals (period arithmetic itself is correct)

1. **High (reproduced):** closed accruals disappear after about 6 days. `pricing.aux` holds 160 records, first in first out (`logger_pricing.c:476-479`), at about 25 a day; the web then falls back to the legacy network amount (`logger_web.c:2506-2508`). **Fix:** evict per ring, matching each ring's capacity.
2. **High (read):** without a contract an aux record with accrual 0 is still written and replaces `networkCostsEuro` (`logger_web.c:2504-2508`), so network costs drop out of the all-in total, contrary to `contractHelp_en.md`. **Fix:** flag records whose accrual comes from a contract.
3. **Medium (reproduced):** only the revision active at the period start counts (`logger_contract.c:3904`). A first revision effective 15 January gives January 0.0000. **Fix:** split the period at revision boundaries.
4. **Medium (reproduced):** a reboot across a period end leaves the accrual partial (January 9.8253 instead of 10.00). **Fix:** recompute ended periods on load or on read.

### #145 - High: the httpd task can still be blocked (read, IDF 6.0.2 sources)

- Unread request bodies are drained without an overall deadline (403 replies, "exceeds the bound" replies, contract POST without `generation`, GET with a body). `Content-Length: 1000000` followed by one byte every 4 s blocks the web interface. **Fix:** `shutdown()` the socket or drain with the same deadline on every early return.
- WebSocket frame header and payload reads have no deadline.
- Medium: trickled request headers are limited only by the 5 s per-read timeout.

### #140 - Medium: no ring sync without a retained telegram (read)

The issue itself is solved (`logger_store.c:6352-6360`). But `storeTask` now skips all `syncRing` calls and the `syncDoneSem` signal when the snapshot is refused (`:6962-6965`). After a reboot with a silent meter, SPA [Sync] and [Restart] report failure after a timeout. `loggerStoreSetOpenPeriodAmount` can also update a row and return `ESP_FAIL` without committing it (`:7615-7622`). **Fix:** always run due and forced syncs and give the semaphore; skip only upsert and backfill.

## Repaired after the verification

- **#144 (PR #168):** `formGet` decodes straight from the body and the view report has a 128 byte buffer; `logger_web` rejects frames above 4096 bytes at compile time. Frames now: `formGet` 32, `handleViewReport` 192. On the device one settings save from the SPA and one view report passed without a reboot; the save reply was not captured.
- **#139 / #147 (PR #169):** the walk no longer de-duplicates; a walk that a write invalidates starts over. The old walk also dropped rows older than the ring period after a gap, because their reported slot number repeats. On the device the hours export now lists three such rows. An editor save was not run on the device.
- **Still open (low):** binary, fragmented and ping WebSocket frames are allocated at the length the client claims.

## Remarks on the correctly solved issues

| Issue | Remark | Suggested change |
|---|---|---|
| #132 | Gas and electricity slices both add `coveredSec` (`logger_pricing.c:789`), so an hour can report 7200 s (older than the fix) | Count electricity slices only |
| #134 | A custom single sync interval loads as 10/60/360, as before; header comments contradict each other | Correct the comments or copy the value |
| #134 | `test_settings_migration.c` takes its sizes from the loader's own table | Assert the literal historical sizes |
| #137 | Associated without an address and without a seen `STA_CONNECTED` never retries (reproduced, older gap) | In resync, arm the IP deadline |
| #137 | Results of `esp_wifi_stop()` / `esp_wifi_start()` are ignored (`app_main.c:1233-1234`) | Log failures |
| #138 | Skipped frames keep appending M-Bus mismatch notes to the previous record (`logger_receiver.c:1637-1645`) | Append only for stored frames, once |
| #138 | Notes are truncated with four untyped channels | Larger buffer or one combined note |
| #141 | Default merge on the months ring can write nothing after the synthetic backfill (read) | Let merge replace backfill rows, or document overwrite |
| #141 | JSON import accepts duplicate timestamps (`logger_store.c:4938`, read) | Reject equal keys after sorting |

Also: `projectPrompt.md` section 14 and `README.md` refer to `recoveryWiFi.md`, which was not found in the repository or its history.

# Original review

Review of commit `9b53328`. Line numbers and statements below refer to that commit.

## Original verdict

The architecture is sound: clear component boundaries, mostly one owner per shared resource, a careful journal-and-rename path for editor saves and all-or-nothing tariff ingestion. The weak points are at the edges: period rollover in pricing, settings migration, import paths that bypass the transactional machinery, and input limits.

Fix #132, #133, #140 and #142 first. They can lose stored data or crash the device.

## Method and limits

- Static review against `projectPrompt.md` and `codingRules.md`, with host reproductions for #132, #135 and #137, and a host probe of the depth guard in #133.
- Nothing was flashed or run on target.
- The build with ESP-IDF 6.0.2 succeeds without compiler warnings: 2.59 MiB image, 32 % of the app slot free.
- Not fully reviewed: parts of the web JSON builders, `app.js`, `style.css`, `index.html`, some contract section handlers, telnet status printing and the text engine of the board component.

Paths below are relative to the repository root.

## Findings with an issue

| Severity | Issue | Finding | Location |
|---|---|---|---|
| Critical | #132 | A late gas slice rotates the price buckets backwards and wipes ring amounts | `components/logger_tariffs/logger_pricing.c:662` |
| Critical | #133 | JSON depth guard can be bypassed or is absent; deep nesting can overflow task stacks | `logger_tariffs.c:764`, `logger_web.c:3049`, `logger_store.c:4546` |
| High | #134 | Settings migration discards the configuration for most older layouts | `logger_settings.c:720-830` |
| High | #135 | Recurring contract charges accrue wrong amounts (EUR 10 per month gives 310.00 on the January row) | `logger_contract.c:3854-3894` |
| High | #136 | `mqtts://` cannot connect; configured port ignored for URIs without one | `logger_mqtt.c:408-445` |
| High | #137 | Wi-Fi reconnect backoff and adapter restart never take effect | `main/app_main.c:1236-1242` |
| High | #138 | Profile id, reported version and capture notes are always empty (`sizeof *array`) | `logger_receiver.c:1333, 1335, 1455` |
| High | #139 | Every ring is written and fsynced every minute; sync intervals have no effect | `logger_store.c:136, 755-756` |
| High | #140 | A snapshot without any accepted telegram writes zeros into the rings | `logger_store.c:6012-6138` |
| High | #141 | CSV populate accepts unknown or mismatched headers, destroys data and reports success | `logger_store.c:3606-3754` |
| High | #142 | Overwrite imports are not transactional and ignore write failures | `logger_store.c:3754, 4648-4677` |
| High | #143 | No Origin/Host validation; stored MQTT password can be redirected to another broker | `logger_web.c:4956, 5893, 1470-1491` |
| High | #144 | A normal settings save can exceed the 768-byte WebSocket limit | `logger_web.c:112, 5079-5083` |
| High | #145 | A few idle or slow clients block the whole web interface | `logger_web.c:5809-5822` |
| Medium | #146 | The editor job can be used after the caller has timed out | `logger_store.c:2788-2827` |
| Medium | #147 | Exports can duplicate a row while the minute snapshot runs | `logger_store.c:1652-1758` |
| Medium | #148 | Git hooks stage changes the developer did not stage | `tools/git-hooks/` |

Each issue describes the failure and the proposed fix. #144 and #147 were derived from the code and not executed.

## Other medium findings (no issue yet)

Not re-checked during the verification. Since then, imports run on the store task (commit `18a66ca`) and host tests exist in `tests/host`, so the rows on import serialisation and missing tests may be outdated.

| Where | Finding | Suggested change |
|---|---|---|
| `logger_store.h` record layout | `float` cannot hold 3-decimal cumulative readings (spacing about 0.008 at 80 000), so deltas jitter and round trips are not lossless | Store integer milli-units or `double`, with migration |
| `logger_store.c:2502-2520` | After a real outage gap any editor save re-dates all older records. This follows specification section 8 | Reconsider the rule: keep legal, strictly decreasing keys with gaps |
| `logger_store.c:759-797` | One unopenable ring disables the whole store, including the means to repair it | Quarantine the bad file and keep the others running |
| `logger_store.c:759-772` | Create-before-open can turn an interrupted months resize into an empty ring | Try open and library recovery first |
| `logger_store.c:4244-4274, 5101-5112` | An exported CSV with a negative or large gap delta is refused on re-import | Relax the bounds for re-import or encode gaps |
| `logger_store.c:4720, 5999-6150` | Imports are not serialised against the minute snapshot | Let the snapshot take the writer lock |
| `logger_mqtt.c:277, 826-829` | Data race on the pending tariff buffer | Transfer ownership through a queue or mutex |
| `logger_contract.c:69, 739` | `nan` passes range validation | Require `isfinite` |
| `logger_tariffs.c:964` | Prices such as `1e39` become `inf` as `float` | Range check before the cast |
| `logger_settings.c:1437` | `settings save` writes the MQTT password to the guest share | Omit it from the file |
| `logger_telnet.c:483-497` | A stalled client blocks the console, including takeover | Send timeout and keep-alive |
| `logger_board.c:2616-2624` | The fallback draw runs FreeType on a small caller stack | Do not draw inline; report the error |
| `main/app_main.c:500-515` | Network configuration and mDNS are updated from two tasks without synchronisation | Post an event to the Wi-Fi task |
| `logger_web.c:5317-5324` | An unchecked allocation is dereferenced in the contract GET | Check it and return 500 |
| `logger_web.c:5207, 5518-5528` | A telnet contract load does not advance the web generation token | Keep the token in `logger_contract` |
| `.github/workflows/tag-release.yml` | No build or test job; old releases are deleted before the new one exists; `curl` failures are silent | Build first, create then clean up, fail on HTTP errors |
| `main/idf_component.yml`, `.gitignore` | Dependencies are not pinned and the lock file is ignored | Commit `dependencies.lock` |
| `sdkconfig.defaults` | OTA has no rollback | Enable rollback and confirm the image after startup |
| repository root | No LICENSE or notices although GPL-3.0 components are linked | Add a licence and third-party notice |
| whole project | No automated tests | Host tests for pricing, import parsing, migration and contract code |

## Low findings

- **Store:** consumption edits do not check the older row checksum required by section 8; every save rounds untouched rows; `.upload.tmp` is not cleaned at boot; a missing layout marker wipes all rings; concurrent sync waiters share one semaphore.
- **Web:** `Cache-Control: no-store` is missing on several responses; 404 and 503 collapse to 400 and 500; a 16 KiB leak on one error path; some JSON strings are not escaped; control frame replies bypass the send lock.
- **Runtime:** the feed task starts before the active configuration is updated; a settings save can log a false "no telegram" event; each DHCP boot restarts the lease once; a lost `STA_CONNECTED` event is not reconciled.
- **Services:** unlocked read-modify-write of settings; pending telnet questions survive a new session; contract replace is not power safe; a failed tariff load can overwrite the stored schedule; an INFO log every second; a 29 KB internal RAM allocation for `contract load`.
- **Repository:** documentation drift (parserDSMR version, OTA slot and image size, view count, flash size); `__pycach__` typo in `.gitignore`; a tracked, machine-specific `.vscode/settings.json`; duplicate "name 2" files in build and managed component folders, probably from folder synchronisation.

## Maintainability

- `logger_store.c` (about 7,200 lines) holds ring lifecycle, editor, two importers, exporters and task handling. Split it along those lines.
- Import paths, CSV row formatters, ringfile serialisers and the journal swap are duplicated. Each should exist once.
- Cross-task requests use several mechanisms. One owned job queue would remove #146 and the shared semaphore problem.
- Much of the risky logic is pure and can be tested on the host without hardware.
