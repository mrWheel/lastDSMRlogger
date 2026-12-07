fileVersion: [1] - 07-12-2026 - 20:10

# Implement accurate energy costs in lastDSMRlogger

## Scope and inspected baseline

Implement without overwriting existing changes. This document is the implementation specification.

Each record stores three monetary totals in the contract currency: one for Import, one for Export, and one for Gas. The totals cover the hour in `hours.rfs`, the day in `days.rfs`, or the month in `months.rfs`. Keep the four electricity meter registers and the gas register individually. Retain the existing network-cost column and preserve historical records. The three amount fields describe variable energy costs and credits. Calculate an all-in total separately using fixed charges and applicable invoice adjustments.

## Current implementation

| Location | Current behavior |
|---|---|
| `components/logger_settings/include/logger_settings.h`, `logger_settings.c` | `loggerSettingsConfig` has manual T1/T2 import and export prices, a manual gas price, `dynamicTariffsEnabled` and `networkCostsPerMonthEuro`. The latter is a combined monthly amount. INI names include `tariff1Delivered`, `tariff2Delivered`, `tariff1Received`, `tariff2Received`, `tariffGasDelivered` and `networkCostsPerMonth`. |
| `components/logger_tariffs/logger_tariffs.c`, `include/logger_tariffs.h` | Dynamic schema v1 already includes timestamped import/export/gas prices and individual availability flags. `loggerTariffsMeterAmountCalculator()` maintains a separate accumulator and previous readings for each ring. It sums T1 and T2 deltas, applies the latest active tariff indicator to the whole fixed-price delta, and looks up dynamic prices at `time(NULL)`. Missing dynamic values use manual prices. Opening a period resets its baseline to the current reading. Restart restores stored amounts for the open key but skips consumption since its last snapshot. |
| `components/logger_store/logger_store.c`, `include/logger_store.h` | `storeSnapshot()` reads the latest counters every 60 s and independently upserts the current hour, day and month. `storeTask()` commits via `syncRings()` on the configured schedule. Hours, days and months have capacities 49, 32 and 25. Payload `loggerMeterRecord` has five float counters, three float EUR amounts and `networkCostsEuro`. `networkCostsForRing()` uses month/30/24, month/30 and the full month. |
| `components/logger_store/logger_store.c` import/editor paths | `completeImportPair()` can synthesize missing amounts from counter differences using manual T1 prices, including for dual-tariff/dynamic data. CSV carries `ti`, `te`, `tg` and `nc`. The ring editor uses a journal and supports explicit amount edits. |
| `main/app_main.c`, `components/logger_board/logger_board.c` | Main registers the calculator and looks up current TFT rates. An amount inferred from instantaneous watts times €/kWh projects the cost of one hour at that power. Measured hourly costs come from the accumulators. |
| `components/logger_web/logger_web.c`, `web/app.js`, `web/index.html` | Settings read/write paths already expose manual and dynamic tariff configuration. History and the editor read stored amounts and network cost. The tariff graph's time-weighted averages describe prices over time, separate from consumption-weighted cost. |

Independent ring accumulators can drop the delta crossing each rollover and produce different totals for the same coverage. Local YYMMDDHH keys also need an explicit policy for the repeated autumn hour.

## Contract configuration and tariff resolution

The `energyContract.ini` format and activation transaction defined below are authoritative for new contracts. Keep legacy tariff settings available for devices without a contract file.

1. In `logger_settings`, retain the existing fields and their effective semantics for installed configurations. Load a versioned billing configuration from `energyContract.ini` on LittleFS, with scheduled entries for fixed prices, price basis, tax/VAT, gas correction, fixed charges and export rules. Keep old INI keys readable and writable, migrate legacy NVS/config formats and make the settings API accept omitted new fields during an update. Use the existing manual rates unchanged in legacy pricing mode. Require explicit selection before applying additional tax or VAT to an existing rate.
2. Price basis must state whether a value is a market price, an ex-tax retail price, or an all-in retail price. Normalize import and gas to gross payable unit rates once. Add energy tax and supplier markup only when absent and apply VAT only to the appropriate base. Give export its own credit/cost and tax treatment per contract. Preserve valid zero and negative prices. Persist effective-from times and keep superseded inputs only until outstanding calculations and any applicable settlement adjustments have been resolved. Finalized ring amounts already contain the result of pricing.
3. In `logger_tariffs`, keep existing API/MQTT v1 input backwards compatible. Add explicit metadata or contract settings for settlement resolution, price basis, gas-day boundary, timezone and missing-price policy. Use half-open UTC intervals. Resolve one import and one export price per electricity settlement interval. Resolve one gas price per contractual gas day, for example 06:00 local time to 06:00 the following day. A feed's resolution can differ from the supplier's settlement resolution. Require supplier-defined mapping when they differ.
4. Store dated fixed electricity and gas supplier fees, electricity and gas grid fees, electricity-tax reduction and optional export fees. Treat the existing combined network input as the default until separately configured. Normalize each monetary line to its proper invoice basis. Legacy dynamic fallback may remain available as an explicit policy, but label affected costs estimated. Missing tariff, missing meter coverage and a valid zero cost must remain distinguishable.

