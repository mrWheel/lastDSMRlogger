<!--
fileVersion: [2] - 28-12-2026 - 09:25

Buildnumber: 3
Last update-date: 2026-12-30
-->

# Energy contract — how the logger prices your energy

This help explains every field of the **Contract** settings panel
(System → Settings → Contract), what each drop-down choice means and how
the choices drive the euro amounts the logger stores. You can reach it at
any time with the **[Help]** button of that panel.

## 1. What the contract is

The energy contract is one billing document — `energyContract.ini` — that
lives in the root of the logger's storage volume. It says **which prices
the logger values your meter readings with**: the import and export rates
of electricity, the gas rate, the fixed charges and the currency.

- **Installed: yes** — every euro amount in the hours, days and months
  rings is calculated from the contract.
- **Installed: no** — the logger prices with the **Tariffs** settings
  instead: the manual Tariff 1/2 prices, the dynamic tariff switch and
  the monthly network amount.

A contract never changes stored history: when you save one, the pricing
engine picks it up **from the next reading on**; periods that are already
closed keep the amounts they were valued with.

Files the contract puts on the volume:

- `energyContract.ini` — the document itself.
- `energyContract.ini.bak` — the previous document (last known good),
  kept beside the new one until the new one is durable.
- `contract.state` — which revision is active and how far the pricing
  has caught up.
- `pricing.aux` — per-period coverage, the estimated flag, the currency
  and the recurring-charge accrual behind the all-in amount.

## 2. The three channels and the meter registers

The logger prices three channels, each fed by its own meter registers:

| Channel | Registers (OBIS) | What flows |
|---|---|---|
| Import | `1-0:1.8.1` (T1) and `1-0:1.8.2` (T2) | kWh you took from the grid |
| Export | `1-0:2.8.1` (T1) and `1-0:2.8.2` (T2) | kWh you fed back (a credit) |
| Gas | `0-1:24.2.1` | m³ of gas |

T1 and T2 are the meter's two tariffs. The meter's tariff indicator
(`0-0:96.14.0`) shows which tariff is active **now** — in the Netherlands
usually night/day or off-peak/peak. The indicator never re-prices
history: every kilowatt-hour is valued with the rate of the register it
ran through (register plans) or with the one rate of the channel (fixed
plans).

## 3. The panel

### Status rows

- **Installed** — whether a contract file is on the volume and pricing
  runs on it.
- **Active revision** — the revision in effect right now.
- **Revisions** — every revision with its effective-from instant and its
  state: *(active)*, *(scheduled)* (starts in the future) or
  *(superseded)*.

### Basic setup

The basic setup writes a minimal document for the plans you choose. It
never saves by itself: **[Build INI]** fills the document box, you review
it, then **[Validate]** and **[Save]**.

- **Contract currency** — the ISO code written next to every contract
  amount (three letters, `EUR` default). It labels the amounts; the
  logger never converts currencies.
- **Effective from** — the local date and time (billing timezone) at
  which the revision starts. The device switches to the revision
  automatically when the moment arrives. Consumption before that instant
  keeps the rates that were active then.
- **Electricity import plan / Electricity export plan / Gas plan** — the
  pricing rule of each channel; the hint under each drop-down explains
  the calculation of the chosen option. The rate fields appear only for
  the choices that need them.

### The document box and its buttons

- **Validate** — parses the document on the device and reports the first
  problem (section, property, line) without saving anything.
- **Save** — writes the document and the activation state to the volume;
  the pricing engine uses it from the next reading on. When another page
  saved in between, your save is stale: the device refuses it and the
  panel reloads the current document (repeat the save then).
- **Download .ini** — saves the document box as `energyContract.ini` on
  your computer.
- **Seed from current rates** — builds the document from the current
  **Tariffs** settings (Tariff 1/2 Delivered and Received, Tariff Gas,
  and the monthly network amount as a recurring charge) and saves it.
  The legacy pricing keeps running until the save installs the contract;
  review every figure before saving.

## 4. The plan drop-downs and what each choice calculates

### Electricity import plan

