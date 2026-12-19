# ESP32 Garage HTTP

Lokale HTTPS-bediening voor twee garagepoorten op een ESP32-C6.

## Onderdelen

- Poort 1: GPIO 3
- Poort 2: GPIO 2
- WiFi-netwerk 1 LED: GPIO 0
- WiFi-netwerk 2 LED: GPIO 1
- Pulsduur: 100 ms
- HTTPS-poort: 443
- Webinterface in LittleFS: `data/index.html`
- Certificaat en sleutel in LittleFS:
  - `data/tls-cert.pem`
  - `data/tls-key.pem`
- Naam via mDNS: `esp32-garage.local`
- Maximaal 5 gekoppelde apparaten

Stuur geen relaisspoel rechtstreeks vanaf een ESP32-uitgang. Gebruik een geschikte relaismodule of een transistor-/MOSFET-stagets met onafhankelijke voedingsaansluiting en gedeelde massa. De ESP32-uitgang genereert alleen het 100 ms digitale puls-signaal.

## Netwerkconfiguratie

Alle WiFi-gegevens staan in `src/secrets.h`.

Het ESP32 probeert eerst netwerk 1 en daarna netwerk 2. Elk netwerk heeft een vast IP-adres:

- Netwerk 1: `192.168.1.26`
- Netwerk 2: `192.168.0.26`

Tijdens verbinden knippert de LED van het geteste netwerk:

- GPIO 0 knippert tijdens verbinding met WiFi-netwerk 1.
- GPIO 1 knippert tijdens verbinding met WiFi-netwerk 2.
- Na een succesvolle verbinding blijft de LED van het actieve netwerk continu branden.
- Zijn beide netwerken niet beschikbaar, dan wordt de ESP32 automatisch herstart om opnieuw te proberen.

Pas bij een ander netwerk de SSID, het wachtwoord, gateway, subnet en DNS aan. Het vast IP-adres moet buiten de DHCP-range van de router liggen.

Gebruik geen echte routerwachtwoorden of API-sleutels in gedeelde Git-repositories. Laat `src/secrets.h` daarom door `.gitignore` uitsluiten.

## Eerste installatie

1. Installeer Visual Studio Code en PlatformIO.
2. Open deze projectmap in PlatformIO.
3. Maak `src/secrets.h` met je eigen waarden op basis van `src/secrets.example.h`.
4. Plaats een geldig certificaat en een bijbehorende private sleutel in `data/tls-cert.pem` en `data/tls-key.pem`.
5. Sluit het ESP32-C6-board via USB aan.
6. Bouw het project:

```powershell
pio run
```

7. Upload de firmware:

```powershell
pio run --target upload
```

8. Upload de webpagina en TLS-bestanden:

```powershell
pio run --target uploadfs
```

Sluit tijdens uploads geen seriële monitor op COM4 of een andere gebruikte poort. Upload eerst `uploadfs` en daarna `upload`.

Volg de seriële uitvoer op 115200 baud:

```powershell
pio device monitor --port COM4 --baud 115200
```

Gebruik het door het systeem gebruikte COM-poortnummer. Zie het IP-adres en de mDNS-naam in de seriële uitvoer.

## TLS-certificaat genereren

Dit project gebruikt een zelf-ondertekend RSA-certificaat. In een browser verschijnt daarom eenmalig een certificaatwaarschuwing. Het certificaat moet voor beide vaste IP-adressen geldig zijn.

Met OpenSSL:

```powershell
openssl req -x509 -newkey rsa:2048 -nodes `
  -keyout data/tls-key.pem `
  -out data/tls-cert.pem `
  -days 3650 `
  -subj "/CN=esp32-garage.local" `
  -addext "subjectAltName=DNS:esp32-garage.local,IP:192.168.1.26,IP:192.168.0.26"