## Single calculation path and ring writes

1. In `logger_receiver`, expose a coherent accepted reading with a stable identity, timestamp, all four electricity counters and the gas reading's own source timestamp. Verify where the parser supplies these timestamps before introducing new fields. Deduplicate gas updates. Keep meter resets/replacements as explicit baseline changes, preserve existing validation and avoid charging implausible jumps. Keep calculations at higher precision than the float ring payload, preferably integer Wh/litres with checked fixed-point monetary arithmetic or double precision internally. Round monetary amounts for display only.
2. Replace the three independent delta calculations in `loggerTariffsMeterAmountCalculator()` with one collector and pricing path. Feed it accepted timestamped readings often enough to bracket settlement boundaries. Keep the one-minute ring snapshot cadence independent of sample collection. Use one previous reading per channel and retain it across period transitions. Calculate each validated channel delta once.
3. Fixed mode per priced slice: `Import = dT1Import × rateT1Import + dT2Import × rateT2Import`; `Export = dT1Export × rateT1Export + dT2Export × rateT2Export`; `Gas = correctedDeltaM3 × gasRate`. The active tariff indicator is for displaying the live rate. A single-register meter may need an explicit mapping to a single configured rate.
4. Dynamic mode per priced slice: `Import = (dT1Import + dT2Import) × intervalImportRate`; `Export = (dT1Export + dT2Export) × intervalExportRate`; `Gas = correctedDeltaM3 × gasDayRate`. Resolve by measurement time. Split deltas at affected price, configuration and reporting boundaries. If boundary readings are missing, use a documented proportional elapsed-time allocation and record the affected amounts as estimated, or leave them pending according to configuration. Never claim exact intra-interval consumption from endpoint totals. Use actual gas report timestamps rather than reception time, and avoid reapplying a supplier correction to readings already corrected.
5. In `logger_store`, maintain a single stream of priced slices. Add each slice to the relevant hour, day and month accumulator. Fan out each update before retention can discard it. Months must remain correct when contributing hours and days have already been overwritten. Split at local midnight and month boundaries using actual UTC elapsed durations. When a delta crosses a boundary, update both buckets, including the preceding bucket if still retained. Use `ringFileEdit()` for older retained entries where upsert rejects a non-newer add. Preserve each row's meter-counter convention. Check historical API/tests before changing boundary-counter semantics. Do not generate synthetic readings from an absent telegram.
6. Keep the current `loggerMeterRecord` layout and `.rfs` schemas unchanged. Set `tariffAmountImportEuro`, `tariffAmountExportEuro` and `tariffAmountGasEuro` to **period totals**. Do not write unit prices into these fields. Positive Export is a credit, while a negative Export amount is a charge. Keep `networkCostsEuro` as the accrued grid cost for the period. Prorate monthly fees by actual time within the month, daily fees within the day and yearly credits within the year, handling leap years and 23/25-hour days. Document that a current partial bucket contains costs accrued so far.
7. Keep billing coverage/quality, interval watermarks, first/last measurements, open-period totals and, where needed, fixed-charge breakdown in versioned auxiliary storage keyed by period and UTC boundaries. Retain or export the supporting detail required for invoice reconciliation independently of the short existing ring retention. For the autumn repeated hour, preserve both UTC-hour totals in auxiliary data and combine them into the one existing local-hour RFS bucket. Expose that bucket's two-hour coverage in the API. Separate RFS rows would require a separately designed key migration and coordinated updates to the editor, CSV and API.
8. Keep ring mutations under the existing store locking/ownership model. Use a recoverable checkpoint or bounded journal containing the input watermark and absolute target rows. Replay idempotently after partially successful upsert/sync or reboot. Commit the watermark only after required writes succeed. Handle retained-window limits explicitly when a delayed sample affects an expired hour. Do not zero, recreate or truncate existing rings to resolve a cost error. Remove random billing figures from normal mode and keep fixtures isolated to explicit demo mode. Measure write frequency and task memory on target.

## Expose totals, keep historical data usable

