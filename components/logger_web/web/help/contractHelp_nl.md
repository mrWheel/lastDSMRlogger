<!--
fileVersion: [6] - 30-12-2026 - 18:00

Buildnumber: 8
Last update-date: 2026-12-30
-->

# Energiecontract: hoe de logger jouw energie waardeert

Deze uitleg bespreekt de groep **Contract** (Settings → Contract), wat elke
keuze berekent en hoe de keuzes de bedragen sturen die de logger bewaart. De
knop **[Help]** van die groep opent deze uitleg.

## 1. Wat het contract is

Het energiecontract is één document, `energyContract.ini`, in de root van
het opslagvolume van de logger. Het bevat **alle vaste prijzen en
terugkerende kosten**: de tarieven voor geleverde en teruggeleverde
elektriciteit, het gastarief, de vaste kostenposten en de valuta. De
**Tariffs**-instellingen bevatten alleen de schakelaar **Dynamic Tariffs**.

- **Installed: yes (pricing runs on it)**: het contract waardeert je
  metingen.
- **Installed: no**: alleen de dynamische tarieffeed kan prijzen, als
  **Dynamic Tariffs** aanstaat. Al het andere is ongeprijsd, telt nooit als
  nul euro, en er worden geen vaste kosten opgebouwd.

Een contract opslaan herberekent nooit opgeslagen bedragen. Het geldt voor
wat de logger na het opslaan waardeert.

### Welke prijs geldt

Er is altijd een prijs. De logger kijkt apart naar levering, teruglevering en
gas:

1. **Dynamic Tariffs staat aan en de feed heeft een prijs voor dat moment:**
   dan geldt de prijs uit de feed.
2. **In alle andere gevallen:** de prijs uit je contract, van de revisie die
   op dat moment geldt.

Valt de feed weg, of staat Dynamic Tariffs uit, dan neemt je contractprijs het
dus vanzelf over.

Goed om te weten:

- **0 is een prijs**, en een negatieve prijs ook.
- Een feedprijs is de volledige prijs per kWh of m³. De logger telt er geen
  kosten en geen btw bij op.
- Vaste kosten (per dag, maand of jaar) tellen altijd, met of zonder feed.
- Een feed in een andere valuta dan je contract wordt niet gebruikt.

Daarom weigeren **Save** en **Import .ini** een revisie zonder prijs voor
levering, teruglevering of gas. Geen teruglevering of geen gas? Vul dan 0 in.
Kies je **Dynamic tariff feed**, dan vul je ook een **contracttarief** in
(**contract rate**), voor de momenten zonder feedprijs.

Een periode krijgt alleen ⚠ (geen prijs) als er helemaal geen contract was,
het moment vóór je eerste revisie ligt, of het contract zonder deze controle
op de logger is gezet (een ouder contract, of een bestand dat via de
netwerkschijf is gekopieerd). Open zo'n revisie met **Edit**, vul de prijzen
in en sla op. Zijn er meer revisies onvolledig, herstel ze dan een voor een.

## 2. De drie kanalen en de meterregisters

| Kanaal | Registers (OBIS) | Wat stroomt |
|---|---|---|
| Levering (import) | `1-0:1.8.1` (T1) en `1-0:1.8.2` (T2) | kWh die je uit het net nam |
| Teruglevering (export) | `1-0:2.8.1` (T1) en `1-0:2.8.2` (T2) | kWh die je terugleverde (een credit) |
| Gas | `0-1:24.2.1` | m³ gas |

T1 en T2 zijn de twee tarieven van de meter. Bij een dubbel tarief krijgt
elke kWh het tarief van het register waarin hij geteld is; bij een enkel
tarief krijgen beide registers dat tarief.

## 3. Het paneel

### Statusregels