| Choice | What it means | How the import amount is calculated |
|---|---|---|
| Fixed single rate | One rate for the whole channel | Import € = (ΔT1 + ΔT2) × rate 1 — every imported kWh, whatever register it ran through |
| Fixed dual rate (T1 + T2) | One rate per register | Import € = ΔT1 × rate 1 + ΔT2 × rate 2 — rate 1 prices `1-0:1.8.1`, rate 2 prices `1-0:1.8.2` |
| Dynamic tariff feed | The tariff table prices the channel | Every priced slice takes the import price of the tariff-table interval active at that instant; a slice the table does not cover falls back to the manual **Tariff 1 Delivered** price of the Tariffs settings |

### Electricity export plan

| Choice | What it means | How the export amount is calculated |
|---|---|---|
| No export | The channel stays unpriced | Exported kWh earn no credit; the export amount stays 0 |
| Fixed single rate | One rate for the whole channel | Export € = (ΔErT1 + ΔErT2) × rate 1 — a credit; a negative rate turns it into a charge |
| Fixed dual rate (T1 + T2) | One rate per register | Export € = ΔErT1 × rate 1 + ΔErT2 × rate 2 |
| Dynamic tariff feed | The tariff table prices the channel | Every priced slice takes the export price of the active interval; uncovered slices fall back to the manual **Tariff 1 Received** price |

### Gas plan

| Choice | What it means | How the gas amount is calculated |
|---|---|---|
| No gas | The channel stays unpriced | The gas amount stays 0, whatever the meter reports |
| Fixed single rate (per m³) | One rate per cubic metre | Gas € = Δm³ × rate — the full document can add a volume correction factor and a billing-unit conversion |

A channel whose revision has no plan keeps its amount at **0** — the
console reports this once per boot ("contract prices no import yet").

## 5. How a telegram becomes a euro amount

1. Every accepted telegram feeds the pricing engine. Each channel keeps
   the previous reading as its baseline.
2. The validated difference (new reading − baseline) is the energy of
   the gap. An implausible jump is refused (only the baseline moves), so
   a meter reset or replacement never bills a phantom spike.
3. The gap is cut into slices: at every local hour and day/month
   boundary it crosses, at every contract revision boundary, and (for
   dynamic plans) at every tariff-table interval boundary.
4. Every slice is priced with the rates resolved **at the slice's
   start**: fixed, register and schedule plans use the contract rate
   (normalised to the final gross amount — VAT applied exactly once, MWh
   prices ride down to kWh); dynamic plans use the interval price.
5. The slice's share of every channel delta (its elapsed seconds over
   the gap) is multiplied with the rate and lands in the open **hour,
   day and month** bucket at once — the three rings never disagree.
6. When a period closes, its amounts are stored in the ring record
   (Import €, Export €, Gas €) and the auxiliary layer notes the
   coverage, the currency and the recurring-charge accrual. A new period
   seeds from the stored record, so amounts continue across reboots.
7. Amounts are marked **estimated** when the spread inside the gap is
   unknown (a gap longer than two minutes is allocated proportionally to
   its elapsed seconds) or when a fallback price stood in.

The rings store **amounts, never prices**: the €/kWh columns of the
tables are back-calculated (amount ÷ kWh) for display.

The contract prices the rings — the stored amounts behind Show RingFile,
the graphs, the editor and the all-in total. Three things stay on the
**Tariffs** settings: the dynamic fallback prices above, the ring's
**Netw.** column (the monthly network amount prorated: full per month,
one thirtieth per day, one thirtieth of a day per hour) and the TFT
panel's live `Cost kWh` line.

## 6. Charges and the all-in amount

Beyond the rates, a revision can carry charge lines (`[Charge.<id>]`):

- **unit** — a charge or credit per kWh/m³ that rides on top of the
  channel's quantity.
- **recurring** — a fixed amount per period (the network fee is the
  classic example), prorated over the period: by elapsed time, by
  calendar days or by complete billing periods. Periods are local
  calendar days, months and years.
- **levy** — a percentage on a taxed subtotal.
- **adjustment** — an invoice line (discount, advance); it belongs to
  the invoice and stays out of the running totals.