- In `logger_web.c` and SPA settings, expose validated contract inputs, currency, price basis and fallback policy through the existing System → Settings page. Keep historical JSON/CSV column names usable. Add optional quality and coverage metadata through a backwards-compatible extension. Show Import, Export and Gas as one amount each per period. Derive **effective import rate** as Import divided by gross import kWh for matching coverage. For the **all-in electricity rate**, divide the all-in electricity amount by gross import kWh. At zero import return null for both rates. If gas has positive usage, show effective gas price in €/m³.
- Use `total = Import − Export + Gas + grid + fixed supplier fees − electricity tax reduction + export charges + applicable adjustments`. Add a grid or tax item exactly once. Aggregate the unrounded period amounts before formatting. Keep time-weighted tariff graphs as price graphs.
- In `main/app_main.c` and `logger_board`, resolve current rates through the shared pricing path. Label power-based estimates separately from actual measured period costs.
- In `completeImportPair()`, preserve existing supplied amounts. Derive missing fixed-price amounts only from individual register deltas and known historical rates. Dynamic reconstruction requires interval readings and historical tariffs. Mark unavailable amounts as unknown, and keep CSV empty/zero distinct through the metadata/import adapter. Keep Populates, CSV backups and ring editor journal compatible. When editing counters, invalidate affected cost derivations unless the correct historical inputs exist or the user explicitly supplies corrected amounts. Do not infer dynamic values from the current manual rates.
- Treat saldering, threshold-based export charges, invoice discounts and advances as separate invoice adjustments. Keep gross import and export historically available. For applicable Dutch periods through 2026 use the contract's saldering method at settlement. Starting 2027, settle import/export separately. A year crossing that date needs separate coverage. Display the distinction between estimated running costs and reconciled invoice totals.

## Acceptance checks

- Fixed T1/T2 in the same interval and a change of active indicator. Example: 0.40 kWh at EUR 0.26 plus 0.60 kWh at EUR 0.30 gives Import EUR 0.284.
- Dynamic quarter-hour usage 0.10/0.20/0.50/0.20 kWh at EUR 0.20/0.24/0.40/0.26 gives Import EUR 0.320. Exercise hourly settlement with a quarter-hour source, negative prices, missing values, tariff gaps and settings changes.
- Verify export credit and negative export, zero consumption, gas correction and gas samples spanning a gas-day boundary. Test estimated versus measured coverage.
- Exercise hour/day/month rollover, both daylight-saving transitions, February including a leap year, and a tariff change at a boundary. Verify sums between granularities for equal coverage and after hour-ring retention expires.
- Simulate reset before and after each ring write/sync, repeated boot, duplicate telegrams, meter replacement and unavailable storage. Check that committed costs are counted once and previous readings remain coherent.
- Verify upgrade with existing rings/settings, retained CSV import/export and editor flows, compatibility of API/MQTT v1, and ESP32-S3 build and live storage diagnostics. Confirm no RFS layout change and no loss of history.

## International contract model and settings tooltips

Use the following as the field and UI contract. These labels and tooltips are copy-ready English. Scope includes existing and proposed **billing and tariff fields**. Country-specific presets provide values and defaults. They must use the same pricing engine. Support fixed single-rate, dual-rate and multi-rate plans, scheduled time-of-use, dynamic indexed, periodically variable, and hybrid plans independently for electricity import, electricity export and gas. Use explicit rules and external invoice lines for supplier-specific calculations the logger cannot reproduce. Never present an estimate as a reconciled bill.

### Existing fields and compatible behavior

