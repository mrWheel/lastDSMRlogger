<!--
fileVersion: [4] - 28-12-2026 - 09:25

Buildnumber: 5
Last update-date: 2026-12-30
-->

# Energiecontract — hoe de logger jouw energie waardeert

Deze uitleg bespreekt elk veld van het paneel **Contract** (Systeem →
Instellingen → Contract), wat elke keuze in de keuzelijsten betekent en
hoe die keuzes de eurobedragen sturen die de logger bewaart. Je bereikt
deze uitleg op elk moment met de knop **[Help]** van dat paneel.

## 1. Wat het contract is

Het energiecontract is één factuurdocument — `energyContract.ini` — dat
in de root van het opslagvolume van de logger ligt. Het bepaalt **met
welke prijzen de logger metingen van jouw meter waardeert**: de tarieven
voor geleverde en teruggeleverde elektriciteit, het gastarief, de vaste
kostenposten en de valuta.

- **Installed: yes** — elk eurobedrag in de ringen voor uren, dagen en
  maanden wordt uit het contract berekend.
- **Installed: no** — de logger waardeert met de instellingen onder
  **Tariffs**: de handmatige tarief-1/2-prijzen, de schakelaar voor
  dynamische tarieven en het maandbedrag netkosten.

Een contract verandert nooit opgeslagen geschiedenis: zodra je er één
opslaat, pakt het prijsmechanisme het **vanaf de volgende meting**
op; perioden die al gesloten zijn houden de bedragen die ze destijds
kregen.

Bestanden die het contract op het volume zet:

- `energyContract.ini` — het document zelf.
- `energyContract.ini.bak` — het vorige document (laatste bekende goeie
  versie), naast het nieuwe bewaard totdat het nieuwe definitief is
  weggeschreven.
- `contract.state` — welke revision actief is en hoe ver het
  prijsmechanisme is bijgewerkt.
- `pricing.aux` — dekking per periode, de geschat-markering, de valuta
  en de opbouw van doorlopende kostenposten achter het all-in-bedrag.

## 2. De drie kanalen en de meterregisters

De logger waardeert drie kanalen, elk gevoed door zijn eigen
meterregisters:

| Kanaal | Registers (OBIS) | Wat stroomt |
|---|---|---|
| Levering (import) | `1-0:1.8.1` (T1) en `1-0:1.8.2` (T2) | kWh die je uit het net nam |
| Teruglevering (export) | `1-0:2.8.1` (T1) en `1-0:2.8.2` (T2) | kWh die je terugleverde (een credit) |
| Gas | `0-1:24.2.1` | m³ gas |

T1 en T2 zijn de twee tarieven van de meter. De tariefindicator van de
meter (`0-0:96.14.0`) toont welk tarief **nu** actief is — in Nederland
meestal nacht/dag of daliek/spits. De indicator herwaardeert nooit
geschiedenis: elke kilowatt-uur wordt gewaardeerd met het tarief van het
register waar hij doorliep (register-plannen) of met het één tarief van
het kanaal (vaste plannen).

## 3. Het paneel

### Statusregels

- **Installed** — of er een contractbestand op het volume ligt en het
  prijsmechanisme erop draait.
- **Active revision** — de revision die op dit moment geldt.
- **Revisions** — elke revision met het tijdstip waarop hij ingaat en
  zijn status: *(active)*, *(scheduled)* (begint in de toekomst) of
  *(superseded)* (vervallen).

### Basic setup

De basic setup schrijft een minimaal document voor de plannen die je
kiest. Het document slaat nooit vanzelf op: **[Build INI]** vult het
documentvak,
je bekijkt het, dan **[Validate]** en **[Save]**.

- **Contract currency** — de ISO-code die naast elk contractbedrag staat
  (drie letters, `EUR` als standaard). Hij labelt de bedragen; de logger
  wisselt nooit valuta's.
- **Effective from** — de lokale datum en tijd (factuurtijdzone) waarop
  de revision ingaat. Het apparaat schakelt over naar de revision zodra
  het tijdstip arriveert. Verbruik vóór dat tijdstip houdt de tarieven
  die destijds actief waren.
- **Electricity import plan / Electricity export plan / Gas plan** — de
  prijsregel van elk kanaal; de uitleg onder elke keuzelijst bespreekt de
  berekening van de gekozen optie. De tariefvelden verschijnen alleen bij
  de keuzes die ze nodig hebben.