Categories name what a line is: variable supply, fixed supply, network,
tax, export fee, credit or invoice adjustment. Periods are day, month,
year or invoice.

The **all-in amount** of a period follows one formula:

**all-in = Import − Export + Gas + the charge accrual**

(the contract's prorated recurring charges; the legacy monthly network
amount when no contract runs). The graphs' Costs presentation shows it
next to the derived rates: the effective import rate (Import ÷ gross
import kWh), the all-in electricity rate (all-in ÷ gross import kWh) and
the effective gas price (Gas ÷ m³).

## 7. Revisions

A revision is one dated rate set: `effectiveFrom` plus the three plan
references and the charge list. The device always prices with the
revision whose `effectiveFrom` is the latest at-or-before the instant —
a revision without `effectiveFrom` runs from the beginning of time.

- A revision ahead of now shows as *(scheduled)* and takes over by
  itself at its instant.
- Superseded revisions stay in the document: the history priced with
  them stays explainable.
- `effectiveFrom` is a local time ("YYYY-MM-DD HH:mm") in the billing
  timezone; an ambiguous autumn hour needs `effectiveOffsetMinutes`, a
  spring-forward hour does not exist and is refused.

## 8. The INI document (advanced editing)

The document box holds the full document. Sections and their keys:

### [Contract]

- `schemaVersion = 1` (required)
- `contractName` — free text
- `contractCurrency` — ISO code, `EUR` default
- `billingTimeZone` — free text (the device clock's zone is the billing
  zone)
- `defaultVatPercent` — the VAT percentage retail rates add
- `currencyDecimals` — decimals of the currency (default 2)
- `roundingStage` — `perLine` or `invoiceTotal`
- `roundingMode` — `halfUp` or `halfEven`
- `invoicePeriod`, `invoiceAnchor` — free text

### [Revision.<id>]

- `effectiveFrom` — "YYYY-MM-DD HH:mm" (+ optional
  `effectiveOffsetMinutes`)
- `importPlan`, `exportPlan`, `gasPlan` — plan ids
- `chargeIds` — up to eight charge ids

### [Plan.<id>]

- `channel` — `import`, `export` or `gas`
- `pricingMode` — `fixed`, `register`, `schedule` or `dynamic`
- `rateId` — the one rate (fixed mode)
- `registerIds` — the registers (register mode)
- `scheduleIds` — the time-of-use rules (schedule mode)
- `settlementIntervalMinutes`, `intervalAnchor`,
  `sourceIntervalMapping` — dynamic mode only
- `gasBillingUnit` (`kwh`, `mwh`, `m3`, `therm`), `gasDayStartHour`
  (0..23), `gasVolumeCorrectionFactor` (0.0001..10),
  `gasEnergyPerCorrectedM3` (0.0001..1000) — gas plans
- `missingPricePolicy` — `pending` (keep the amount pending) or
  `fallback` (with `fallbackUnitRate`, marked estimated)
- `missingMeasurementPolicy` — `pending` or `fallback`

### [Rate.<id>]

- `unitRate` — the price (−10000..10000)
- `rateUnit` — `kwh`, `mwh`, `m3` or `therm` (MWh prices ride down to
  kWh; the gas billing unit keeps its own scale)
- `priceBasis` — `market`, `retail` or `finalGross`:
  - `finalGross` — the number **is** the final payable rate (what the
    basic setup writes);
  - `retail` — an ex-tax subtotal: VAT is added unless
    `taxTreatment = gross` or the VAT is already included;
  - `market` — refused by this firmware version for any enabled plan.
- `taxTreatment` — `add`, `gross`, `zeroRated` or `exempt`
- `includedComponents` — `markup`, `network`, `energyTax`, `vat` (this
  firmware acts on the `vat` bit only)
- `vatPercentOverride`, `includedVatPercent`
- `rateFloor`, `rateCap` with `capStage` (`index`, `retailSubtotal` or
  `finalGross`) — the stage the floor/cap bites at
- `indexMultiplier`, `indexOffset` — refused (indexed prices are not
  supported yet)

### [Register.<id>]

