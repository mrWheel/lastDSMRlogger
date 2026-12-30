<!--
fileVersion: [4] - 30-12-2026 - 18:00

Buildnumber: 6
Last update-date: 2026-12-30
-->

# Energy contract: how the logger prices your energy

This help explains the **Contract** group (Settings → Contract), what each
choice calculates and how the choices drive the amounts the logger stores.
The **[Help]** button of that group opens it.

## 1. What the contract is

The energy contract is one document, `energyContract.ini`, in the root of
the logger's storage volume. It holds **every fixed price and recurring
cost**: the import and export rates of electricity, the gas rate, the fixed
charges and the currency. The **Tariffs** settings only hold the **Dynamic
Tariffs** switch.

- **Installed: yes (pricing runs on it)**: the contract prices your readings.
- **Installed: no**: only the dynamic tariff feed can price, when **Dynamic
  Tariffs** is on. Everything else is unpriced, never counted as zero cost,
  and no fixed costs are accrued.

Saving a contract never recalculates stored amounts. It applies to what the
logger prices after the save.

### Which price applies

There is always a price. The logger looks at import, export and gas
separately:

1. **Dynamic Tariffs is on and the feed has a price for that moment:** the
   feed price is used.
2. **In all other cases:** the price in your contract, from the revision in
   effect at that moment.

So when the feed stops, or Dynamic Tariffs is off, your contract price takes
over by itself.

Good to know:

- **0 is a price**, and so is a negative price.
- A feed price is the full price per kWh or m³. The logger adds no charges and
  no VAT to it.
- Fixed costs (per day, month or year) always count, with or without feed.
- A feed in another currency than your contract is not used.

That is why **Save** and **Import .ini** refuse a revision that has no price
for import, export or gas. No export or no gas? Enter 0. With **Dynamic tariff
feed** you also fill in a **contract rate**, for the moments without a feed
price.

A period only gets ⚠ (no price) when there was no contract at all, the moment
lies before your first revision, or the contract was put on the logger
without this check (an older contract, or a file copied over the network
share). Open such a revision with **Edit**, fill in the prices and save. If
more than one revision is incomplete, repair them one at a time.

## 2. The three channels and the meter registers

| Channel | Registers (OBIS) | What flows |
|---|---|---|
| Import | `1-0:1.8.1` (T1) and `1-0:1.8.2` (T2) | kWh you took from the grid |
| Export | `1-0:2.8.1` (T1) and `1-0:2.8.2` (T2) | kWh you fed back (a credit) |
| Gas | `0-1:24.2.1` | m³ of gas |

T1 and T2 are the meter's two tariffs. With a dual rate every kWh gets the
rate of the register it was counted in; with a single rate both registers
get that rate.

## 3. The panel

### Status rows

- **Installed**: whether the logger has a contract it prices with.
- **Active revision**: the revision in effect now.
- **Next change**: the first scheduled revision and its start.
- **Prices now**: the price of import and export (T1, T2) and gas with its
  source (contract or dynamic) or **unpriced**, plus the revision and whether
  fixed costs are configured. Notes: **fallback rate**, **no dynamic price now**
  (the switch is on but the feed does not price this channel) and **feed
  currency differs** (the feed price is refused). Without a set clock no prices
  are shown.

### Revisions

A revision is one dated set of prices. The table shows **ID**, **Effective
from**, **Effective until** (the start of the next one), **Status**
(**Historical**, **Active**, **Scheduled** or **Removed (no prices)**) and
**Actions**.

- **Add revision**: fill in **New revision from** (date and time) and choose
  **Copy of** (a revision, or **Nothing (start empty)**). Only the very first
  revision may be left without a start. Nothing is stored until you press
  **Save** in the editor.
- **Edit**: opens the editor on that revision.
- **Delete**: needs a synchronised clock, and a document keeps at least one
  revision. Two kinds can go: a **Scheduled** one (it never took effect; the
  revision before it simply continues) and a historical one that **ended at
  least one calendar year ago**. The interval of the latter stays as
  **Removed**, so that no earlier revision stretches over it; adjacent removed
  intervals merge, and a removed first revision disappears. The active
  revision and more recent history cannot be deleted. Definitions only that
  revision used are removed; stored amounts stay. Download the `.ini` first.

### The revision editor

- **Effective from**: local date and time.
- **Contract default VAT % (all revisions)**: used by every price with
  **Add VAT** that has no percentage of its own.