```

Controleer dat certificaat en sleutel bij elkaar horen:

```powershell
openssl x509 -in data/tls-cert.pem -noout -subject -dates
openssl pkey -in data/tls-key.pem -check -noout
```

De bestanden moeten exact in PEM-indeling staan:

- `-----BEGIN CERTIFICATE-----`
- `-----BEGIN PRIVATE KEY-----` of `-----BEGIN RSA PRIVATE KEY-----`

Na een nieuwe sleutel of certificaat:

```powershell
pio run --target uploadfs
pio run --target upload
```

`uploadfs` heeft de LittleFS-image nodig met beide TLS-bestanden. `upload` herstart daarna de HTTPS-server met het nieuwe certificaat.

## Webinterface

Hoofdpagina:

```text
https://esp32-garage.local/
```

Gebruik zonder werkende mDNS het vaste IP:

- `https://192.168.1.26/`
- `https://192.168.0.26/`

Bij de eerste toegang: browsercertificaatwaarschuwing accepteren en voortgaan.

### Hoofdpagina

- Koppelcode invoeren en een telefoon koppelen
- Poort 1 100 ms puls sturen
- Poort 2 100 ms puls sturen
- Lokale gegevens van alleen die telefoon wissen

De gekoppelde API-sleutel wordt in de lokale opslag van de browser opgeslagen. Hij wordt automatisch meegegeven in API-verzoeken.

### Beheerderspagina

Open via de subtiele grijze link onderaan de hoofdpagina of rechtstreeks:

```text
https://esp32-garage.local/admin
```

Log in met de beheerderssleutel uit `src/secrets.h`.

Beheerders kunnen:

- Een koppelcode van 10 minuten genereren
- Alle gekoppelde apparaten op de ESP32 wissen
- Lokale gegevens op die telefoon wissen

Een gewone gekoppelde gebruiker kan op `/admin` wel zijn eigen lokale gegevens wissen, maar geen koppelcode genereren en geen apparaten op de ESP32 wissen.

## Koppelen

1. Open `/admin` op de beheerderstelefoon.
2. Voer de beheerderssleutel in.
3. Klik op **Koppelcode genereren**.
4. Open de hoofdpagina op de nieuwe telefoon.
5. Vul de zes-cijferige code in en klik op **Koppelen**.
6. De ESP32 geeft een nieuwe uniek telefoontoetstoken uit en bewaart dit in NVS.

Een code is 10 minuten geldig. Na gebruik is hij meteen verlopen.

Maximaal kunnen 5 telefoons gelijktijdig opgeslagen worden. Beheerder kan alle koppelingen wissen via `/admin`.

## API-routes

Alle routes behalve de webpagina's vereisen HTTPS.

| Route | Methode | Sleutel | Functie |
|---|---|---|---|
| `/api/status` | GET | Beheerder of client | Controleert verbinding en rol |
| `/api/cmd` | POST | Beheerder of client | Body `POORT1` of `POORT2` |
| `/api/pair` | POST | Geen | Body met zes-cijferige koppelcode |
| `/api/pairing/start` | POST | Beheerder | Genereert koppelcode |
| `/api/pairing` | GET | Geen | Geeft koppelingstatus |
| `/api/devices/reset` | POST | Beheerder | Wist alle opgeslagen client-sleutels |
| `/api/local-data/reset` | POST | Beheerder of client | Schrijft een trace voor lokaal wissen |

Voor authentificatie wordt de HTTP-header gebruikt:

```text
X-Garage-Token: <sleutel>
```

## Seriële traces

Open 115200 baud en zoek naar:

- `Verbonden met <SSID>` — geselecteerd WiFi-netwerk
- `IP: <adres>` — huidig vast IP-adres
- `HTTPS actief` — HTTPS-server gestart
- `Relaispuls start: GPIO <pin>, duur 100 ms`
- `Relaispuls klaar: GPIO <pin> laag`
- `Koppelcode (10 min): <code>` — gegenereerde code
- `Telefoon gekoppeld`
- `Alle gekoppelde apparaten gewist`
- `Lokale gegevens gewist op telefoon`

## Flash- en partitieverdeling