- `registerId` — the OBIS code: import plans accept `1-0:1.8.1` and
  `1-0:1.8.2`, export plans `1-0:2.8.1` and `1-0:2.8.2`, gas plans
  `0-1:24.2.1`
- `rateId` — the rate that prices this register

### [Schedule.<id>] (time-of-use rules)

- `rateId` — the rate while the rule runs
- `weekdays` — a list of `mon,tue,wed,thu,fri,sat,sun`
- `localStartTime`, `localEndTime` — "HH:MM", start inclusive, end
  exclusive; the end may span midnight
- `holidayCalendar`, `holidayMode` — holiday rules are refused by this
  firmware version (`holidayMode` must be 0)
- `rulePriority` — higher wins; equal-priority overlaps are errors

### [Charge.<id>]

- `chargeName`, `category`, `channel`
- `basis` — `unit`, `recurring`, `levy` or `adjustment`
- `amount` — signed (+ raises, − lowers)
- `unit` — the quantity unit (unit charges)
- `period` — `day`, `month`, `year` or `invoice`
- `proration` — `elapsed`, `calendarDays` or `completePeriods`
- `taxableComponents`, `levyPercent` — levy lines
- `taxTreatment`, `vatPercentOverride`
- `effectiveFrom`, `effectiveUntil` — dated lines

### [Tier.<id>], [Settlement.<id>], [Demand.<id>]

These sections are parsed and validated (tiers must tile without gaps or
overlaps; netting must be off) but **this firmware version does not
price them yet**: no tiered prices, no netting, no export fees and no
demand charges reach an amount. A `nettingMode` above 0 is refused with
an explicit reason.

### Document rules

- Comments start with `;` and may carry any text.
- The whole document is validated before anything is applied — a single
  bad line refuses the whole document with its section, property and
  line number, and the active contract stays untouched.
- Unknown entries of a supported version are preserved and flagged as
  inactive extensions.
- Bounds: the file is at most 16 KiB, a line 160 characters, an id 32
  characters; at most 8 revisions, 24 plans, 40 rates, 32 register maps,
  16 schedules, 16 charges, 8 tiers, 4 settlements, 4 demand rules and
  8 ids per list field.

## 9. What the basic setup writes

| Basic setup choice | Document it builds |
|---|---|
| Contract currency | `[Contract] contractCurrency` |
| Effective from | `[Revision.R1] effectiveFrom` |
| Import: Fixed single rate | `[Plan.ImportFixed]` (pricingMode `fixed`) + `[Rate.ImportRate]` with rate 1 |
| Import: Fixed dual rate | `[Plan.ImportDual]` (pricingMode `register`) + registers `ImportT1` (`1-0:1.8.1`) and `ImportT2` (`1-0:1.8.2`) + `[Rate.ImportRate1]` / `[Rate.ImportRate2]` |
| Import: Dynamic tariff feed | `[Plan.ImportDynamic]` (pricingMode `dynamic`) — no rate fields |
| Export: No export | no export plan in the revision |
| Export: Fixed single rate | `[Plan.ExportFixed]` + `[Rate.ExportRate]` with rate 1 |
| Export: Fixed dual rate | `[Plan.ExportDual]` + registers `ExportT1` (`1-0:2.8.1`) and `ExportT2` (`1-0:2.8.2`) + both rates |
| Export: Dynamic tariff feed | `[Plan.ExportDynamic]` (pricingMode `dynamic`) |
| Gas: No gas | no gas plan in the revision |
| Gas: Fixed single rate | `[Plan.GasFixed]` (gasBillingUnit `m3`) + `[Rate.GasRate]` |

All rates the basic setup writes carry `rateUnit = kwh` (gas: `m3`) and
`priceBasis = finalGross` — the figures you enter are the final payable
rates, VAT included.

## 10. Customising this help text

The **[Help]** popup shows `contractHelp_en.md` and `contractHelp_nl.md`
from the **root of the storage volume** when those files are there —
upload your own copies through the SMB share `DSMRLOGGER` to customise
the text (no re-flash needed). While the volume carries no copy, the
popup shows the built-in default that ships with the firmware.