- **Electricity import plan**, **Electricity export plan** and **Gas plan**
  (section 4), with their rates. A dynamic plan has one field: the **contract
  rate** (final, VAT included).
- Per rate: the price per kWh or per gas unit, **VAT** (**VAT included in the
  price** or **Add VAT to the price**) and, for the latter, **VAT %**.
- Per **Recurring charge**: its name, **Category** (**Fixed supply**,
  **Network**, **Tax or tax credit**, **Feed-in fee**, **Credit**), **Amount**
  (negative is a credit), **Period** (**Per day**, **Per month**, **Per year**),
  **VAT** (**VAT included in the amount**, **Add VAT to the amount**, **Zero
  rated**, **VAT exempt**), **VAT %** and **Remove charge**. **Add recurring
  charge** adds a line; a new line is prorated on calendar days.
- **Save** validates and stores; **Cancel** drops your changes.

Per-unit charges and other lines the editor cannot show are listed and kept;
change them with **Import .ini**. Definitions shared with another revision are
copied before they change, so other revisions stay as they are (the contract
default VAT % is the exception). Choosing another kind of plan creates a new
plan: extra settings are not taken over (the gas conversion settings are). **Save** asks for confirmation when you change a
revision that has started, move a start, add a revision that starts in the
past or change the default VAT %.

### VAT

**VAT included** means the number you enter is what you pay. With **Add VAT**
the percentage of that line is added, or, when it is empty, the contract
default. Dynamic feed prices and contract rates of a dynamic plan already
include VAT.

### Document buttons

- **Validate**: checks the open editor, or else the stored document, without
  saving.
- **Import .ini**: replaces the whole document after validation and a
  confirmation. It may only leave out revisions that **Delete** would accept
  and may not move a revision that already started into the future.
- **Download .ini**: downloads the stored document as `energyContract.ini`.

A save is refused when another page saved in between; open the revision
again.

### Imported contract

On the first start of firmware with contract pricing, the former price and
network-cost settings become the contract (once the clock is set; nothing
happens when they were all zero). If a contract already on the device billed
differently, the group shows **Imported contract** with the differences. That
old contract is not used until you press **Accept imported contract**;
**Keep current prices** dismisses it. **Download imported .ini** saves it.
After either choice the file stays on the volume as
`energyContract.original.ini`. If the migration could not be stored, the
group says so and the device tries again after a restart.

## 4. The plan choices

### Electricity import and export

| Choice | Amount |
|---|---|
| Fixed single rate | (ΔT1 + ΔT2) × rate |
| Fixed dual rate (T1 + T2) | ΔT1 × rate T1 + ΔT2 × rate T2; both rates are needed |
| Dynamic tariff feed | The feed price; without one the contract rate |
| Advanced plan (kept as it is) | Shown for a plan the editor cannot edit, such as time-of-use rules |

For export the amount is a credit (it is subtracted); a negative export rate
turns it into a charge.

### Gas

| Choice | Amount |
|---|---|
| Fixed single rate | Δm³ × rate (with the conversion of section 7) |
| Dynamic tariff feed | Δm³ × the feed's gas price; without one the contract rate |
| Advanced plan (kept as it is) | Shown for a plan the editor cannot edit |

**Choose a plan** is only shown for a revision that has none yet. The feed is
only used while **Dynamic Tariffs** is on.

## 5. How readings become amounts

1. Each accepted telegram gives the meter counters. The difference with the
   previous reading is the use. A counter that falls or jumps implausibly
   only moves the starting point.
2. That use is split at every local hour, at every contract price change (a
   revision start, a dated charge or a time-of-use edge) and at dynamic
   interval edges, in proportion to elapsed time.
3. Each part is priced with the price in force at its start and added to the
   hour, day and month rows.
4. A part without a price adds no money and marks the period ⚠. A period in
   which the feed was used is marked ⚡.
5. A gas reading arrives after its capture time. The amount is booked at the
   capture time and the gas counter of a period that ended in between is
   corrected too.

### After a restart or a power cut

The logger remembers up to which meter reading it has priced. At the first
reading after a restart it prices everything used since then: spread evenly
over the time it was off, with the feed price where a stored feed covers that
time and else the contract price of that time. Missed hours and days get their
rows. These amounts are estimates and are marked as such. Nothing is counted
twice.

This does not happen on the first start of this firmware, after switching
between live and test data, after a meter exchange or when a counter jumped
implausibly. A power cut at the very moment of saving can leave that stretch
without an amount.