| Existing key | Field label | Tooltip |
|---|---|---|
| `dynamicTariffsEnabled` | Dynamic tariffs | Use interval prices for channels configured in legacy mode. When disabled, the logger uses the manual unit rates. |
| `tariff1ImportPricePerKwh` / `tariff1Delivered` | Import rate T1 | Multiply imported energy registered on T1 by this amount per kWh. Check the meter mapping to see which contract rate T1 represents. |
| `tariff2ImportPricePerKwh` / `tariff2Delivered` | Import rate T2 | Multiply imported energy registered on T2 by this amount per kWh. Check the meter mapping to see which contract rate T2 represents. |
| `tariff1ExportPricePerKwh` / `tariff1Received` | Export rate T1 | Multiply exported energy registered on T1 by this credit per kWh. A negative rate creates a charge. |
| `tariff2ExportPricePerKwh` / `tariff2Received` | Export rate T2 | Multiply exported energy registered on T2 by this credit per kWh. A negative rate creates a charge. |
| `tariffGasPricePerM3` / `tariffGasDelivered` | Gas rate per cubic metre | Multiply billable gas volume by this amount per cubic metre when using the legacy manual gas rate. |
| `networkCostsPerMonthEuro` / `networkCostsPerMonth` | Combined monthly network charges | Allocate this monthly amount across the billing period. Use it as the legacy combined amount until separate network charges are configured. |
| `import_surcharge_kwh` | Electricity import surcharge | Add this VAT-inclusive amount per kWh to the dynamically fetched import base price. |
| `energy_tax_kwh` | Electricity energy tax | Add this VAT-inclusive energy tax per imported kWh in the dynamic price fetcher. A price already containing this tax requires a zero addition here. |
| `export_surcharge_kwh` | Electricity export adjustment | Add this signed VAT-inclusive amount per kWh to the dynamically fetched export base price. Zero keeps that base price. The existing fetcher requires a numeric value. |
| `gas_surcharge_m3` | Gas surcharge | Add this VAT-inclusive amount per cubic metre to the dynamically fetched gas base price. Include only charges missing from the source price. |
| `energy_tax_m3` | Gas energy tax | Add this VAT-inclusive energy tax per cubic metre in the dynamic price fetcher. A price already containing this tax requires a zero addition here. |
| `schemaVersion` | Price feed version | Identifies the format used to read the schedule and its price metadata. |
| `currency` | Price feed currency | Identifies the currency of all amounts in this feed. A currency mismatch requires explicit conversion or rejection. |
| `start` | Price starts at | Apply this price from this UTC timestamp, including the exact start instant. |
| `end` | Price ends at | Stop applying this price at this UTC timestamp. The next interval can begin at the same instant. |
| `importPricePerKwh` | Interval import price | Multiply imported kWh in this settlement interval by this price after normalizing any missing charges. |
| `exportPricePerKwh` | Interval export price | Multiply exported kWh in this settlement interval by this signed credit rate. An absent price is unknown. A zero price is valid. |
| `gasPricePerM3` | Interval gas price | Multiply billable cubic metres attributed to the applicable gas settlement period by this price. An absent price is unknown. |
| `energyDeliveredTariff1Kwh`, `energyDeliveredTariff2Kwh` | Import T1 meter reading / Import T2 meter reading | Subtract the previous reading of this same register to obtain imported kWh for its configured rate. |
| `energyReturnedTariff1Kwh`, `energyReturnedTariff2Kwh` | Export T1 meter reading / Export T2 meter reading | Subtract the previous reading of this same register to obtain exported kWh for its configured rate. |
| `gasDeliveredM3` | Gas meter reading | Subtract the previous gas reading to obtain measured volume. Apply any required correction to that difference. |
| P1 `0-0:96.14.0` | Active meter tariff | Identifies the meter's current tariff for the live display. Historical pricing follows the measured change in each register or the configured settlement interval. |
| `tariffAmountImportEuro` / CSV `ti` | Import amount | Total variable electricity import charges for this period, including the applicable per-unit components. |
| `tariffAmountExportEuro` / CSV `te` | Export amount | Total variable export credit for this period. A negative amount represents a charge. |
| `tariffAmountGasEuro` / CSV `tg` | Gas amount | Total variable gas charges for this period, including the applicable per-unit components. |
| `networkCostsEuro` / CSV `nc` | Network amount | Network charges allocated to this period. Included in the all-in total as a separate line. |

For grouped register labels use the same tooltip on each individual field. In the new editor convert the legacy global switch into per-channel modes only after explicit activation of the new contract configuration. Decode legacy schedules as previously priced records. Keep API v1 and tariffs.dat v2 unchanged, including the one final rate per direction per interval. Route new metadata through a versioned settings or tariff API. Keep passwords and API credentials out of billing exports.

### New contract, time and meter inputs

