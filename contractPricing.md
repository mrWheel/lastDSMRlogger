# Contract-based pricing (issue #187): design note

Buildnumber: 7 - Last update-date: 2026-12-30

`energyContract.ini` becomes the only source of baseline prices and recurring
costs. The work was split in five steps.

## 1. The resolver (step 1, done)

In `components/logger_contract`, pure functions without clock or locking. The
caller holds `loggerContractLock` around them for the installed model.

| Function | Answers |
|---|---|
| `loggerContractResolvePrices(contract, instant, dynamicEnabled, dynamic, out)` | final gross price, source and flags per channel and T1/T2, revision id, currency |
| `loggerContractNextPriceBoundary(contract, instant)` | next revision start, unit-charge date or time-of-use edge |
| `loggerContractResolveFixedCosts(contract, from, to, out)` | applied recurring costs, `configured`, `complete` |
| `loggerContractResolveCharges(...)` | the same costs per charge line |

### Precedence, per channel

1. Dynamic Tariffs enabled and the interval covering the instant has a price
   for the channel, in the contract's currency: use it. Zero and negative are
   prices.
2. Otherwise the active revision's rate (register, fixed or schedule mode), or
   the plan's `fallbackUnitRate` where the policy says `fallback`.
3. Otherwise `unavailable`. An unknown price is never zero.

With Dynamic Tariffs off, the feed is ignored. A plan with
`pricingMode = dynamic` has no rate of its own: the switch decides whether the
feed is used, and without it only the fallback rate prices the channel.
Without a contract only the feed can price.

### Dynamic prices and contract surcharges

A feed price is the final gross variable price: supplier markup, energy tax and
VAT included; export is the net compensation; gas is per m3. The contract adds
**nothing** to it (no unit charges, VAT or export fee), so nothing is taxed or
charged twice. Recurring fixed costs apply regardless of the source. The feed
states no price basis, so this is the documented contract of the feed. A
currency other than the contract's is refused and flagged `dynamicRejected`.

### Contract rates and surcharges

- Price = normalised rate + per-unit charges of the channel, VAT per
  `taxTreatment`. MWh is converted to kWh; gas is converted to a price per
  measured m3 (energy per corrected m3, volume correction).
- Charge amounts are signed as on the bill: positive raises what the customer
  pays. On export the price is a credit, so a positive charge lowers it:
  0.07215 - 0.07015 = 0.00200. Give either the net rate or rate plus
  `exportFee` charge, not both.
- A `variableSupply`, `network` or `tax` unit charge is skipped when the rate's
  `includedComponents` declares `markup`, `network` or `energyTax`.
- `fallbackUnitRate` is already gross.
- Levy, tier, settlement and demand sections are still not priced.
- Recurring charges with `taxTreatment = add` now include VAT.

### Fixed costs

Local calendar periods; `calendarDays` gives each day an equal share (23 and 25
hour days included). 75.00 for 7 days and 44.08 for 24 days of January is
51.06. A charge runs while the revision in effect lists it. An explicit zero
charge is `configured`; no charge is not.

### Bounds

A revision with dual import and export rates and gas needs 3 plans, 4 register
maps and 5 rates. The limits are now 24 plans, 40 rates, 32 register maps and
128 sections, so eight such revisions fit (still within the 16 KiB file). The
model is larger and must stay in PSRAM, never on a stack.

## 2. Pricing engine (step 2)

- Replace `PriceSource`/`loadPriceSource()` and the settings prices in
  `priceSlice()` by the resolver. Do not allocate in the slice walk.
- `priceGap()` cuts each slice at the earliest of: local hour,
  `loggerContractNextPriceBoundary()`, the end of the covering dynamic
  interval, or the start of the next one inside a hole. Allocation inside a gap
  stays proportional to elapsed time and marked estimated; gas keeps its own
  clock.
- Copy the covering `loggerTariffInterval` into `loggerContractDynamicPrice`
  (`price[channel]`, `hasPrice[channel]`, the schedule currency).
- A slice without a price keeps its quantities, adds no money and marks the
  period unpriced. Use a new `flags` bit in `pricing.aux` (also for
  "estimated" and "dynamic used"); the record size does not change.
- Fixed costs: persist the applied amount in the existing `nc` field. Accrue
  from a persisted watermark to now, independent of telegrams, so downtime and
  zero use still accrue. Never recompute an already accrued stretch with a newer
  contract. Accumulate in `double` and round on write: adding per-minute amounts
  to a `float` drifts. This replaces `networkCostsForRing()` and
  `chargeAccrualFor()`.
- Expose price, source, revision id and flags to API, display, MQTT and telnet.
- A backdated or edited revision only affects what is priced afterwards.

**Ring record layouts do not change** (`ti`, `te`, `tg`, `nc` hold the
amounts), so no ring migration and no rebuild.

### As built (step 2, done)

- `pricing.aux` keeps version and layout; new flags 16 (unpriced) and 32
  (dynamic used). `chargeAccrualEuro` is written as 0.
- `fixed.state` holds the open periods' accrued amount (double) and watermark,
  saved at period closes. A row's `nc` is written from it, so rewriting it
  cannot count twice. After a reboot, at most one hour is accrued again with the
  contract then installed.
- The contract takes over `nc` once it configures a recurring charge in the
  current month. An open row holding the prorated network amount keeps its
  elapsed share.
- Past 64 hours or 512 slices in one gap, only contract boundaries still split
  and the dynamic feed is ignored (estimated).