The rows store **amounts, never prices**: the €/kWh and €/m³ columns are
calculated back (amount ÷ quantity). Stored amounts only change by your own
actions, such as editing in the **Edit** view (where **Add Tariffs** fills
rows without amounts using today's contract prices) or importing data.

### Fixed costs and the total

The **Fixed costs** column holds the recurring charges accrued in the period,
also when no telegrams arrive; the open period shows the amount up to now.
They need a set clock and an installed contract. What has accrued is not
recalculated after a contract change.

With calendar days every local day of a month gets the same share, 23 and 25
hour days included. Example: a monthly charge of 75.00 from 1 to 7 January
and 44.08 from 8 to 31 January gives 51.06 for January.

**Total = Import − Export + Gas + Fixed costs**

## 6. Revisions and time

The logger uses the revision with the latest start at or before the moment. A
revision without a start runs from the beginning. A scheduled revision takes
over by itself. Starts are local times of the logger. A time that does not
exist (spring) is refused; a repeated autumn time is refused unless the
`.ini` gives `effectiveOffsetMinutes`.

## 7. The INI document (advanced)

Download the document, edit it and import it. The logger rewrites the file
when it saves: comments are lost.

### Format

- `[Section]` and `key = value` lines. `;` starts a comment, also after a
  value, but not after a section header.
- Section names, keys and word values are not case sensitive; ids are.
- An id has letters, digits, `_`, `-` or `.`, at most 31 characters.
- Numbers use a decimal point.
- At most 16 KiB, 160 characters per line, 128 sections and 32 keys per
  section; at most 8 revisions, 24 plans, 40 rates, 32 registers, 16
  schedules, 16 charges, 8 tiers, 4 settlements, 4 demand rules and 8 ids per
  list.
- One bad line refuses the whole document with section and reason; the
  contract in use stays.
- Unknown keys and sections are kept but do nothing (at most 64, key and
  value at most 47 characters).

### [Contract]

- `schemaVersion = 1`
- `contractName` (at most 63 characters)
- `contractCurrency`: three letters, default `EUR`
- `defaultVatPercent`: 0..100
- Accepted but without effect on amounts: `billingTimeZone` (the logger's own
  time zone applies), `currencyDecimals` (0..6), `roundingStage` (`perLine`,
  `invoiceTotal`), `roundingMode` (`halfUp`, `halfEven`), `invoicePeriod`,
  `invoiceAnchor`

### [Revision.<id>]

At least one revision is needed, and no two may start at the same moment.

- `effectiveFrom`: `YYYY-MM-DD HH:mm`
- `effectiveOffsetMinutes`: UTC offset, -720..840
- `importPlan`, `exportPlan`, `gasPlan`: plan ids, all three needed to save
- `chargeIds`: up to eight charge ids, comma separated
- `removed = true`: a removed interval; it has no plans and no charges

### [Plan.<id>]

- `channel`: `import` (default), `export` or `gas`
- `pricingMode`: `fixed` (default), `register`, `schedule` or `dynamic`
- `rateId`: the rate (`fixed`)
- `registerIds`: register ids (`register`)
- `scheduleIds`: schedule ids (`schedule`)
- `missingPricePolicy`: `pending` (default, stays unpriced) or `fallback`,
  with `fallbackUnitRate` (-1000..1000, final price per kWh or gas unit).
  Used by `dynamic` and `schedule` plans; such amounts count as estimated. A
  `dynamic` plan needs both to be saved; a `schedule` plan needs them unless
  its rules cover the whole week.
- Gas: `gasBillingUnit` (`kwh` default, `mwh`, `m3`, `therm`). A gas plan
  billed per m³ must say `gasBillingUnit = m3`. Any other unit needs
  `gasEnergyPerCorrectedM3` (0.0001..1000, billing units per m³).
  `gasVolumeCorrectionFactor` (0.0001..10) multiplies the metered m³.
- Accepted but without effect: `settlementIntervalMinutes` (0..1440, only
  allowed on `dynamic` plans), `intervalAnchor`, `sourceIntervalMapping`,
  `gasDayStartHour` (0..23), `missingMeasurementPolicy` (`pending`,
  `fallback`)

### [Rate.<id>]

- `unitRate`: -10000..10000. Required: a rate without it is refused.
- `rateUnit`: `kwh` (default), `mwh`, `m3` or `therm`. Electricity uses
  `kwh` or `mwh`; a gas rate must match the gas billing unit (`kwh` and `mwh`
  convert into each other), otherwise gas stays unpriced.
- `priceBasis`: **required** for a rate in use.
  - `finalGross`: the number is what you pay; the VAT keys are ignored.
  - `retail`: ex VAT; VAT is added when `taxTreatment = add` and
    `includedComponents` does not list `vat`.
  - `market` (the default): refused.
- `taxTreatment`: `add` (default), `gross`, `zeroRated` or `exempt`
- `vatPercentOverride`: 0..100, instead of the default VAT. A `retail` rate
  with `add` needs this or `defaultVatPercent`.
- `includedComponents`: any of `markup,network,energyTax,vat` (no spaces).
  Unit charges of category `variableSupply`, `network` or `tax` are skipped
  when `markup`, `network` or `energyTax` is listed.
- `rateFloor`, `rateCap` (-1000..1000), applied at `capStage`: `index`
  (default, on `unitRate`), `retailSubtotal` (before VAT, `retail` only) or
  `finalGross`. A floor above zero needs a cap too, and the floor may not
  exceed the cap.
- `includedVatPercent`, `priceSource`: no effect
- `indexMultiplier`, `indexOffset`: refused for a rate in use

### [Register.<id>]

- `registerId`: `1-0:1.8.1` or `1-0:1.8.2` for import, `1-0:2.8.1` or
  `1-0:2.8.2` for export, `0-1:24.2.1` for gas
- `rateId`: the rate of this register. All rates of one plan share one
  `rateUnit`.

### [Schedule.<id>] (time-of-use rules)

- `rateId`, `localStartTime` and `localEndTime` (`HH:MM`, start included, end
  not; the end may pass midnight; equal times cover nothing)
- `weekdays`: from `mon,tue,wed,thu,fri,sat,sun`, no spaces. Without it the
  rule never applies. The day that counts is that of the moment being priced,
  also after midnight.
- `rulePriority`: 0..65535, higher wins; overlapping rules of one plan need
  different priorities
- `holidayMode` must be 0 for a plan in use; `holidayCalendar` has no effect

Outside all rules the fallback rate applies, else the time is unpriced.

### [Charge.<id>]

- `basis`: `unit` (default), `recurring`, `levy` or `adjustment`. Only `unit`
  and `recurring` reach amounts; `levy` and `adjustment` are checked but not
  priced.
- `amount`: -1000000..1000000; positive raises what you pay, negative is a
  credit
- `channel`: `import` (default), `export` or `gas`
- `taxTreatment`: `add` (**default**), `gross`, `zeroRated` or `exempt`; only
  `add` adds VAT, and then `vatPercentOverride` or `defaultVatPercent` is
  required
- `chargeName`, `category`: `variableSupply` (default), `fixedSupply`,
  `network`, `tax`, `exportFee`, `credit`, `invoiceAdjustment`
- `effectiveFrom`, `effectiveUntil`: `YYYY-MM-DD HH:mm`
- **Unit charges** are per `unit` and are part of the import, export or gas
  amount: `kwh` (default) or `mwh` for electricity; for gas `m3` or `therm`,
  the same as the gas billing unit. On export a positive charge lowers the
  credit. They are not added to feed prices.
- **Recurring charges** run while the revision in effect lists them. `period`:
  `day` (default), `month`, `year` or `invoice` (`invoice` is not counted).
  `proration`: `elapsed` (default, by time), `calendarDays` or
  `completePeriods` (only whole periods).
- Levy lines need `taxableComponents` and `levyPercent` (0..100).

### [Tier.<id>], [Settlement.<id>], [Demand.<id>]

Checked but **not priced**: no tiers, no netting, no settlement export fees
and no demand charges reach an amount. Tiers need a `tierRate`, start at 0,
join without gaps and end open. A `nettingMode` other than 0 is refused.

## 8. Files and other routes

- `energyContract.ini`: the document; `energyContract.ini.bak`: the previous
  one.
- `contract.state`, `pricing.aux`, `fixed.state`, `baseline.state`:
  bookkeeping of the pricing.
- `energyContract.imported.ini` or `energyContract.original.ini`: the contract
  set aside by the migration; `premigration-settings.ini`: the former price
  settings.

The telnet command `contract load [file]` reads a document from the volume;
it too may only drop revisions that **Delete** would accept. A file copied
over `energyContract.ini` through the SMB share is not checked for that and
is only read at the next restart.
