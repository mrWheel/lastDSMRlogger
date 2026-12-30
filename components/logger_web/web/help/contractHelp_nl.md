<!--
fileVersion: [4] - 28-12-2026 - 09:25

Buildnumber: 6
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
- **Installed: no** — alleen de dynamische tarieffeed kan prijzen (als
  **Dynamic Tariffs** aanstaat). Al het andere blijft ongeprijsd en telt
  nooit als nul euro.

Het contract is de enige plaats voor vaste prijzen en terugkerende kosten.
De vroegere prijs- en netkostenvelden van de **Tariffs**-instellingen zijn
vervallen: bij de eerste start met deze firmware zijn ze in het contract
omgezet. Verschilde een contract dat al op het apparaat stond daarvan, dan
toont dit paneel **Imported contract**: dat wordt pas gebruikt na **Accept
imported contract**; **Keep current prices** wijst het af. Het bestand
blijft in beide gevallen bewaard.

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
- `pricing.aux` — dekking per periode, de prijsmarkeringen (geschat,
  ongeprijsd, dynamisch) en de valuta.
- `fixed.state` — de in de lopende perioden opgebouwde vaste kosten.

### Welke prijs geldt

Per kanaal: een prijs uit de dynamische feed als **Dynamic Tariffs** aanstaat
en de feed het moment dekt, anders het tarief van de actieve revisie, anders
**ongeprijsd**. Een feedprijs van nul of lager is een prijs. Feedprijzen zijn
eindbedragen: het contract telt er niets bij op. Staat de schakelaar uit, dan
wordt de feed genegeerd. Terugkerende kosten gelden in beide gevallen.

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
- **Next change** — de eerstvolgende geplande revisie.
- **Prices now** — de prijs per kanaal met de bron (contract, dynamisch
  of zonder prijs).

### Revisies

De tabel toont alle revisies met ID, **Effective from** (ingangsmoment),
**Effective until** (start van de volgende) en status: *Historical*,
*Active*, *Scheduled* of *Removed (no prices)*.

- **Add revision** — vul in wanneer de revisie ingaat en kies welke revisie
  je kopieert. Er wordt pas iets opgeslagen als je in de editor op **Save**
  drukt.
- **Edit** — wijzig de ingang, het import-, export- en gasplan met de
  tarieven en de terugkerende kosten van die revisie. Definities die ook door
  andere revisies worden gebruikt, worden eerst gekopieerd, zodat die niet
  veranderen. Opgeslagen bedragen worden nooit herberekend; voeg voor een
  prijswijziging vanaf een datum een revisie toe.
- **Delete** — twee soorten revisies kunnen weg, met een gesynchroniseerde
  klok: een **Scheduled** revisie (heeft nooit gegolden; ze verdwijnt en de
  revisie ervoor loopt gewoon door) en een historische die **minstens een
  kalenderjaar geleden eindigde** (de periode blijft als *Removed* staan, zodat
  geen eerdere revisie eroverheen doorloopt). De actieve revisie en recentere
  historie blijven. Definities die alleen die revisie gebruikte verdwijnen;
  opgeslagen bedragen blijven. Download eerst het `.ini`-bestand.

### Btw

Elk tarief en elke terugkerende kostenpost is **inclusief btw** (VAT
included) of **exclusief** (Add VAT). Bij **Add VAT** wordt het percentage
van die regel opgeteld of, als dat leeg is, het **contract default VAT %**,
dat voor alle revisies geldt. Prijzen uit de dynamische feed en
terugvaltarieven zijn al inclusief btw.

### Knoppen voor het document

- **Validate** — controleert de geopende revisie, of anders het opgeslagen
  document, zonder op te slaan.
- **Import .ini** — vervangt het hele document na controle en bevestiging. Er
  mogen alleen revisies ontbreken die **Delete** zou accepteren; een revisie die
  al is ingegaan mag niet naar de toekomst worden verplaatst.
- **Download .ini** — bewaart het opgeslagen document als
  `energyContract.ini`.

Als intussen een andere pagina heeft opgeslagen, wordt je opslag geweigerd;
sluit de editor en open de revisie opnieuw.

## 4. De plan-keuzelijsten en wat elke keuze berekent

### Leveringsplan elektriciteit (import)

| Keuze | Wat het betekent | Hoe het leveringsbedrag wordt berekend |
|---|---|---|
| Fixed single rate | Eén tarief voor het hele kanaal | Levering € = (ΔT1 + ΔT2) × tarief 1 — elke geleverde kWh, welk register hij ook doorliep |
| Fixed dual rate (T1 + T2) | Eén tarief per register | Levering € = ΔT1 × tarief 1 + ΔT2 × tarief 2 — tarief 1 hoort bij `1-0:1.8.1`, tarief 2 bij `1-0:1.8.2` |
| Dynamic tariff feed | De tarieftabel bepaalt de prijs van het kanaal | Elk gewaardeerd deel neemt de leverprijs van het tarieftabel-interval dat op dat moment actief is; een deel dat de tabel niet dekt gebruikt het terugvaltarief van het plan en blijft zonder zo'n tarief ongeprijsd |