| Key | Field label | Tooltip |
|---|---|---|
| `contractName` | Contract name | Identifies the contract in reports and historical billing records. |
| `jurisdiction` | Billing country or region | Selects suggested rules and units. Saved contract rules control the calculation. |
| `contractCurrency` | Contract currency | All configured and calculated amounts use this ISO currency. Currency changes require a separate billing history or an explicit migration. |
| `currencyDecimals` | Currency decimal places | Sets the displayed monetary precision. Calculations retain more precision until the configured rounding step. |
| `billingTimeZone` | Billing time zone | Determines local tariff schedules, calendar boundaries and gas-day start times. Meter and feed timestamps remain unambiguous in UTC. |
| `validFrom` | Effective from | Apply this configuration from the specified instant. Split any calculation interval that crosses this instant. |
| `validUntil` | Effective until | Stop applying this configuration at this exclusive instant. Leave blank for an open-ended rule. |
| `invoicePeriod` | Invoice period | Defines the cycle over which invoice adjustments and cycle-based charges are evaluated. |
| `invoiceAnchor` | Invoice cycle anchor | Sets the calendar date and time from which invoice cycles are counted. |
| `roundingStage` | Rounding stage | Select whether amounts are rounded per line or at invoice total, according to the supplier's method. |
| `roundingMode` | Rounding method | Determines how values exactly between two minor currency units are rounded. |
| `channel` | Billing channel | Select which quantity or credit the rule applies to: electricity import, electricity export or gas. |
| `pricingMode` | Pricing method | Choose a fixed rate, a register-based or scheduled rate, an indexed rate, a periodically published rate or a hybrid rate. |
| `registerId` | Meter register | Selects the source counter whose increase is priced by this rule. Each register delta is assigned once. |
| `rateId` | Tariff rate | Identifies the price entry used by a register mapping or time-of-use rule. |
| `weekdays` | Applicable weekdays | Use this scheduled price on the selected local weekdays. |
| `localStartTime` | Tariff start time | Start this scheduled rate at this local time, inclusive. |
| `localEndTime` | Tariff end time | Stop this scheduled rate at this local time, exclusive. An overnight rule spans midnight. |
| `holidayCalendar` | Holiday calendar | Supplies local dates for holiday-rate rules. Use the contract's calendar. |
| `holidayMode` | Holiday applicability | Specifies whether the rule applies on holidays, on other days, or on both. |
| `rulePriority` | Schedule priority | Chooses which rule wins when applicable schedules overlap. Equal-priority overlaps are configuration errors. |
| `settlementIntervalMinutes` | Electricity settlement interval | Sets the duration used to match electricity consumption and prices, such as 15, 30 or 60 minutes. |
| `intervalAnchor` | Interval alignment | Sets the time reference from which settlement intervals begin. |
| `sourceIntervalMapping` | Feed-to-settlement mapping | Defines the supplier's method for converting source prices to the settlement interval. A required mapping must be configured when intervals differ. |
| `gasDayStartLocal` | Gas day start | Starts a new gas price period at this local time. That price applies until the next gas day starts. |
| `gasBillingUnit` | Gas billing unit | Selects the quantity used on the bill, such as m³, kWh or therm. Configured rates are per selected unit. |
| `gasVolumeCorrectionFactor` | Gas volume correction factor | Multiply measured gas volume by this factor where required. Use 1 for an already corrected volume. |
| `gasEnergyPerCorrectedM3` | Gas energy per corrected cubic metre | Converts corrected cubic metres to the selected billing energy unit. Use a dated supplier factor when it changes. |
| `missingPricePolicy` | Missing price handling | Keep the amount pending or use the configured fallback and mark the resulting amount as estimated. |
| `fallbackUnitRate` | Fallback unit rate | Price missing intervals using this rate only when the fallback policy is enabled. |
| `missingMeasurementPolicy` | Missing measurement handling | Keep affected amounts pending or allocate a measured delta across its elapsed interval as an estimate. |

### New price components, fixed charges and settlement rules

Use repeatable dated entries. A charge can be a unit charge, recurring amount, threshold tier, period adjustment, or measured demand charge. Give each line an explicit quantity basis, sign, currency and tax treatment. Export revenue is positive in the Export amount; negative export revenue increases the total. Export fees kept as separate billing adjustments must be excluded from a net export rate to prevent double charging.