- **Installed**: of de logger een contract heeft waarmee hij waardeert.
- **Active revision**: de revisie die nu geldt.
- **Next change**: de eerstvolgende geplande revisie met haar ingang.
- **Prices now**: de prijs van levering en teruglevering (T1, T2) en gas met
  de bron (contract of dynamic) of **unpriced**, plus de revisie en of er vaste
  kosten zijn ingesteld. Toevoegingen: **fallback rate** (terugvaltarief), **no
  dynamic price now** (de schakelaar staat aan maar de feed prijst dit kanaal
  niet) en **feed currency differs** (de feedprijs wordt geweigerd). Zonder
  ingestelde klok worden geen prijzen getoond.

### Revisies

Een revisie is één gedateerde set prijzen. De tabel toont **ID**, **Effective
from** (ingang), **Effective until** (de ingang van de volgende), **Status**
(**Historical**, **Active**, **Scheduled** of **Removed (no prices)**) en
**Actions**.

- **Add revision**: vul **New revision from** (datum en tijd) in en kies
  **Copy of** (een revisie, of **Nothing (start empty)**). Alleen de allereerste
  revisie mag zonder ingang blijven. Er wordt pas iets opgeslagen als je in de
  editor op **Save** drukt.
- **Edit**: opent de editor voor die revisie.
- **Delete**: vraagt een gesynchroniseerde klok, en een document houdt altijd
  minstens één revisie. Twee soorten kunnen weg: een **Scheduled** revisie
  (heeft nooit gegolden; de revisie ervoor loopt gewoon door) en een
  historische die **minstens een kalenderjaar geleden eindigde**. De periode
  van die laatste blijft als **Removed** staan, zodat geen eerdere revisie
  eroverheen doorloopt; aangrenzende verwijderde perioden worden
  samengevoegd en een verwijderde eerste revisie verdwijnt. De actieve revisie
  en recentere historie kun je niet verwijderen. Definities die alleen die
  revisie gebruikte verdwijnen; opgeslagen bedragen blijven. Download eerst
  het `.ini`-bestand.

### De revisie-editor

- **Effective from**: lokale datum en tijd.
- **Contract default VAT % (all revisions)**: geldt voor elke prijs met **Add
  VAT** die geen eigen percentage heeft.
- **Electricity import plan**, **Electricity export plan** en **Gas plan**
  (hoofdstuk 4), met hun tarieven. Een dynamisch plan heeft één veld: het
  **contracttarief** (eindprijs, inclusief btw).
- Per tarief: de prijs per kWh of per gaseenheid, **VAT** (**VAT included in
  the price**, inclusief btw, of **Add VAT to the price**, btw erbij) en bij het
  laatste **VAT %**.
- Per **Recurring charge** (terugkerende kostenpost): de naam, **Category**
  (**Fixed supply**, **Network**, **Tax or tax credit**, **Feed-in fee**, **Credit**),
  **Amount** (negatief is een credit), **Period** (**Per day**, **Per month**,
  **Per year**), **VAT** (**VAT included in the amount**, **Add VAT to the amount**,
  **Zero rated**, **VAT exempt**), **VAT %** en **Remove charge**. **Add recurring
  charge** voegt een regel toe; een nieuwe regel wordt op kalenderdagen
  verdeeld.
- **Save** controleert en bewaart; **Cancel** laat je wijzigingen vervallen.

Kostenposten per eenheid en andere regels die de editor niet kan tonen worden
genoemd en behouden; wijzig ze met **Import .ini**. Definities die ook door
een andere revisie worden gebruikt, worden vóór een wijziging gekopieerd,
zodat andere revisies gelijk blijven (het contract default VAT % is de
uitzondering). Kies je een ander soort plan, dan ontstaat een nieuw plan:
extra instellingen gaan niet mee (de gasomrekeninstellingen wel). **Save** vraagt om bevestiging als je een al
ingegane revisie wijzigt, een ingang verschuift, een revisie toevoegt die in
het verleden begint of het standaard btw-percentage wijzigt.

### Btw

