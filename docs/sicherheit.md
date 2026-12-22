# Sicherheit

Unter *Einstellungen → Sicherheit*. Zwei voneinander unabhängige Schalter,
beide standardmäßig aus — ohne Aktivierung verhält sich das Gerät wie bisher.

## Anmeldung

Die Anmeldung ist eine **HTTP-Basic-Authentifizierung**: Der Browser fragt
beim ersten Aufruf nach Benutzer und Passwort und schickt beides bei jeder
weiteren Anfrage mit. Es gibt keine Sitzung und keinen Abmelde-Knopf; ein
Neustart des Browsers oder ein privates Fenster fragt wieder.

- Benutzer: frei wählbar (ohne Doppelpunkt), Standard `admin`.
- Passwort: mindestens 8 Zeichen. Es wird nur als gesalzener SHA-256-Hash
  gespeichert, nie im Klartext.
- Nach fünf falschen Versuchen von derselben Adresse ist diese für 60 Sekunden
  gesperrt. Anfragen ganz ohne Zugangsdaten zählen nicht mit.

Der Einrichtungs-Hotspot (`Open3E-Setup-XXXX`) bleibt immer ohne Anmeldung
erreichbar. Er ist bereits durch sein eigenes WPA2-Passwort geschützt, und ein
Captive Portal kann keine Basic-Auth-Abfrage anzeigen. Sonst käme man nach
einem vergessenen WLAN-Passwort nicht mehr an das Gerät. Das Passwort des
Hotspots gehört damit zur Sicherheit des Geräts; es lässt sich beim Einrichten
ändern.

Erkannt wird der Hotspot am Adressbereich `192.168.4.0/24`. Wer sein Heimnetz
in genau diesem Bereich betreibt, umgeht die Anmeldung auch von dort aus,
solange das Gerät im Einrichtungsmodus ist. In diesem Fall besser einen
anderen Bereich für das Heimnetz wählen.

### API mitschützen

Die Checkbox **„Auch die API schützen“** entscheidet, was die Anmeldung
abdeckt:

| Einstellung | Oberfläche | Verwaltung | übrige `/api/*` | ioBroker.e3oncan |
|---|---|---|---|---|
| aus | frei | frei | frei | läuft unverändert |
| an, API-Schutz aus | Passwort | Passwort | frei | läuft unverändert |
| an, API-Schutz an | Passwort | Passwort | Passwort | **bricht** |

**Verwaltung** sind die Endpunkte, über die sich die Anmeldung aushebeln
ließe. Sie verlangen das Passwort, sobald die Anmeldung aktiv ist, unabhängig
von der Checkbox:

- `/api/export` und `/api/import` (Sicherung samt Zugangsdaten)
- `/api/ota`, `/api/update` (mit `/check` und `/online`), `/api/fs` und
  `/api/storage` (Firmware und Dateien)
- `/api/reset`
- `POST /api/wifi` und `/api/wifi/forget`
- `PUT /api/settings`, also MQTT, WireGuard, Schreibfreigabe, Anmeldung und
  alles Übrige auf der Einstellungsseite
- `POST /api/restart`

Einzige Ausnahme ist der Aufruf, mit dem ioBroker.e3oncan beim Start die
weiterzuleitenden CAN-IDs setzt: `PUT /api/settings` mit genau
`{"system": {"rawCanIds": "…"}}`. Er bleibt ohne Anmeldung möglich, nimmt aber
nur eine Liste von CAN-IDs an (`0x451,0x441`, Werte 1 bis `0x7FF`).

Sonst braucht ioBroker.e3oncan keinen dieser Endpunkte. Eigene Skripte, die zum Beispiel
regelmäßig `/api/export` sichern, müssen Zugangsdaten mitschicken
(`curl -u admin:…`).

Nur der letzte Fall schützt auch die Daten: ioBroker.e3oncan ruft
die REST-API mit `fetch()` auf und kann heute keine Zugangsdaten senden — weder
als `Authorization`-Header noch als Zugangsdaten in der URL. Wer die API
schützt, muss den Adapter also außen vor lassen oder einen Reverse-Proxy
davonstellen, der die Anmeldung übernimmt.