| Key | Field label | Tooltip |
|---|---|---|
| `unitRate` | Unit rate | Multiply the selected billable quantity by this rate. Select the corresponding unit and price basis. |
| `rateUnit` | Rate unit | Defines the quantity in the rate denominator, such as kWh, MWh, m³, therm or billable kW. The engine converts supported units before multiplication. |
| `priceSource` | Price source | Selects the feed or manually supplied series used by indexed and periodically changing prices. |
| `priceBasis` | Price basis | States whether the rate is a wholesale base, a retail subtotal or a final gross rate. Included components are added only once. |
| `includedComponents` | Included price components | Select charges already included in the unit rate, such as supplier markup, network fees or energy tax. |
| `indexMultiplier` | Market index multiplier | Multiply the market price by this factor before adding any charges excluded from the base. |
| `indexOffset` | Market index offset | Add this signed amount per billing unit to the result of the market index multiplier. |
| `rateFloor` | Minimum unit rate | Clamp the price to this lower bound at the configured calculation stage. Leave blank for no lower bound. |
| `rateCap` | Maximum unit rate | Clamp the price to this upper bound at the configured calculation stage. Leave blank for no upper bound. |
| `capStage` | Price limit stage | Select whether the floor and cap apply to the index, the retail subtotal or the final gross rate. |
| `defaultVatPercent` | Default VAT or sales tax | Use this percentage on taxable lines without an explicit override. Enter 0 for zero percent. |
| `vatPercentOverride` | VAT or sales tax override | Replace the default percentage for this line or channel. Leave blank to inherit it. Enter 0 to apply zero percent. |
| `taxTreatment` | Tax treatment | Select whether to add tax, accept a gross amount, treat a line as zero-rated, or exclude it from the taxable base. |
| `includedVatPercent` | VAT already included | Identifies the percentage already included in a gross source amount. It is used to recover the net base only when an explicit conversion is required. |
| `chargeName` | Charge description | Names this line on the bill, for example supplier markup, energy tax, grid fee or tax credit. |
| `chargeCategory` | Charge category | Assigns the line to variable supply, network, tax, export fee, credit or invoice adjustment. |
| `chargeBasis` | Charge basis | Selects the quantity or elapsed period to which this charge applies. |
| `chargeAmount` | Charge amount | Enter an amount per selected unit or period. Positive charges increase the payable total and negative charges reduce it. |
| `chargePeriod` | Charge period | Select the day, month, year or invoice cycle used for a recurring charge. |
| `prorationMethod` | Proration method | Select the contract's allocation by elapsed time, calendar days or complete billing periods. |
| `taxableComponents` | Taxable components | Select the price components to which this percentage levy applies. The engine uses their subtotal as the tax base. |
| `levyPercent` | Percentage levy | Multiply the selected taxable subtotal by this percentage to calculate the additional levy. |
| `tierStart` | Tier lower threshold | Start using this tier at the specified cumulative quantity, inclusive. |
| `tierEnd` | Tier upper threshold | Stop using this tier before the specified cumulative quantity. Leave blank for an open upper end. |
| `tierRate` | Tier charge or rate | Apply this amount to the units in this tier or to the whole billing period, depending on the tier method. |
| `tierMethod` | Tier calculation method | Apply marginal prices to quantities within each tier, or select one charge based on the total quantity for the period. |
| `tierPeriod` | Tier measurement period | Defines when the cumulative quantity resets, such as the month, tax year or invoice cycle. |
| `nettingMode` | Import and export settlement | Determines whether gross import and export are priced separately, offset as energy, or netted as monetary credits. |
| `nettingPeriod` | Netting period | Determines the period across which the selected offset rule is applied. |
| `nettingOrder` | Netting allocation order | Select how exported energy is matched to imported units when multiple rates or registers are involved. |
| `nettingRateMethod` | Netting valuation method | Select the contract's rate for valuing offset units, such as matching register prices or the weighted import rate. |
| `surplusExportRate` | Surplus export rate | Sets the credit per unit for export remaining after the contract's energy offset is applied. |
| `exportFeeRule` | Export fee calculation | Select a per-unit fee, recurring fee, threshold-based fee or no fee. The fee uses the configured export basis. |
| `exportFeeBasis` | Export fee quantity | Select gross export or surplus export after netting as the quantity used for this fee. |
| `demandWindowMinutes` | Demand measurement window | Defines the averaging window used to measure billable peak kW. Meter coverage must support the window. |
| `demandSelection` | Peak demand calculation | Sets the supplier's method for selecting demand, such as the highest eligible interval or a minimum contracted demand. |
| `minimumDemandKw` | Minimum billable demand | Sets the lower bound on demand charged under the contract. |
| `settlementAdjustmentAmount` | Invoice adjustment amount | Add this signed amount to the stated invoice period. Use it for verified supplier adjustments or discounts. |
| `advancePaymentAmount` | Advance payments | Subtract payments already made from the amount due. Advance payments leave energy costs and unit rates unchanged. |

For incompatible currency or unit changes, close the previous contract and keep both histories identifiable. Existing RFS money fields have no currency tag. Attach a per-period currency in auxiliary metadata and never add amounts across currencies; for mixed-currency buckets return separate currency totals via the new API and mark the legacy amount as unavailable via compatible metadata, or start a separate history before activating the currency change.

### Implementation and verification requirements for these fields

- Add tooltips next to their fields in the SPA via one shared label/tooltip definition. Make each tooltip available by keyboard focus and touch, with units in the label or adjacent hint. Use explicit names and the empty-versus-zero semantics above. Existing INI-only fields use the same descriptions as comments in the example file.
- Validate schedules and tiers for gaps or overlaps, reject unsupported units and rule combinations, preserve negative prices, and keep source-rate validation independent of actual measurement coverage. Preserve historical effective configurations, which can differ between import, export and gas on the same day.
- Maintain auxiliary billing accumulators for invoice cycles and demand windows. RFS keeps one variable amount each for import, export and gas. Persist accrued fees, deferred adjustments, coverage and currency alongside them, and derive all-in totals without repurposing the existing amounts.
- Test fixed single-rate, Dutch dual-register, scheduled three-rate with holiday overrides, indexed half-hour electricity, different electricity and gas VAT, genuinely zero-rated export, one gas energy-unit conversion, a fixed-plus-indexed hybrid, marginal tax tiers, whole-period export fee bands, and a supported peak-demand contract. Test unresolved rules, tax already included by the supplier, and stale or missing feeds.

