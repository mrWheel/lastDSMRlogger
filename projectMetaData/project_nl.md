<!--
fileVersion: [2] - 10-12-2026 - 13:54
Buildnumber: 1
Last update-date: 2026-12-10
-->
# lastDSMRlogger

## Overzicht

lastDSMRlogger is een complete, zelfstandige P1-slimmemeterlogger voor de
ESP32-S3, gebouwd voor het TFT LCD Display EC11 en het 
<a href="https://willem.aandewiel.nl/index.php/2026/05/19/tft-lcd-display-ec11-piggy-back-board/" target="_blank" rel="noopener">Piggyback Board</a>. De logger
leest de telegrammen die Slimme Meter's op hun
P1-poort uitstuurt, valideert en decodeert ze met de parserDSMR-bibliotheek
(framering, CRC-controle, land- en protocolprofielen, OBIS-veld decoding en
M-Bus-submeterinterpretatie)
en maakt elk resultaat beschikbaar op het lokale netwerk en op het eigen
TFT-scherm van het apparaat — zonder cloudaccount, zonder externe dienst,
zonder vendor lock-in.

Het project is gemaakt om energiebewuste huishoudens en `makers` een
kleine, leesbare en volledig gedocumenteerde logger te geven die de
praktische vragen rond een P1-meter beantwoordt: wat er nu door mijn
aansluiting loopt, wat het deze maand heeft gekost, en of ik de historie
lokaal in een betrouwbaar formaat kan bewaren. Het toont live
vermogensbalken per fase op het paneel en in de browser, bewaart
cumulatieve tellers per uur, dag en maand op een eigen LittleFS-volume, en
waardeert elke periode met handmatige tariefprijzen of met een dynamisch
prijschema dat uw eigen leverancierintegratie aanlevert.

De belangrijkste kenmerken: 
- een single-page webapplicatie
waarbij je vrijwel alles van het apparaat kunt opvragen en instellen:
telegrammen, live vermogen per fase, opgeslagen periodes, grafieken,
tarieven, status en instellingen, inclusief een Bewerk-weergave die
bewaarde perioden transactioneel herstel; 
- een
telnetconsole voor diagnostiek, csv-import/-export,
instellingen-ini-export/-import en volumebeheer; 
- een lees/schrijf-SMB-share
van het opslagvolume; 
- MQTT-publicatie van het laatste telegram plus een
QoS 1-subscriptie voor dynamische tariefschema's; 
- TFT-schermen op
het apparaat zelf (vermogensbalken, import/export per kanaal met actieve
prijzen en systeeminformatie), volledig te bedienen met de roterende
encoder van het board. Telegrammen blijven in RAM bewaard, worden
met eerlijke ontvangststatistieken geteld en byte-for-byte doorgegeven op
de UART0-TX-pin voor een tweede ontvanger.

De doelgroep is de huiseigenaar met een P1-meter die lokaal inzicht en
historie wil, en de ontwikkelaar die een uitgewerkt voorbeeld wil van een
degelijke ingebedde toepassing: geversioneerde instellingen met migratie,
idempotente Wi-Fi-herstel, controle-slots per kanaal, duurzame
journal-gebaseerde ringbewerkingen, een begrensde tariefvalideerder en
hostmatige Python-publishers voor echte (EnergyZero) en willekeurige
testprijzen.

Technisch is het apparaat een ESP32-S3 (8 MB flash, 8 MB octale PSRAM) op
het EC11-piggybackboard (ST7789 TFT, roterende encoder, knoppen). De meter
hangt aan de vaste UART0-pinnen (RX GPIO44, TX GPIO43); de polariteit van beide lijnen is in te stellen in "Non-Inverting" of "Inverting". De
meterstore bewaart drie ringbestanden (49 uur, 32 dagen, 25 maanden).

De firmware draait op elk ESP32-S3 N8R8-bord. Voor de beste gebruikservaring gebruik je het <a href="https://willem.aandewiel.nl/index.php/2026/05/19/tft-lcd-display-ec11-piggy-back-board/" target="_blank" rel="noopener">Piggyback Board</a> met een TFT-lcd met draaiknop (rotary encoder).

## Kenmerken

- P1-ontvangst via <a href="https://github.com/mrWheel/parserDSMR" target="_blank" rel="noopener">parserDSMR</a> met CRC- en profielvalidatie per frame, eerlijke tellers en UART0-TX-forwarding
- Single-page webapp waarmee van alles opgevraagd en ingesteld kan worden, inclusief transactionele historieditor
- Meter-rings op LittleFS (49 uur / 32 dagen / 25 maanden) met csv-import/-export en SMB-share
- Dynamische tarieven via MQTT (retained QoS 1) of HTTP POST, met tijdsgewogen uur-/dag-/maandgemiddelden
- Live vermogen op het TFT-paneel, bediend met de roterende encoder, en in de browser
- Telnetconsole met ini-export/-import, migratie van <a href="https://willem.aandewiel.nl/index.php/2024/09/24/slimme-meter-uitlezer-nieuwe-functionaliteit/" target="_blank" rel="noopener">DSMRlogger32</a> bestanden en verschillende opvraag commando's

## Installatie

sluit het board aan op de USB-poort van je computer, open de site en flash de software naar het bord. Flash bij de eerste keer zowel de firmware als het bestandsysteem; flash bij latere firmware-updates alleen de firmware, want het opnieuw flashen van het bestandsysteem wist de bewaarde historie.

## Gebruik

Open de SPA en stel in Instellingen de databron, RX/TX-polariteit,
leesinterval, land en profiel in, bekijk daarna Telegrammen of
Fasebelasting. Publiceer een priisschema met `tools/getPrices.py` (echte
prijzen) of `tools/randomEnergyTariffs.py` (testprijzen), of POST het naar
`/api/v3/newTariffs`. Gebruik het telnetconsole (`telnet <ip> 23`) voor
`ring2csv`, `populate`, `settings save` en diagnostiek, en de SMB-share
`DSMRLOGGER` om het volume vanaf elke desktop te bereiken (binnen het eigen netwerk).

## Vereisten

- De firmware draait op elk ESP32-S3-bord met 8 MiB flashgeheugen en 8 MiB PSRAM. Voor de beste gebruikservaring gebruik je het esp32_s3_piggyback-bord met een TFT-lcd en een rotary encoder.
- Een Slimme Meter zoals die in Nederland, België, Hongarije, Zweden, Finland, Litouwen, Ierland, Luxemburg en Zwitserland gebruikt worden.

## Licentie

Dit project is gelicentieerd onder de MIT licentie.
