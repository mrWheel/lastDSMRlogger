<!--
fileVersion: [1] - 02-12-2026 - 17:28
-->
# lastDSMRlogger

## Overzicht

lastDSMRlogger is een complete, zelfstandige P1-slimmemeterlogger voor de
ESP32-S3, gebouwd als een native ESP-IDF 6.0.2-toepassing voor het TFT LCD
Display EC11 Piggyback Board v3. De logger leest de telegrammen die een
Nederlandse of Belgische slimme meter op zijn P1-poort uitstuurt, valideert
en decodeert ze met de parserDSMR-component (framering, CRC-controle, land-
en protocolprofielen, OBIS-veld decoding en M-Bus-submeterinterpretatie)
en maakt elk resultaat beschikbaar op het lokale netwerk en op het eigen
TFT-scherm van het apparaat — zonder cloudaccount, zonder externe dienst,
zonder vendor lock-in.

Het project is gemaakt om energiebewuste huishoudens en knutselaars een
kleine, leesbare en volledig gedocumenteerde logger te geven die de
praktische vragen rond een P1-meter beantwoordt: wat er nu door mijn
aansluiting loopt, wat het deze maand heeft gekost, en of ik de historie
lokaal in een betrouwbaar formaat kan bewaren. Het toont live
vermogensbalken per fase op het paneel en in de browser, bewaart
cumulatieve tellers per uur, dag en maand op een eigen LittleFS-volume, en
waardeert elke periode met handmatige tariefprijzen of met een dynamisch
prijschema dat uw eigen leverancierintegratie aanlevert.

De belangrijkste kenmerken: een single-page webapplicatie met elf weergaven
(Instellingen, Telegrammen, Fasebelasting, Ringbestand tonen, een
Bewerk-weergave die bewaarde perioden transactioneel herstel, grafieken per
uur/dag/maand en actueel, Tarieven en een live API-overzicht); een
telnetconsole met achttien commando's voor diagnostiek, csv-import/-export,
instellingen-ini-export/-import en volumebeheer; een lees/schrijf-SMB-share
van het opslagvolume; MQTT-publicatie van het laatste telegram plus een
QoS 1-subscriptie voor dynamische tariefschema's; en negen TFT-schermen op
het apparaat zelf (vermogensbalken, import/export per kanaal met actieve
prijzen, en drie systeeminformatieschermen) te bedienen met de
roterende encoder van het board. Telegrammen blijven in RAM bewaard, worden
met eerlijke ontvangststatistieken geteld en byte-for-byte doorgegeven op
de UART0-TX-pin voor een tweede ontvanger.

De doelgroep is de huiseigenaar met een P1-meter die lokaal inzicht en
historie wil, en de ontwikkelaar die een uitgewerkt voorbeeld wil van een
serieuze ESP-IDF-toepassing: versioneerde NVS-instellingen met migratie,
idempotente Wi-Fi-herstel, controle-slots per kanaal, duurzame
journal-gebaseerde ringbewerkingen, een begrensde tariefvalideerder en
hostmatige Python-publishers voor echte (EnergyZero) en willekeurige
testprijzen.

Technisch is het apparaat een ESP32-S3 (8 MB flash, 8 MB octale PSRAM) op
het EC11-piggybackboard (ST7789 TFT, roterende encoder, knoppen). De meter
hangt aan de vaste UART0-pinnen (RX GPIO44, TX GPIO43) terwijl de console
op USB-Serial-JTAG draait; de polariteit van beide lijnen is een
instelling. De SPA, het telnetconsole, de SMB-share en MQTT worden bij
elke Wi-Fi-join via één idempotent startpad opnieuw bewapend. De
meterstore bewaart drie ringbestanden (49 uur, 32 dagen, 25 maanden) met
negen waarden per record, waaronder de drie tariefbedragen en de
proportionele netkosten; de tariefstore bewaart één compact binair document
dat via zowel MQTT als HTTP gevoed wordt.

Het werkt zo: de meter stuurt een telegram, de parser accepteert of
verwerpt het met exacte tellers, de SPA en het paneel ververst vanuit één
ownertaak, de store waardeert de gebruikte energie per minuut tegen de
actieve prijs, en elk uur, elke dag en elke maand sluit af als bewaarde
periode — downloadbaar als csv, bewerkbaar via de browser, deelbaar via
SMB, en altijd offline op te vragen via `http://<hostname>.local/`.

## Kenmerken

- P1-ontvangst via parserDSMR met CRC- en profielvalidatie per frame, eerlijke tellers en UART0-TX-forwarding
- Single-page webapp met elf weergaven over één WebSocket, inclusief transactionele historieditor
- Meter-rings op LittleFS (49 uur / 32 dagen / 25 maanden) met csv-import/-export en SMB-share
- Dynamische tarieven via MQTT (retained QoS 1) of HTTP POST, met tijdsgewogen uur-/dag-/maandgemiddelden
- Live vermogen op het TFT-paneel (negen schermen, encoder-navigatie) en in de browser
- Telnetconsole (18 commando's) en versioneerde NVS-instellingen met ini-export/-import en migratie
- Robuuste Wi-Fi-herstel: backoff, deadlines, idempotente service-re-arm en captive-portal-provisioning

## Installatie

Flash met ESP-IDF 6.0.2: `idf.py set-target esp32s3`, `idf.py build`,
`idf.py -p /dev/cu.usbmodem… flash monitor`. Sluit de P1-poort van de meter
via een conditionerende interface aan op de UART0-RX-pad van het board,
schakel het apparaat in, provisioneer Wi-Fi via de captive portal
`lastDSMRlogger-Setup` en open daarna `http://lastlogger.local/` (of het
gerapporteerde IP). De volledige bedrading- en bouwinstructies staan in de
README van de repository.

## Gebruik

Open de SPA en stel in Instellingen de databron, RX/TX-polariteit,
leesinterval, land en profiel in, bekijk daarna Telegrammen of
Fasebelasting. Publiceer een priisschema met `tools/getPrices.py` (echte
prijzen) of `tools/randomEnergyTariffs.py` (testprijzen), of POST het naar
`/api/v3/newTariffs`. Gebruik het telnetconsole (`telnet <ip> 23`) voor
`ring2csv`, `populate`, `settings save` en diagnostiek, en de SMB-share
`DSMRLOGGER` om het volume vanaf elke desktop te bereiken.

## Vereisten

- ESP-IDF 6.0.2 om te bouwen; een ESP32-S3 TFT LCD EC11 Piggyback Board v3 als doel
- Een P1-capabele slimme meter met een 3,3 V-compatibel, geconditioneerd signaal op UART0 RX
- Python 3.8 of hoger op de host voor de leveranciers-/publishertools

## Licentie

Dit project is gelicentieerd onder de MIT licentie.

## Contact

Vragen en issues: de GitHub-repository
[github.com/mrWheel/lastDSMRlogger](https://github.com/mrWheel/lastDSMRlogger),
of via [willem.aandewiel.nl](https://willem.aandewiel.nl/).
