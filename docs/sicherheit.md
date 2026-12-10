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
  gesperrt.

Der Einrichtungs-Hotspot (`Open3E-Setup-XXXX`) bleibt immer ohne Anmeldung
erreichbar. Er ist bereits durch sein eigenes WPA2-Passwort geschützt, und ein
Captive Portal kann keine Basic-Auth-Abfrage anzeigen. Sonst käme man nach
einem vergessenen WLAN-Passwort nicht mehr an das Gerät. Das Passwort des
Hotspots gehört damit zur Sicherheit des Geräts; es lässt sich beim Einrichten
ändern.

### API mitschützen

Die Checkbox **„Auch die API schützen“** entscheidet, was die Anmeldung
abdeckt:

| Einstellung | Oberfläche | `/api/*` | ioBroker.e3oncan |
|---|---|---|---|
| aus | frei | frei | läuft unverändert |
| an, API-Schutz aus | Passwort | frei | läuft unverändert |
| an, API-Schutz an | Passwort | Passwort | **bricht** |

Der letzte Fall ist der einzige, der wirklich schützt: ioBroker.e3oncan ruft
die REST-API mit `fetch()` auf und kann heute keine Zugangsdaten senden — weder
als `Authorization`-Header noch als Zugangsdaten in der URL. Wer die API
schützt, muss den Adapter also außen vor lassen oder einen Reverse-Proxy
davonstellen, der die Anmeldung übernimmt.

**API-Schutz aus ist kein Schutz der API.** Wer `/api/rawwrite`,
`/api/settings` oder `/api/reset` kennt, kann das Gerät ohne Passwort steuern.
Die Anmeldung schützt in diesem Fall nur die Oberfläche. Das ist der Preis
dafür, dass eine bestehende ioBroker-Installation unverändert weiterläuft.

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
  wie vor als Client über HTTP nach außen.

### Einrichtungs- und Fallback-Hotspot

Solange das Gerät im Einrichtungmodus ist, bedient es die Oberfläche bewusst
über HTTP auf `192.168.4.1`, damit das Captive Portal funktioniert. Bricht
später das WLAN weg und das Gerät spannt den Hotspot zusätzlich auf, bleibt
der laufende HTTPS-Server aktiv: Die Einrichtungsseite ist dann nur unter
`https://192.168.4.1` mit Zertifikatswarnung erreichbar, das Captive Portal
erscheint nicht automatisch.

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