### Terugleveringsplan elektriciteit (export)

| Keuze | Wat het betekent | Hoe het terugleverbedrag wordt berekend |
|---|---|---|
| No export | Het kanaal heeft geen prijs | Teruggeleverde kWh verdienen geen credit; de periode wordt als ongeprijsd gemarkeerd (⚠) |
| Fixed single rate | Eén tarief voor het hele kanaal | Teruglevering € = (ΔErT1 + ΔErT2) × tarief 1 — een credit; een negatief tarief maakt er een kostenpost van |
| Fixed dual rate (T1 + T2) | Eén tarief per register | Teruglevering € = ΔErT1 × tarief 1 + ΔErT2 × tarief 2 |
| Dynamic tariff feed | De tarieftabel bepaalt de prijs van het kanaal | Elk gewaardeerd deel neemt de terugleverprijs van het actieve interval; niet-gedekte delen gebruiken het terugvaltarief van het plan en blijven anders ongeprijsd |

### Gasplan

| Keuze | Wat het betekent | Hoe het gasbedrag wordt berekend |
|---|---|---|
| No gas | Het kanaal heeft geen prijs | Geen gasbedrag; een periode met gasverbruik wordt als ongeprijsd gemarkeerd (⚠) |
| Fixed single rate (per m³) | Eén tarief per kubieke meter | Gas € = Δm³ × tarief — het volledige document kan een volumecorrectiefactor en een conversie naar een andere eenheid toevoegen |
| Dynamic tariff feed | De tarieftabel bepaalt de prijs van het kanaal | Gas € = Δm³ × de gasprijs van het actieve interval |

De feed wordt alleen gebruikt als **Dynamic Tariffs** aanstaat, en dan ook
voor kanalen met een vast tarief. Zonder prijs telt het bedrag niet mee en
wordt de periode als ongeprijsd gemarkeerd.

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

Een gasmeting komt enige tijd na het meetmoment binnen. Het bedrag wordt op
het meetmoment geboekt en de gasstand van een inmiddels afgesloten periode
wordt mee bijgewerkt, zodat m³ en euro's in dezelfde regel staan.

De ringen bewaren **bedragen, nooit prijzen**: de €/kWh-kolommen van de
tabellen worden achterwaarts berekend (bedrag ÷ kWh) voor weergave.

Het contract bepaalt de prijzen van de ringen — de bewaarde bedragen
achter Show RingFile, de grafieken, de editor, het all-in-totaal en de
**Fixed costs**-kolom, met de over de periode opgebouwde terugkerende kosten,
ook als er geen telegrammen binnenkomen. Verdeling op kalenderdagen geeft elke
lokale dag hetzelfde deel (ook dagen van 23 en 25 uur): 75,00 per maand over 7
dagen en 44,08 over 24 dagen van januari is 51,06. Een regel met ⚠ heeft
verbruik zonder prijs; bedragen worden nooit herberekend.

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

(de voor de periode opgebouwde terugkerende kosten). De Costs-weergave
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
- Vervallen revisions blijven, tot je ze verwijdert, in het document: de geschiedenis die ermee
  gewaardeerd is, blijft verklaarbaar.
- `effectiveFrom` is een lokale tijd ("YYYY-MM-DD HH:mm") in de
  factuurtijdzone; een dubbelzinnige lokale tijd in de herfst (het uur
  dat herhaald wordt) heeft `effectiveOffsetMinutes` nodig; een lokale
  tijd die in de lente niet bestaat (zomertijd) wordt geweigerd.

## 8. Het INI-document (geavanceerd bewerken)

Het `.ini`-bestand bevat het volledige document (downloaden, bewerken,
importeren). Secties en hun sleutels:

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
    (wat de editor schrijft bij VAT included);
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

## 9. Deze helptekst aanpassen

Het **[Help]**-popup toont `contractHelp_en.md` en `contractHelp_nl.md`
uit de **root van het opslagvolume** zodra die bestanden daar liggen —
upload jouw eigen kopieën via de SMB-share `DSMRLOGGER` om de tekst aan
te passen (herflashen is niet nodig). Zolang het volume geen kopie draagt,
toont het popup de ingebouwde standaard die met de firmware meelevert. Een kopie die gelijk is aan een tekst van
eerdere firmware wordt genegeerd.