### Het documentvak en de knoppen

- **Validate** — leest het document op het apparaat en meldt het eerste
  probleem (sectie, eigenschap, regel) zonder iets op te slaan.
- **Save** — schrijft het document en de activeringsstatus naar het
  volume; het prijsmechanisme gebruikt het vanaf de volgende meting.
  Wanneer een andere pagina ertussen opslaat, is jouw opslag verouderd:
  het apparaat weigert hem en het paneel laadt het huidige document
  opnieuw (herhaal de opslag dan).
- **Download .ini** — slaat het documentvak op als `energyContract.ini`
  op jouw computer.
- **Seed from current rates** — bouwt het document uit de huidige
  **Tariffs**-instellingen (tarief 1/2 geleverd en ontvangen, gastarief,
  en het maandbedrag netkosten als doorlopende kostenpost) en slaat het
  op. De legacy-prijsbepaling blijft draaien totdat de opslag het
  contract installeert; bekijk elk getal vóór het opslaan.

## 4. De plan-keuzelijsten en wat elke keuze berekent

### Leveringsplan elektriciteit (import)

| Keuze | Wat het betekent | Hoe het leveringsbedrag wordt berekend |
|---|---|---|
| Fixed single rate | Eén tarief voor het hele kanaal | Levering € = (ΔT1 + ΔT2) × tarief 1 — elke geleverde kWh, welk register hij ook doorliep |
| Fixed dual rate (T1 + T2) | Eén tarief per register | Levering € = ΔT1 × tarief 1 + ΔT2 × tarief 2 — tarief 1 hoort bij `1-0:1.8.1`, tarief 2 bij `1-0:1.8.2` |
| Dynamic tariff feed | De tarieftabel bepaalt de prijs van het kanaal | Elk gewaardeerd deel neemt de leverprijs van het tarieftabel-interval dat op dat moment actief is; een deel dat de tabel niet dekt valt terug op de handmatige **Tariff 1 Delivered**-prijs uit de Tariffs-instellingen |

### Terugleveringsplan elektriciteit (export)

| Keuze | Wat het betekent | Hoe het terugleverbedrag wordt berekend |
|---|---|---|
| No export | Het kanaal krijgt geen prijs | Teruggeleverde kWh verdienen geen credit; het exportbedrag blijft 0 |
| Fixed single rate | Eén tarief voor het hele kanaal | Teruglevering € = (ΔErT1 + ΔErT2) × tarief 1 — een credit; een negatief tarief maakt er een kostenpost van |
| Fixed dual rate (T1 + T2) | Eén tarief per register | Teruglevering € = ΔErT1 × tarief 1 + ΔErT2 × tarief 2 |
| Dynamic tariff feed | De tarieftabel bepaalt de prijs van het kanaal | Elk gewaardeerd deel neemt de terugleverprijs van het actieve interval; niet-gedekte delen vallen terug op de handmatige **Tariff 1 Received**-prijs |

### Gasplan

| Keuze | Wat het betekent | Hoe het gasbedrag wordt berekend |
|---|---|---|
| No gas | Het kanaal krijgt geen prijs | Het gasbedrag blijft 0, wat de meter ook meldt |
| Fixed single rate (per m³) | Eén tarief per kubieke meter | Gas € = Δm³ × tarief — het volledige document kan een volumecorrectiefactor en een conversie naar een andere eenheid toevoegen |

