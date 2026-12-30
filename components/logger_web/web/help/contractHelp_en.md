<!--
fileVersion: [2] - 28-12-2026 - 09:25

Buildnumber: 4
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
- **Installed: no** — only the dynamic tariff feed can price (when
  **Dynamic Tariffs** is on). Everything else is left unpriced, never
  counted as zero cost.

The contract is the only place for fixed prices and recurring costs. The
former price and network-cost fields of the **Tariffs** settings are gone:
on the first start with this firmware they were turned into the contract.
If a contract already on the device differed from them, this panel shows
**Imported contract**: it is not used until you press **Accept imported
contract**; **Keep current prices** dismisses it. The file is kept either
way.

A contract never changes stored history: when you save one, the pricing
engine picks it up **from the next reading on**; periods that are already
closed keep the amounts they were valued with.

Files the contract puts on the volume:

- `energyContract.ini` — the document itself.
- `energyContract.ini.bak` — the previous document (last known good),
  kept beside the new one until the new one is durable.
- `contract.state` — which revision is active and how far the pricing
  has caught up.
- `pricing.aux` — per-period coverage, the price flags (estimated,
  unpriced, dynamic) and the currency.
- `fixed.state` — the fixed costs accrued in the open periods.

### Which price applies

Per channel: a dynamic feed price when **Dynamic Tariffs** is on and the
feed covers the moment, else the rate of the active revision, else
**unpriced**. A feed price of zero or below is a price. Feed prices are
final amounts: the contract adds nothing to them. With the switch off the
feed is ignored. Recurring costs apply either way.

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
- **Next change** — the next scheduled revision.
- **Prices now** — the price of each channel with its source (contract,
  dynamic or unpriced).

### Revisions

The table lists every revision with its ID, **Effective from**, **Effective
until** (the start of the next one) and status: *Historical*, *Active*,
*Scheduled* or *Removed (no prices)*.

- **Add revision** — enter the date and time it starts and pick the
  revision to copy. Nothing is stored until you press **Save** in the editor.
- **Edit** — change the start, the import, export and gas plan with their
  rates, and the recurring charges of that revision. Definitions shared with
  other revisions are copied first, so other revisions do not change. Stored
  amounts are never recalculated; for a price change from a date, add a
  revision.
- **Delete** — two kinds of revision can go, with a synchronised clock:
  a **Scheduled** one (it never took effect; it disappears and the revision
  before it simply continues), and a historical one that **ended at least one
  calendar year ago** (the interval is kept as *Removed*, so that no earlier
  revision stretches over it). The active revision and more recent history
  stay. Definitions only that revision used are removed; stored amounts stay.
  Download the `.ini` first.

### VAT

Every rate and recurring charge is either **VAT included** or **Add VAT**.
With **Add VAT** the percentage of that line is added, or, when it is empty,
the **contract default VAT %**, which applies to all revisions. Dynamic feed
prices and fallback rates already include VAT.

### Document buttons

- **Validate** — checks the open revision, or else the stored document,
  without saving.
- **Import .ini** — replaces the whole document after validation and a
  confirmation. It may only leave out revisions that **Delete** would accept;
  it may not move a revision that already started into the future.
- **Download .ini** — saves the stored document as `energyContract.ini`.

When another page saved in between, a save is refused; close the editor and
open the revision again.

## 4. The plan drop-downs and what each choice calculates

### Electricity import plan

| Choice | What it means | How the import amount is calculated |
|---|---|---|
| Fixed single rate | One rate for the whole channel | Import € = (ΔT1 + ΔT2) × rate 1 — every imported kWh, whatever register it ran through |
| Fixed dual rate (T1 + T2) | One rate per register | Import € = ΔT1 × rate 1 + ΔT2 × rate 2 — rate 1 prices `1-0:1.8.1`, rate 2 prices `1-0:1.8.2` |
| Dynamic tariff feed | The tariff table prices the channel | Every priced slice takes the import price of the tariff-table interval active at that instant; a slice the table does not cover uses the fallback rate of the plan, and without one stays unpriced |

### Electricity export plan

| Choice | What it means | How the export amount is calculated |
|---|---|---|
| No export | The channel has no price | Exported kWh earn no credit; the period is marked unpriced (⚠) |
| Fixed single rate | One rate for the whole channel | Export € = (ΔErT1 + ΔErT2) × rate 1 — a credit; a negative rate turns it into a charge |
| Fixed dual rate (T1 + T2) | One rate per register | Export € = ΔErT1 × rate 1 + ΔErT2 × rate 2 |
| Dynamic tariff feed | The tariff table prices the channel | Every priced slice takes the export price of the active interval; uncovered slices use the fallback rate of the plan, and without one stay unpriced |

### Gas plan

| Choice | What it means | How the gas amount is calculated |
|---|---|---|
| No gas | The channel has no price | No gas amount; a period with gas use is marked unpriced (⚠) |
| Fixed single rate (per m³) | One rate per cubic metre | Gas € = Δm³ × rate — the full document can add a volume correction factor and a billing-unit conversion |
| Dynamic tariff feed | The tariff table prices the channel | Gas € = Δm³ × the gas price of the active interval |

The feed is used only while **Dynamic Tariffs** is on, and then also for
channels with a fixed rate. Without any price the amount is not counted and
the period is marked unpriced.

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

A gas reading arrives some time after its capture time. The amount is booked
at the capture time, and the gas counter of a period that ended in between is
corrected too, so m³ and euros stand in the same row.

The rings store **amounts, never prices**: the €/kWh columns of the
tables are back-calculated (amount ÷ kWh) for display.

The contract prices the rings — the stored amounts behind Show RingFile,
the graphs, the editor, the all-in total and the **Fixed costs** column, which
holds the recurring charges accrued over the period, also while no telegrams
arrive. Calendar-day proration gives every local day the same share (23 and
25 hour days included): 75.00 a month for 7 days and 44.08 for 24 days of
January is 51.06. A row marked ⚠ has use without a price; its amounts are
never recalculated.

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

(the recurring charges accrued for the period). The graphs' Costs
presentation shows it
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
- Superseded revisions stay in the document until you delete them: the
  history priced with them stays explainable.
- `effectiveFrom` is a local time ("YYYY-MM-DD HH:mm") in the billing
  timezone; an ambiguous autumn hour needs `effectiveOffsetMinutes`, a
  spring-forward hour does not exist and is refused.

## 8. The INI document (advanced editing)

The `.ini` file holds the full document (download, edit, import). Sections
and their keys:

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
    editor writes for VAT included);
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

## 9. Customising this help text

The **[Help]** popup shows `contractHelp_en.md` and `contractHelp_nl.md`
from the **root of the storage volume** when those files are there —
upload your own copies through the SMB share `DSMRLOGGER` to customise
the text (no re-flash needed). While the volume carries no copy, the
popup shows the built-in default that ships with the firmware. A copy that is
identical to a text of earlier firmware is ignored.