**VAT included** betekent dat het ingevulde getal is wat je betaalt. Bij **Add
VAT** wordt het percentage van die regel opgeteld of, als dat leeg is, het
standaardpercentage van het contract. Prijzen uit de dynamische feed en
contracttarieven van een dynamisch plan zijn al inclusief btw.

### Knoppen voor het document

- **Validate**: controleert de geopende editor, of anders het opgeslagen
  document, zonder op te slaan.
- **Import .ini**: vervangt het hele document na controle en bevestiging. Er
  mogen alleen revisies ontbreken die **Delete** zou accepteren, en een al
  ingegane revisie mag niet naar de toekomst worden verplaatst.
- **Download .ini**: downloadt het opgeslagen document als
  `energyContract.ini`.

Opslaan wordt geweigerd als intussen een andere pagina heeft opgeslagen; open
de revisie dan opnieuw.

### Geïmporteerd contract

Bij de eerste start van firmware met contractprijzen worden de vroegere
prijs- en netkosteninstellingen het contract (zodra de klok is ingesteld; er
gebeurt niets als ze allemaal nul waren). Rekende een contract dat al op het
apparaat stond anders, dan toont de groep **Imported contract** met de
verschillen. Dat oude contract wordt pas gebruikt na **Accept imported
contract**; **Keep current prices** wijst het af. **Download imported .ini**
bewaart het. Na beide keuzes blijft het bestand op het volume staan als
`energyContract.original.ini`. Kon de migratie niet worden opgeslagen, dan
meldt de groep dat en probeert het apparaat het na een herstart opnieuw.

## 4. De plankeuzes

### Elektriciteit: levering en teruglevering

| Keuze | Bedrag |
|---|---|
| Fixed single rate | (ΔT1 + ΔT2) × tarief |
| Fixed dual rate (T1 + T2) | ΔT1 × tarief T1 + ΔT2 × tarief T2; beide tarieven zijn nodig |
| Dynamic tariff feed | De feedprijs; zonder feedprijs het contracttarief |
| Advanced plan (kept as it is) | Getoond voor een plan dat de editor niet kan bewerken, zoals tijdafhankelijke regels |

Bij teruglevering is het bedrag een credit (het wordt afgetrokken); een
negatief terugleveringstarief maakt er een kostenpost van.

### Gas

| Keuze | Bedrag |
|---|---|
| Fixed single rate | Δm³ × tarief (met de omrekening van hoofdstuk 7) |
| Dynamic tariff feed | Δm³ × de gasprijs uit de feed; zonder die prijs het contracttarief |
| Advanced plan (kept as it is) | Getoond voor een plan dat de editor niet kan bewerken |

**Choose a plan** (kies een plan) verschijnt alleen bij een revisie die er nog
geen heeft. De feed wordt alleen gebruikt als **Dynamic Tariffs** aanstaat.

## 5. Hoe metingen bedragen worden

1. Elk geaccepteerd telegram geeft de meterstanden. Het verschil met de
   vorige meting is het verbruik. Een teller die daalt of onwaarschijnlijk
   springt verschuift alleen het uitgangspunt.
2. Dat verbruik wordt gesplitst op elk lokaal uur, bij elke prijswijziging in
   het contract (ingang van een revisie, een gedateerde kostenpost of een
   grens van een tijdregel) en op de grenzen van dynamische intervallen, naar
   verhouding van de verstreken tijd.
3. Elk deel wordt gewaardeerd met de prijs aan het begin ervan en opgeteld
   bij de uur-, dag- en maandregels.
4. Een deel zonder prijs telt geen geld mee en markeert de periode met ⚠. Een
   periode waarin de feed is gebruikt krijgt ⚡.
5. Een gasmeting komt na het meetmoment binnen. Het bedrag wordt op het
   meetmoment geboekt en de gasstand van een inmiddels afgesloten periode
   wordt mee bijgewerkt.

### Na een herstart of stroomuitval