Het ESP32-C6 bord heeft 4 MB fysieke flash, maar niet alle ruimte is beschikbaar voor één
applicatie. De huidige PlatformIO-partities behouden naast de actieve app een OTA
(over-the-air update) app-partitie. Daarom geeft `freeSketchSpace` ongeveer 58 KB aan
toewijsbare ruimte in de actieve app-partitie, ondanks dat er nog meer fysieke flash
beschikbaar is voor andere partities.

Dit betekent niet dat code automatisch in een tweede OTA-partitie wordt geplaatst. Zonder
OTA-firmware-upload wordt die ruimte niet door deze applicatie gebruikt.

Typische verdeling met OTA:

| Gebruik | Ongeveer |
|---|---:|
| Actieve app-partitie | 1.310.720 bytes |
| OTA app-partitie | 1.310.720 bytes |
| LittleFS | 1.441.792 bytes |
| Bootloader, partities, NVS en systeem | rest van 4 MB |

Als OTA niet wordt gebruikt, kan een grotere app-partitie worden gebruikt door een nieuwe
Custom partition table toe te voegen. Dit maakt bijvoorbeeld ongeveer 2.5–3 MB flash
beschikbaar voor één app, met minder of geen OTA-partitie en een passend LittleFS-gedeelte.

Een partitietabelwijziging vereist opnieuw programmeren. Zij kan bestaande NVS-gebruikers
en LittleFS-data onbruikbaar maken of het bestandssysteem anders laten indelen. Wis daarom
voor de eerste flash na een partitiewijziging de volledige chip en programmeer daarna
firmware en LittleFS opnieuw.

## Volledige ESP32-programmering

Gebruik dit voor een fabrieksschoon herstel of na een problematische flash.

1. Sluit het ESP32-C6 via USB aan.
2. Sluit alle seriële monitors.
3. Wis flash en NVS:

```powershell
pio run --target erase
```

4. Upload de firmware:

```powershell
pio run --target upload
```

5. Upload het LittleFS-bestandssysteem:

```powershell
pio run --target uploadfs
```

Na een volledige wipe verdwijnen alle gekoppelde telefoontokens uit NVS. De telefoon moet daarna opnieuw worden gekoppeld met een nieuwe code.

## Probleemoplossing

### Geen verbinding met WiFi

- Controleer 2.4 GHz SSID/wachtwoord in `src/secrets.h`.
- Controleer dat het gateway- en subnetadres overeenkomt met de router.
- Controleer de seriële uitvoer om te zien of netwerk 1 of 2 werd geselecteerd.

### HTTPS werkt niet

- Controleer dat `tls-cert.pem` en `tls-key.pem` in `data/` staan.
- Voer opnieuw `pio run --target uploadfs` uit.
- Controleer dat beide bestanden PEM-markeringen bevatten.
- Genereer het certificaat opnieuw als de certificaatfout `-0x2180` terugkeert.

### Browser blijft de oude verbindingsgegevens gebruiken

- Verwijder via `/admin` de **Lokale gegevens op deze telefoon**.
- Accepteer opnieuw het zelf-ondertekende certificaat.
- Gebruik in één keer het actieve IP-adres of mDNS-naam.

### Poortpuls werkt niet

- Controleer GPIO 15 en GPIO 2.
- Meet eerst met een LED of digitaal interface voordat een relais wordt aangesloten.
- Controleer voeding, massa en driverschakeling van de relaismodule.
- Een relais kan alleen pulsen na een geldige gekoppelde sleutel of beheerderssleutel via `/api/cmd`.
- Wachten op WiFi, opstarten, UART-traces of lokale resetknoppen geven geen relaispuls.

## Beveiligingsnotities

- De HTTPS-laag gebruikt een zelf-ondertekend certificaat en is bedoeld voor een vertrouwd lokaal netwerk.
- Exposeer poort 443 niet rechtstreeks naar het internet zonder een goed ontwerp voor beveiliging en rate limiting.
- Bewaar `src/secrets.h` lokaal en deel geen screenshots met WiFi-wachtwoord, API-sleutel of TLS-private sleutel.
- Het private-sleutelbestand hoort niet in een publieke repository.