## energyContract.ini and Settings integration

### Storage and INI grammar

Store `energyContract.ini` in the root of the logger's existing LittleFS volume. This file is the authoritative source for contract rules. Keep NVS for existing device settings and legacy pricing compatibility. Keep `tariffs.dat` for the dynamic price schedule and preserve the current RFS files and their payload layout. Auxiliary recovery state may use a separate compact, checksummed file on the same volume.

Use Windows-style INI syntax: `[Section]`, `Key=Value`, and whole-line comments beginning with `;`. Write UTF-8 with CRLF and accept CRLF or LF, with or without a UTF-8 BOM. Trim surrounding whitespace, accept ASCII case-insensitive section and key names and preserve value case. Use ASCII stable IDs in named sections, dot decimal separators, ISO currency codes and explicit units. Missing optional properties use documented defaults. An empty value is only legal where the schema defines its meaning, such as inheriting the default tax rate. Reject duplicate keys or sections, unsupported versions, malformed values and ambiguous references with section, property and line number. Keep unknown entries when editing a supported version, but flag inactive extensions. Reject unknown calculation rules requested by an enabled plan.

Use named sections for collections. Reuse the English settings field keys and tooltip catalog above. Section names identify objects; an object ID stays stable after edits. Use bounded parsing and explicit limits that are enforced and shown by both firmware and SPA. Size buffers from those limits; never allocate from an unchecked uploaded length.

| Section pattern | Purpose |
|---|---|
| `[Contract]` | Schema version, contract identity, currency, billing timezone and default tax basis. |
| `[Revision.<id>]` | Complete pricing configuration references with one activation instant. Each revision references one plan per configured channel and zero or more billing rules. |
| `[Plan.<id>]` | Channel, pricing mode, unit, source and rate references, intervals and fallback behavior. |
| `[Rate.<id>]` | Unit price or pricing expression parameters and tax treatment. |
| `[Register.<id>]`, `[Schedule.<id>]` | Meter-register mapping or scheduled time-of-use rules, including holidays when needed. |
| `[Charge.<id>]`, `[Tier.<id>]` | Dated recurring charges, per-unit adjustments, tiers, levies and credits. |
| `[Settlement.<id>]`, `[Demand.<id>]` | Optional export fees, netting and measured demand rules. |

Illustrative fixed dual-register contract. The rates below are example gross totals. For this configuration a gross rate is used directly, with no second tax application.

```ini
[Contract]
schemaVersion=1
contractName=Example dual-rate contract
contractCurrency=EUR
billingTimeZone=Europe/Amsterdam
defaultVatPercent=21

[Revision.initial]
effectiveFrom=2026-12-07 14:00
importPlan=electricity
gasPlan=gas
chargeIds=supply-electricity

[Plan.electricity]
channel=import
pricingMode=register
registerIds=import-t1,import-t2

[Register.import-t1]
registerId=1-0:1.8.1
rateId=off-peak

[Register.import-t2]
registerId=1-0:1.8.2
rateId=peak

[Rate.off-peak]
unitRate=0.25941
rateUnit=kWh
priceBasis=finalGross

[Rate.peak]
unitRate=0.29554
rateUnit=kWh
priceBasis=finalGross

[Plan.gas]
channel=gas
pricingMode=fixed
rateId=gas-gross
gasBillingUnit=m3
gasVolumeCorrectionFactor=1

[Rate.gas-gross]
unitRate=1.42024
rateUnit=m3
priceBasis=finalGross

[Charge.supply-electricity]
chargeCategory=fixedSupply
channel=import
chargeBasis=recurring
chargePeriod=day
chargeAmount=0.19713
taxTreatment=gross
```

The example leaves export unconfigured. If exported energy is measured, expose its amount as unknown until an export plan is provided. A zero export rate must be configured explicitly. Apply the same rule to an absent gas plan with observed gas use.

### Effective date, time and activation