De logger onthoudt tot welke meterstand hij heeft gerekend. Bij de eerste
meting na een herstart rekent hij alles af wat sindsdien is verbruikt:
gelijkmatig verdeeld over de tijd dat hij uit stond, met de feedprijs waar een
opgeslagen feed die tijd dekt en anders met de contractprijs van toen. Gemiste
uren en dagen krijgen hun regels. Deze bedragen zijn schattingen en zijn zo
gemarkeerd. Niets wordt dubbel geteld.

Dit gebeurt niet bij de eerste start van deze firmware, na het wisselen tussen
live- en testdata, na een metervervanging of als een teller onwaarschijnlijk
is versprongen. Valt de stroom precies tijdens het opslaan weg, dan kan dat
stuk zonder bedrag blijven.

De regels bewaren **bedragen, nooit prijzen**: de €/kWh- en €/m³-kolommen
worden teruggerekend (bedrag ÷ hoeveelheid). Opgeslagen bedragen veranderen
alleen door je eigen acties, zoals bewerken in de weergave **Edit** (waar
**Add Tariffs** regels zonder bedragen vult met de contractprijzen van nu) of
het importeren van gegevens.

### Vaste kosten en het totaal

De kolom **Fixed costs** bevat de in de periode opgebouwde terugkerende
kosten, ook als er geen telegrammen binnenkomen; de lopende periode toont het
bedrag tot nu. Daarvoor zijn een ingestelde klok en een geïnstalleerd
contract nodig. Wat al is opgebouwd wordt na een contractwijziging niet
herberekend.

Bij kalenderdagen krijgt elke lokale dag van een maand hetzelfde deel, ook
dagen van 23 en 25 uur. Voorbeeld: een maandbedrag van 75,00 van 1 tot en met
7 januari en van 44,08 van 8 tot en met 31 januari geeft 51,06 voor januari.

**Totaal = Levering − Teruglevering + Gas + Vaste kosten**

## 6. Revisies en tijd

De logger gebruikt de revisie met de laatste ingang op of vóór het moment.
Een revisie zonder ingang geldt vanaf het begin. Een geplande revisie neemt
vanzelf over. Ingangen zijn lokale tijden van de logger. Een tijd die niet
bestaat (voorjaar) wordt geweigerd; een herhaalde najaarstijd wordt geweigerd
tenzij de `.ini` `effectiveOffsetMinutes` geeft.

## 7. Het INI-document (geavanceerd)

Download het document, bewerk het en importeer het. De logger schrijft het
bestand bij opslaan opnieuw: commentaar gaat verloren.

### Opmaak

- Regels met `[Sectie]` en `sleutel = waarde`. `;` begint commentaar, ook
  achter een waarde, maar niet achter een sectiekop.
- Sectienamen, sleutels en woordwaarden zijn niet hoofdlettergevoelig; id's
  wel.
- Een id bestaat uit letters, cijfers, `_`, `-` of `.`, maximaal 31 tekens.
- Getallen gebruiken een decimale punt.
- Maximaal 16 KiB, 160 tekens per regel, 128 secties en 32 sleutels per
  sectie; maximaal 8 revisies, 24 plannen, 40 tarieven, 32 registers, 16
  tijdregels, 16 kostenposten, 8 trappen, 4 afrekeningen, 4 piekregels en 8
  id's per lijst.
- Eén foute regel weigert het hele document met sectie en reden; het contract
  in gebruik blijft.
- Onbekende sleutels en secties worden bewaard maar doen niets (maximaal 64,
  sleutel en waarde maximaal 47 tekens).

### [Contract]

- `schemaVersion = 1`
- `contractName` (maximaal 63 tekens)
- `contractCurrency`: drie letters, standaard `EUR`
- `defaultVatPercent`: 0..100
- Geaccepteerd maar zonder effect op bedragen: `billingTimeZone` (de tijdzone
  van de logger geldt), `currencyDecimals` (0..6), `roundingStage`
  (`perLine`, `invoiceTotal`), `roundingMode` (`halfUp`, `halfEven`),
  `invoicePeriod`, `invoiceAnchor`