**API-Schutz aus lässt das Steuern offen.** Wer `/api/write` oder
`/api/rawwrite` kennt, kann ohne Passwort Werte lesen und, sofern die
Schreibfreigabe eingeschaltet ist, auf die Anlage schreiben. Einschalten lässt
sich die Schreibfreigabe nur mit Passwort. Die Anmeldung schützt in diesem Fall die Oberfläche und
die Verwaltung. Das ist der Preis dafür, dass eine bestehende
ioBroker-Installation unverändert weiterläuft.

Die beiden Anlagenbilder `/plant.svg` und `/plant_live.svg` bleiben im Modus
„API-Schutz aus“ ohne Anmeldung lesbar, damit eine Home-Assistant-Karte sie
weiterhin als Hintergrund laden kann.

## HTTPS

HTTPS ist unabhängig von der Anmeldung. Beim ersten Aktivieren erzeugt das
Gerät ein eigenes Zertifikat (ECC P-256) und speichert es im NVS. Es ist
**selbstsigniert**: Der Browser zeigt eine Warnung, die einmalig bestätigt
werden muss. Die Verbindung ist danach verschlüsselt; das Passwort geht nicht
mehr im Klartext über das Netz.

- Danach ist das Gerät nur noch unter `https://<name>.local` bzw.
  `https://<IP>` auf Port 443 erreichbar. Port 80 wird nicht mehr bedient.
- mDNS meldet `_https._tcp` auf 443 statt `_http._tcp` auf 80.
- Das Zertifikat enthält `open3e.local` und den eingestellten Gerätenamen als
  Namen. Nach einer Änderung des Gerätenamens lässt es sich unter
  *Sicherheit → Zertifikat neu erzeugen* ersetzen; das Gerät startet dabei neu.
- ioBroker.e3oncan erwartet eine `http://`-URL und vertraut einem
  selbstsignierten Zertifikat nicht. Mit HTTPS läuft der Adapter daher nicht
  ohne Anpassung. Wer beides braucht, lässt HTTPS aus.
- Der Online-Update-Abruf des Geräts ist davon nicht betroffen; er geht nach
  wie vor als Client über HTTPS nach außen und prüft den Server gegen das
  mitgelieferte Zertifikats-Bundle.

### Einrichtungs- und Fallback-Hotspot

Solange das Gerät im Einrichtungmodus ist, bedient es die Oberfläche bewusst
über HTTP auf `192.168.4.1`, damit das Captive Portal funktioniert. Das gilt
auch, wenn das WLAN nicht erreichbar ist und das Gerät den Hotspot zusätzlich
aufspannt: Der Webserver wechselt dann auf HTTP und kehrt zu HTTPS zurück,
sobald die WLAN-Verbindung wieder steht.

## Sicherung und Wiederherstellung

Die Sicherung enthält Anmelde- und HTTPS-Einstellungen samt Passwort-Hash und
Salt. Damit ist ein wiederhergestelltes Gerät sofort wieder geschützt, statt
offen zu stehen. Wie bei den übrigen Zugangsdaten gilt: Die Datei entsprechend
aufbewahren.

Eine Sicherung von vor dieser Funktion enthält keinen `security`-Block. Beim
Einspielen bleiben die aktuellen Einstellungen dann unangetastet.

## Passwort vergessen

Wenn die Anmeldung noch offen ist: *Einstellungen → Sicherheit* öffnen und ein
neues Passwort setzen. Ist sie bereits geschlossen, hilft nur noch:

1. **Alles außer WLAN** unter *Einstellungen → Wartung* — nur erreichbar, wenn
   man noch eingeloggt ist. Es löscht Anmeldung und HTTPS-Zertifikat mit.
2. **Seriell den NVS-Bereich löschen.** Das entfernt auch die WLAN-Daten, das
   Gerät startet danach wieder in den Einrichtungsmodus:

   ```sh
   python -m esptool --chip esp32s3 -p /dev/ttyUSB0 erase_region 0x9000 0x6000
   ```

   Je nach esptool-Version heißt der Befehl `erase-region`. Die Offsets stehen
   in `partitions.csv`. Anschließend neu starten.

Ein Zurücksetzen über die Weboberfläche setzt die Anmeldung bewusst mit
zurück, damit ein Gerät nicht durch eine vergessene Einstellung unerreichbar
wird. Fehlt der gespeicherte Hash (etwa nach einem defekten NVS), startet das
Gerät ebenfalls ohne Anmeldung und schreibt den Grund ins Log, statt sich
auszusperren.