## 3. Migration (step 3, done)

`logger_contract_migrate.c`, run by the pricing task at the first contract
load with a usable clock, until the NVS key `priceMigr` is set.

- The live settings become `R1` (no `effectiveFrom`): all five rates, zeros
  included, and `[Charge.Network]` (zero included, `calendarDays`). Every
  pending schedule instant adds a revision; at most six, within the limit of
  eight. Due schedules apply through their date.
- An existing contract that bills the same (now and at later starts, no other
  future revision) is kept. Otherwise it is copied to
  `energyContract.imported.ini` (never overwritten) before the migrated
  document is installed and read back.
- The retired values are copied to `premigration-settings.ini` (prices only).
  The NVS blob keeps them unchanged for a firmware rollback; nothing else
  reads them.
- The marker is set last, after `fixed.state` is re-derived from the migrated
  charge. An interrupted run repeats without loss. A failed run prices with
  the migrated model from RAM, logs an event and is retried at the next boot.
- All legacy values zero: nothing migrates (no unknown price becomes zero). A
  contract saved through the web also sets the marker.
- Review: `GET /api/v3/contract` reports `migration.state` `none`, `review`
  (with `live` and `offered` terms: import T1/T2, export T1/T2, gas, fixed per
  month) or `failed`. `POST /api/v3/contract/migration?action=accept|dismiss&
  generation=N` ends it; the file is kept as `energyContract.original.ini`.
  Accepting affects only what is measured afterwards.
- A period for which the contract lists no recurring charge keeps the `nc` of
  its row; it is not written as zero.

## 4. Costs, API and revision editor (step 4, done)

- `allin` = stored `ti - te + tg + nc`; the UI calls `nc` Fixed costs and
  marks unpriced and dynamic periods. Total may differ from the sum of the
  rounded columns by one or two cents. A month without any amount is left
  out of the average, which is then marked incomplete.
- Editor: the SPA edits the INI (`app.js`, "contract document model").
  Shared plans, registers, rates and charges are copied before a change;
  unknown entries are kept (comments are not: the device rewrites the file).
- VAT: the engine adds it to a rate only for `priceBasis = retail` with
  `taxTreatment = add`, to a charge for `taxTreatment = add`. The editor
  writes exactly those, or `finalGross`/`gross`.
- `POST /api/v3/contract` refuses a document that drops a revision; an
  import confirms that with `?replace=1`.
- `POST /api/v3/contract/delete?revision=&generation=`
  (`logger_contract_edit.c`): effective end at least one calendar year ago,
  clock synchronised; or a scheduled revision (start after now), which goes
  without a tombstone.
- `loggerContractSaveOperator()` applies the same rule to every revision a
  replacement drops (web save/import, migration accept, telnet `contract
  load`), against the model in force and the stored file, and refuses to move a
  started revision into the future. The one-time migration itself is exempt: it
  copies the previous document aside first.
- Coverage tombstone: `[Revision.<id>]` with `effectiveFrom` and
  `removed = true`. Adjacent tombstones merge; a deleted first revision is
  removed. A tombstone uses one of the eight revision slots.
- Help: the documents are built into the firmware and served from flash only.
  The store task removes the copies earlier firmware left on the volume.

## 5. Gas rows, imports and documentation (step 5)

- Gas amounts are booked at the capture time, the snapshot's counter at the
  reception time. `settleGasCounters()` writes the counter at each period end
  that lies between two readings into that period's row. Rows written by
  earlier firmware are not repaired.
- Imported rows without amounts are flagged estimated, or unpriced, in
  `pricing.aux`. A graph row with use, no amount and no record at all is shown
  as unpriced.
- Examples: `examples/energyContract.single.ini` and `.multi.ini`.

To test on the ESP32-S3: migration, reboot/OTA, MQTT/HTTP feed, editor, heap
and stack high-water marks, P1 reception.

## 6. A tariff always applies (issue #189)

### Saving

`loggerContractRevisionLacks()` names the gaps of a revision: import and export
T1/T2 and gas. A `dynamic` plan needs `missingPricePolicy = fallback` with
`fallbackUnitRate` (the editor's contract rate), a `schedule` plan needs that
or rules for the whole week. `loggerContractPriceProblem()` refuses, on every
operator path and in `validateOnly`:

- a revision that gains a gap, or a new revision with one;
- an incomplete document that neither has fewer gaps than the one in force nor
  only removes revisions (so several old gaps can be repaired one at a time);
- a document that leaves today without a revision.

The parser is unchanged: installed documents load.

### Pricing across a restart

`baseline.state` holds, per ring and channel, the counter, its measurement
time and the meter identity (equipment identifier, test data apart) up to
which that ring has been priced. It is written just before the ring
synchronises (also before an editor Save, import, upload or removal commits
it), and only then, so it matches the rows on storage.

- At the first timed reading each ring prices from its own baseline, with the
  stored feed or the contract of that time, marked estimated. Rows of missed
  periods are created and every closed period gets its counters split by time.
- The new baseline is stored before any amount is added. A power cut in the
  middle loses that gap; it never prices it twice.
- Not priced: no baseline (earlier firmware), another meter or data source, a
  falling or implausible counter (the per-minute caps over the whole gap).
- A ring holds 73 hours, 47 days or 37 months: an older share of a longer gap
  is left out of that ring only.
- Not covered: the ring store commits by itself when eight records are staged.
  A gap that long inside one run followed by a power cut before the
  synchronisation that follows in the same store pass could price a part twice.