### [Revision.<id>]

Er is minstens één revisie nodig, en geen twee mogen op hetzelfde moment
ingaan.

- `effectiveFrom`: `YYYY-MM-DD HH:mm`
- `effectiveOffsetMinutes`: UTC-verschuiving, -720..840
- `importPlan`, `exportPlan`, `gasPlan`: plan-id's, alle drie nodig om op te slaan
- `chargeIds`: maximaal acht kostenpost-id's, met komma's
- `removed = true`: een verwijderde periode; zonder plannen en kostenposten

### [Plan.<id>]

- `channel`: `import` (standaard), `export` of `gas`
- `pricingMode`: `fixed` (standaard), `register`, `schedule` of `dynamic`
- `rateId`: het tarief (`fixed`)
- `registerIds`: register-id's (`register`)
- `scheduleIds`: tijdregel-id's (`schedule`)
- `missingPricePolicy`: `pending` (standaard, blijft ongeprijsd) of
  `fallback`, met `fallbackUnitRate` (-1000..1000, eindprijs per kWh of
  gaseenheid). Gebruikt door `dynamic`- en `schedule`-plannen; zulke bedragen
  gelden als geschat. Een `dynamic`-plan heeft beide nodig om op te slaan; een
  `schedule`-plan ook, tenzij de regels de hele week dekken.
- Gas: `gasBillingUnit` (`kwh` standaard, `mwh`, `m3`, `therm`). Een gasplan
  per m³ moet `gasBillingUnit = m3` vermelden. Elke andere eenheid vraagt
  `gasEnergyPerCorrectedM3` (0.0001..1000, eenheden per m³).
  `gasVolumeCorrectionFactor` (0.0001..10) vermenigvuldigt de gemeten m³.
- Geaccepteerd maar zonder effect: `settlementIntervalMinutes` (0..1440,
  alleen toegestaan bij `dynamic`), `intervalAnchor`,
  `sourceIntervalMapping`, `gasDayStartHour` (0..23),
  `missingMeasurementPolicy` (`pending`, `fallback`)

### [Rate.<id>]

- `unitRate`: -10000..10000. Verplicht: een tarief zonder wordt geweigerd.
- `rateUnit`: `kwh` (standaard), `mwh`, `m3` of `therm`. Elektriciteit
  gebruikt `kwh` of `mwh`; een gastarief moet bij de gaseenheid passen (`kwh`
  en `mwh` worden in elkaar omgerekend), anders blijft gas ongeprijsd.
- `priceBasis`: **verplicht** voor een tarief dat in gebruik is.
  - `finalGross`: het getal is wat je betaalt; de btw-sleutels tellen niet.
  - `retail`: exclusief btw; btw komt erbij als `taxTreatment = add` en
    `includedComponents` geen `vat` noemt.
  - `market` (de standaard): wordt geweigerd.
- `taxTreatment`: `add` (standaard), `gross`, `zeroRated` of `exempt`
- `vatPercentOverride`: 0..100, in plaats van het standaardpercentage. Een
  `retail`-tarief met `add` vraagt dit of `defaultVatPercent`.
- `includedComponents`: uit `markup,network,energyTax,vat` (zonder spaties).
  Kostenposten per eenheid van categorie `variableSupply`, `network` of `tax`
  worden overgeslagen als `markup`, `network` of `energyTax` genoemd is.
- `rateFloor`, `rateCap` (-1000..1000), toegepast bij `capStage`: `index`
  (standaard, op `unitRate`), `retailSubtotal` (vóór btw, alleen `retail`) of
  `finalGross`. Een ondergrens boven nul vraagt ook een bovengrens, en de
  ondergrens mag niet boven de bovengrens liggen.
- `includedVatPercent`, `priceSource`: geen effect
- `indexMultiplier`, `indexOffset`: geweigerd bij een tarief in gebruik

### [Register.<id>]