Een kanaal waarvan de revision geen plan heeft houdt zijn bedrag op
**0** — de console meldt dit één keer per opstart ("contract prices no
import yet").

## 5. Hoe een telegram een eurobedrag wordt

1. Elk geaccepteerd telegram voedt het prijsmechanisme. Elk kanaal houdt
   de vorige meting als uitgangswaarde.
2. Het gevalideerde verschil (nieuwe meting − uitgangswaarde) is de
   energie van het gat. Een onwaarschijnlijke sprong wordt geweigerd
   (alleen de uitgangswaarde beweegt), dus een meter-reset of -vervanging
   factureert nooit een spookpiek.
3. Het gat wordt in delen geknipt: bij elke lokale uur- en
   dag/maand-grens die het kruist, bij elke contract-revision-grens en
   (voor dynamische plannen) bij elk tarieftabel-interval.
4. Elk deel wordt gewaardeerd met de tarieven bepaald **bij het begin van
   het deel**: vaste, register- en schedule-plannen gebruiken het
   contracttarief (genormaliseerd naar het eindbedrag incl. btw — btw
   exact één keer toegepast, MWh-prijzen zakken naar kWh); dynamische
   plannen gebruiken de intervalprijs.
5. Het aandeel van elk kanaal-verschil van het deel (verstreken seconden
   over het gat) wordt vermenigvuldigd met het tarief en landt in de
   open **uur-, dag- en maand-bakken** tegelijk — de drie ringen spreken
   elkaar nooit tegen.
6. Sluit een periode af, dan worden de bedragen in het ringrecord
   bewaard (levering €, teruglevering €, gas €) en noteert de
   auxiliary-laag de dekking, de valuta en de opbouw van doorlopende
   kostenposten. Een nieuwe periode neemt zijn startwaarden uit het
   bewaarde record, zodat bedragen doorlopen over herstarts.
7. Bedragen krijgen de markering **estimated** wanneer de verdeling
   binnen het gat onbekend is (een gat langer dan twee minuten wordt
   evenredig over verstreken seconden verdeeld) of wanneer een
   terugvalprijs insprong.

De ringen bewaren **bedragen, nooit prijzen**: de €/kWh-kolommen van de
tabellen worden achterwaarts berekend (bedrag ÷ kWh) voor weergave.

Het contract bepaalt de prijzen van de ringen — de bewaarde bedragen
achter Show RingFile, de grafieken, de editor en het all-in-totaal. Drie
dingen blijven op de **Tariffs**-instellingen staan: de dynamische
terugvalprijzen hierboven, de **Netw.**-kolom van de ring (het
maandbedrag netkosten uitgesplitst: volledig per maand, een dertigste
per dag, een dertigste van een dag per uur) en de live `Cost kWh`-regel
van het TFT-paneel.

## 6. Kostenposten en het all-in-bedrag

Naast de tarieven kan een revision kostenposten dragen
(`[Charge.<id>]`):

- **unit** — een kostenpost of credit per kWh/m³ die bovenop de
  hoeveelheid van het kanaal komt.
- **recurring** — een vast bedrag per periode (netkosten is het
  klassieke voorbeeld), uitgesplitst over de periode: op verstreken tijd,
  op kalenderdagen of op volledige factuurperioden. De perioden zijn
  lokale kalenderdagen, -maanden en -jaren.
- **levy** — een heffing in procenten over een belast tussensom.
- **adjustment** — een factuurpost (korting, vooruitbetaling); die hoort
  bij de factuur en blijft buiten de lopende totalen.

Categorieën noemen wat een regel is: variabele levering, vaste levering,
net, belasting, terugleververgoeding, credit of factuurcorrectie.
Perioden zijn dag, maand, jaar of factuur.

Het **all-in-bedrag** van een periode volgt één formule:

**all-in = Levering − Teruglevering + Gas + de kostenposten-opbouw**

(de uitgesplitste doorlopende kostenposten van het contract; het legacy
maandbedrag netkosten wanneer geen contract draait). De Costs-weergave
van de grafieken toont het naast de afgeleide tarieven: het effectieve
leveringstarief (levering ÷ bruto geleverde kWh), het all-in
elektriciteitstarief (all-in ÷ bruto geleverde kWh) en het effectieve
gastarief (gas ÷ m³).

## 7. Revisions

Een revision is één gedateerde tariefset: `effectiveFrom` plus de drie
planverwijzingen en de lijst kostenposten. Het apparaat waardeert altijd
met de revision waarvan `effectiveFrom` het laatste tijdstip is op het
moment zelf of daarvoor — een revision zonder `effectiveFrom` geldt vanaf
het begin der tijden.

- Een revision in de toekomst toont als *(scheduled)* en neemt op zijn
  tijdstip vanzelf de taken over.
- Vervallen revisions blijven in het document: de geschiedenis die ermee
  gewaardeerd is, blijft verklaarbaar.
- `effectiveFrom` is een lokale tijd ("YYYY-MM-DD HH:mm") in de
  factuurtijdzone; een dubbelzinnige lokale tijd in de herfst (het uur
  dat herhaald wordt) heeft `effectiveOffsetMinutes` nodig; een lokale
  tijd die in de lente niet bestaat (zomertijd) wordt geweigerd.

## 8. Het INI-document (geavanceerd bewerken)

Het documentvak bevat het volledige document. Secties en hun sleutels:

### [Contract]

- `schemaVersion = 1` (vereist)
- `contractName` — vrije tekst
- `contractCurrency` — ISO-code, `EUR` standaard
- `billingTimeZone` — vrije tekst (de tijdzone van de klok van het
  apparaat is de factuurtijdzone)
- `defaultVatPercent` — het btw-percentage dat retailtarieven bovenop
  krijgen
- `currencyDecimals` — decimalen van de valuta (standaard 2)
- `roundingStage` — `perLine` of `invoiceTotal`
- `roundingMode` — `halfUp` of `halfEven`
- `invoicePeriod`, `invoiceAnchor` — vrije tekst

### [Revision.<id>]

- `effectiveFrom` — "YYYY-MM-DD HH:mm" (+ optioneel
  `effectiveOffsetMinutes`)
- `importPlan`, `exportPlan`, `gasPlan` — plan-id's
- `chargeIds` — maximaal acht kostenpost-id's

### [Plan.<id>]

- `channel` — `import`, `export` of `gas`
- `pricingMode` — `fixed`, `register`, `schedule` of `dynamic`
- `rateId` — het één tarief (vaste modus)
- `registerIds` — de registers (register-modus)
- `scheduleIds` — de tijd-afhankelijke regels (schedule-modus)
- `settlementIntervalMinutes`, `intervalAnchor`,
  `sourceIntervalMapping` — alleen dynamische modus
- `gasBillingUnit` (`kwh`, `mwh`, `m3`, `therm`), `gasDayStartHour`
  (0..23), `gasVolumeCorrectionFactor` (0.0001..10),
  `gasEnergyPerCorrectedM3` (0.0001..1000) — gasplan
- `missingPricePolicy` — `pending` (bedrag in behandeling houden) of
  `fallback` (met `fallbackUnitRate`, gemarkeerd estimated)
- `missingMeasurementPolicy` — `pending` of `fallback`

### [Rate.<id>]

- `unitRate` — de prijs (−10000..10000)
- `rateUnit` — `kwh`, `mwh`, `m3` of `therm` (MWh-prijzen zakken naar
  kWh; de gaseenheid houdt zijn eigen schaal)
- `priceBasis` — `market`, `retail` of `finalGross`:
  - `finalGross` — het getal **is** het eindtarief waarvoor betaald wordt
    (wat de basic setup schrijft);
  - `retail` — een tussensom zonder belasting: btw wordt erbovenop
    opgeteld tenzij `taxTreatment = gross` of de btw al inbegrepen is;
  - `market` — geweigerd door deze firmware-versie voor elk actief plan.
- `taxTreatment` — `add`, `gross`, `zeroRated` of `exempt`
- `includedComponents` — `markup`, `network`, `energyTax`, `vat` (deze
  firmware handelt alleen de `vat`-bit af)
- `vatPercentOverride`, `includedVatPercent`
- `rateFloor`, `rateCap` met `capStage` (`index`, `retailSubtotal` of
  `finalGross`) — het stadium waar de onder-/bovengrens ingrijpt
- `indexMultiplier`, `indexOffset` — geweigerd (geïndexeerde prijzen
  worden nog niet ondersteund)

### [Register.<id>]

- `registerId` — de OBIS-code: importplan accepteert `1-0:1.8.1` en
  `1-0:1.8.2`, exportplan `1-0:2.8.1` en `1-0:2.8.2`, gasplan
  `0-1:24.2.1`
- `rateId` — het tarief dat dit register bepaalt

### [Schedule.<id>] (tijd-afhankelijke regels)

- `rateId` — het tarief zolang de regel loopt
- `weekdays` — een lijst van `mon,tue,wed,thu,fri,sat,sun`
- `localStartTime`, `localEndTime` — "HH:MM", begin inbegrepen, eind
  uitgesloten; het eind mag over middernacht heen lopen
- `holidayCalendar`, `holidayMode` — feestdagregels worden geweigerd
  door deze firmware-versie (`holidayMode` moet 0 zijn)
- `rulePriority` — hoger wint; overlaps met gelijke prioriteit zijn
  fouten

### [Charge.<id>]

- `chargeName`, `category`, `channel`
- `basis` — `unit`, `recurring`, `levy` of `adjustment`
- `amount` — met teken (+ verhoogt, − verlaagt)
- `unit` — de eenheid van de hoeveelheid (unit-kostenposten)
- `period` — `dag`, `maand`, `jaar` of `factuur`
- `proration` — `elapsed`, `calendarDays` of `completePeriods`
- `taxableComponents`, `levyPercent` — levy-regels (heffingen)
- `taxTreatment`, `vatPercentOverride`
- `effectiveFrom`, `effectiveUntil` — gedateerde regels

### [Tier.<id>], [Settlement.<id>], [Demand.<id>]

Deze secties worden gelezen en gecontroleerd (tarieftrappen moeten zonder
gaten of overlaps aan elkaar grenzen; salderen moet uitgezet staan) maar
**deze firmware-versie waardeert ze nog niet**: geen tarieftrappen, geen
salderen, geen terugleververgoedingen en geen piekafname-kosten werken
door in bedragen. Een `nettingMode` boven 0 wordt geweigerd met een
expliciete reden.

### Documentregels

- Commentaren beginnen met `;` en mogen elke tekst dragen.
- Het volledige document wordt gecontroleerd vóórdat iets toegepast wordt
  — één foutieve regel weigert het volledige document met sectie,
  eigenschap en regelnummer, en het actieve contract blijft onaangetast.
- Onbekende vermeldingen van een ondersteunde versie worden bewaard en
  gemarkeerd als inactieve uitbreidingen.
- Grenzen: het bestand is maximaal 16 KiB, een regel 160 tekens, een id
  32 tekens; maximaal 8 revisions, 24 plannen, 40 tarieven, 32 register
  maps, 16 schedules, 16 kostenposten, 8 tarieftrappen, 4 afrekeningen,
  4 piekafname-regels en 8 id's per lijstveld.

## 9. Wat de basic setup schrijft

| Keuze in de basic setup | Document dat het bouwt |
|---|---|
| Contract currency | `[Contract] contractCurrency` |
| Effective from | `[Revision.R1] effectiveFrom` |
| Import: Fixed single rate | `[Plan.ImportFixed]` (pricingMode `fixed`) + `[Rate.ImportRate]` met tarief 1 |
| Import: Fixed dual rate | `[Plan.ImportDual]` (pricingMode `register`) + registers `ImportT1` (`1-0:1.8.1`) en `ImportT2` (`1-0:1.8.2`) + `[Rate.ImportRate1]` / `[Rate.ImportRate2]` |
| Import: Dynamic tariff feed | `[Plan.ImportDynamic]` (pricingMode `dynamic`) — geen tariefvelden |
| Export: No export | geen exportplan in de revision |
| Export: Fixed single rate | `[Plan.ExportFixed]` + `[Rate.ExportRate]` met tarief 1 |
| Export: Fixed dual rate | `[Plan.ExportDual]` + registers `ExportT1` (`1-0:2.8.1`) en `ExportT2` (`1-0:2.8.2`) + beide tarieven |
| Export: Dynamic tariff feed | `[Plan.ExportDynamic]` (pricingMode `dynamic`) |
| Gas: No gas | geen gasplan in de revision |
| Gas: Fixed single rate | `[Plan.GasFixed]` (gasBillingUnit `m3`) + `[Rate.GasRate]` |

Alle tarieven die de basic setup schrijft dragen `rateUnit = kwh` (gas:
`m3`) en `priceBasis = finalGross` — de getallen die je invult zijn de
eindtarieven waarvoor betaald wordt, incl. btw.

## 10. Deze helptekst aanpassen

Het **[Help]**-popup toont `contractHelp_en.md` en `contractHelp_nl.md`
uit de **root van het opslagvolume** zodra die bestanden daar liggen —
upload jouw eigen kopieën via de SMB-share `DSMRLOGGER` om de tekst aan
te passen (herflashen is niet nodig). Zolang het volume geen kopie draagt,
toont het popup de ingebouwde standaard die met de firmware meelevert.