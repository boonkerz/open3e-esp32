# Wie das intern zusammenhängt

```
TWAI (GPIO15/16, 250 kBit/s, esp_twai Node-API, Empfang per ISR-Callback)
  └── isotp.c      ISO 15765-2, STmin 10 ms, BS 0, Padding 0x00
       └── uds.c   ISO 14229: 0x22 lesen, 0x2E schreiben
            └── can_port.c   eine Task besitzt den Bus, alle anderen stellen
                             Requests in eine Queue
                 ├── e3_scan.c   ECU- und DID-Discovery
                 ├── poller.c    zyklische Abfrage der Auswahl
                 └── httpd_api.c Web-UI und REST
```

**Warum nur eine Task den Bus anfasst:** open3e warnt „do not start more than
one instance". Hier wären die Konkurrenten intern — Poller, Scanner, Web-UI,
MQTT-Kommandos. Alle laufen über eine Queue, damit überlappende ISO-TP-Sitzungen
strukturell unmöglich sind statt nur unwahrscheinlich.

**Warum der Codec zweistufig ist:** `o3e_codec_compile()` baut aus der
JSON-Beschreibung einmalig einen kompakten Baum, wenn ein Datenpunkt ausgewählt
wird. Das Abfragen läuft danach nur noch auf diesem Baum — kein Dateizugriff,
kein JSON-Parser. Deshalb sind Sekundenintervalle über Dutzende Datenpunkte
bezahlbar.

**Speicheraufteilung:** Die kleinen, heißen Tabellen (Datenpunkt-Index, Namen,
Enum-Tabellen, zusammen ~145 KiB) liegen im PSRAM. Die ~1,4 MB
Codec-Beschreibungen bleiben im Flash und werden einzeln gelesen.

**Sprache der Oberfläche:** Die Oberfläche ist auf Deutsch geschrieben und
bleibt es im Quelltext. `web/i18n-en.js` ist ein Wörterbuch Deutsch → Englisch,
`web/i18n.js` setzt es im Browser ein:

- Feste Texte (aus `index.html` oder von `app.js` als ganzer String gesetzt)
  werden dort übersetzt, wo sie landen: Jedes Element, das nur Text und
  Inline-Markup enthält (Überschrift, Absatz mit `<b>`, Knopf, Option), wird
  über sein `innerHTML` nachgeschlagen. Ein MutationObserver macht das auch für
  alles, was `app.js` später einfügt. Für solche Texte braucht `app.js` nichts.
- Texte mit eingesetzten Werten laufen über `T("… {1} …", wert)` bzw.
  `Tn(n, "{1} Gerät", "{1} Geräte")`. Englisch darf die Platzhalter umstellen.
- Was kein Eintrag hat, bleibt deutsch. `make lint` ruft `tools/i18n_check.py`
  auf und schlägt fehl, wenn ein Text der Seite oder ein `T()`-Schlüssel keinen
  Eintrag hat. Einzelne Wörter ohne Umlaut in `app.js` erkennt die Prüfung nicht
  sicher als deutsch; zum Gegenprüfen `localStorage.setItem("i18n-debug", "1")`
  setzen, Sprache EN wählen und `window.i18nMissing` ansehen.
- Ein Text, den ein Formularfeld zerteilt (`<label><input> Text <b>fett</b>
  Text</label>`), braucht ein umschließendes `<span>`, sonst kommt er in
  Bruchstücken an.
- Generierte Konfiguration (evcc-YAML) bleibt deutsch: im Quelltext zwischen
  `/* i18n-off */` und `/* i18n-on */`, im HTML mit `translate="no"`.