- Label the field **Effective from**. Accept a four-digit year with the display format **YYYY-MM-DD HH:mm**, for example `2026-12-08 06:00`. The time is in the contract's billing timezone. Offer a browser-native date/time picker and keyboard entry. Prefer lightweight native controls and existing SPA styles over an extra calendar bundle. Leave validation and activation in the firmware, so the browser does not need to be open. Measure the build size and heap impact on ESP32-S3.
- Offer **Apply now** as a separate action. The device stamps this with its synchronized clock at the transaction boundary. Scheduled entries may be edited or canceled before activation. Reject retrospective activation in the ordinary editor. Show the effective date/time and timezone beside any confirmation.
- Validate local wall time on the device. Reject nonexistent spring-forward times. For an ambiguous autumn time require its explicit UTC offset using **UTC offset at activation**. The Settings UI may offer both valid offsets. Persist the resolved UTC instant alongside the local entry, validate consistency, and process competing events in UTC order. When applying the first contract require a usable clock. At reboot catch up all due activations in order based on the saved pricing watermark.
- Serialize activation with the measurement and ring-store pipeline. Before switching, value available deltas up to the boundary against the old revision. Journal the old revision, boundary, affected measurement watermarks and absolute target rows before staging changes. Persist active and scheduled rule references and recovery state atomically or through the same replayable transaction. Mark a transaction complete only once its required state is durable.
- A reading that spans the change is split at the effective instant. Use actual boundary data where available. Otherwise apply the selected missing-measurement policy, label allocated values as estimates or leave them pending. Keep a compact temporary list of superseded rules while delayed or missing readings, pending writes or settlement calculations still depend on them. Bound retention by legitimate data lateness and reconciliation needs. If data arrives after the retained boundary state has expired, flag the gap instead of silently buying all units at the latest rate.
- Do not recalculate finalized period amounts after a settings edit. Keep the accrued portion of a currently open hour, day and month and add subsequent priced slices. Compute effective unit rates from the accumulated money and matching quantities, with no time-averaging of monetary amounts. Keep long-term historical rate definitions only for an explicitly supported recalculation workflow or when contract reconciliation requires them.

### [System] → [Settings]

Add an **Energy contract** panel on the existing settings page. Load the effective configuration and pending revisions from the file when opening the panel. Allow field editing with the English labels and tooltips in this document, INI import with validation preview, saving back to LittleFS and INI download. Show active and scheduled revisions clearly. Show inputs conditionally by channel and pricing model. Basic setup must fit fixed single, fixed dual and dynamic contracts without entering advanced fields. Include an **Advanced billing** group for tariff schedules, tax tiers, recurring charges, export rules and demand. Preserve valid inactive values when changing mode until the change is saved.

Use the existing logger web settings authorization and transport conventions. Add dedicated authenticated get/validate/save handlers to `components/logger_web/logger_web.c`, the section markup to `web/index.html`, and form/import/schedule logic to `web/app.js`. Implement the bounded INI parser, validator, writer and revision model under `components/logger_settings` or a small companion component owned by settings. Use `logger_tariffs` for price resolution and `logger_store` for transaction ordering, activation and retention. Keep `getPrices.py` and its v1 MQTT payload compatible. The TFT may continue displaying the live effective rate via the shared resolver.

Use a generation token for save/import to detect concurrent edits. Validate the entire candidate before it can affect the active contract. Write a temporary file, synchronize it and use a replace procedure with recoverable last-known-good state. Coordinate saves with activation and ring checkpoints. An invalid or partial file must leave the current active pricing usable. If an installed device has no file, preserve legacy behavior and offer a Settings action to seed the new INI from current rates. Existing combined network fees map to a single recurring entry until separate fees are supplied. Avoid reapplying migrated legacy fees through both paths.

### Additional Settings field copy

| Key | Field label | Tooltip |
|---|---|---|
| `schemaVersion` (INI) | Contract file version | Selects the supported structure for this configuration file. |
| `effectiveFrom` | Effective from | Starts this revision at the selected local date and time in the billing timezone. Later consumption uses the new tariff. |
| `effectiveOffset` | UTC offset at activation | Selects which occurrence of an ambiguous local time starts the new tariff during the autumn clock change. |
| `importPlan` | Electricity import plan | Selects the rate rules used to calculate charges for imported electricity. |
| `exportPlan` | Electricity export plan | Selects the rate rules used to calculate credit or charges for exported electricity. |
| `gasPlan` | Gas plan | Selects the rates used to calculate costs for billable gas quantities. |
| `chargeIds` | Additional charge rules | Selects the applicable recurring charges, taxes, fees and credits for this revision. |
| `registerIds` | Meter register mappings | Selects the meter counters and their rates for this plan. Each measured delta enters the calculation once. |

### Additional acceptance checks

- Import and edit an INI through Settings, save, reboot and verify that the same active and pending plans are displayed and used. Check CRLF, LF, BOM, invalid values, unknown enabled rules, duplicate names, concurrent edits and power loss during replace.
- Schedule a future change while leaving the browser closed. Verify activation across midnight, an invalid spring time and both occurrences of a repeated autumn time. Verify restart before and after the activation boundary.
- Change a rate midway through an hour of electricity use and repeat with a delayed gas reading. Verify that only the portion at or after the boundary gets the new rate and that any time allocation is labelled as estimated. Reboot after writing one ring but before the others and verify exactly-once totals.