- `registerId`: `1-0:1.8.1` of `1-0:1.8.2` voor levering, `1-0:2.8.1` of
  `1-0:2.8.2` voor teruglevering, `0-1:24.2.1` voor gas
- `rateId`: het tarief van dit register. Alle tarieven van één plan hebben
  dezelfde `rateUnit`.

### [Schedule.<id>] (tijdafhankelijke regels)

- `rateId`, `localStartTime` en `localEndTime` (`HH:MM`, begin telt mee, eind
  niet; het eind mag over middernacht liggen; gelijke tijden dekken niets)
- `weekdays`: uit `mon,tue,wed,thu,fri,sat,sun`, zonder spaties. Zonder deze
  sleutel geldt de regel nooit. De dag die telt is die van het gewaardeerde
  moment, ook na middernacht.
- `rulePriority`: 0..65535, hoger wint; overlappende regels van één plan
  vragen verschillende prioriteiten
- `holidayMode` moet 0 zijn bij een plan in gebruik; `holidayCalendar` heeft
  geen effect

Buiten alle regels geldt het terugvaltarief, anders is de tijd ongeprijsd.

### [Charge.<id>]

- `basis`: `unit` (standaard), `recurring`, `levy` of `adjustment`. Alleen
  `unit` en `recurring` komen in bedragen; `levy` en `adjustment` worden
  gecontroleerd maar niet gewaardeerd.
- `amount`: -1000000..1000000; positief verhoogt wat je betaalt, negatief is
  een credit
- `channel`: `import` (standaard), `export` of `gas`
- `taxTreatment`: `add` (**standaard**), `gross`, `zeroRated` of `exempt`;
  alleen `add` telt btw op, en dan is `vatPercentOverride` of
  `defaultVatPercent` verplicht
- `chargeName`, `category`: `variableSupply` (standaard), `fixedSupply`,
  `network`, `tax`, `exportFee`, `credit`, `invoiceAdjustment`
- `effectiveFrom`, `effectiveUntil`: `YYYY-MM-DD HH:mm`
- **Kostenposten per eenheid** (`unit`) gelden per eenheid en zitten in het
  leverings-, terugleverings- of gasbedrag: `kwh` (standaard) of `mwh` voor
  elektriciteit; voor gas `m3` of `therm`, gelijk aan de gaseenheid van het
  plan. Bij teruglevering verlaagt een positieve post de credit. Ze komen niet
  bovenop feedprijzen.
- **Terugkerende kosten** (`recurring`) lopen zolang de geldende revisie ze
  noemt. `period`: `day` (standaard), `month`, `year` of `invoice` (`invoice`
  telt niet mee). `proration`: `elapsed` (standaard, naar tijd),
  `calendarDays` of `completePeriods` (alleen hele perioden).
- Heffingsregels (`levy`) vragen `taxableComponents` en `levyPercent`
  (0..100).

### [Tier.<id>], [Settlement.<id>], [Demand.<id>]

Gecontroleerd maar **niet gewaardeerd**: geen tarieftrappen, geen salderen,
geen terugleverkosten uit afrekenregels en geen piekkosten komen in een
bedrag. Trappen vragen een `tierRate`, beginnen bij 0, sluiten zonder gaten
aan en eindigen open. Een `nettingMode` anders dan 0 wordt geweigerd.

## 8. Bestanden en andere wegen

- `energyContract.ini`: het document; `energyContract.ini.bak`: het vorige.
- `contract.state`, `pricing.aux`, `fixed.state`, `baseline.state`: administratie van de
  prijsberekening.
- `energyContract.imported.ini` of `energyContract.original.ini`: het bij de
  migratie apart gezette contract; `premigration-settings.ini`: de vroegere
  prijsinstellingen.

Het telnet-commando `contract load [file]` leest een document van het volume;
ook daarbij mogen alleen revisies vervallen die **Delete** zou accepteren. Een
bestand dat je via de SMB-share over `energyContract.ini` kopieert wordt
daarop niet gecontroleerd en pas bij de volgende herstart gelezen.
