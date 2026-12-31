# Laserharp Test V5

ESP32-S3, TEPT5600, Reflexion + Modulation. **Keine Pins umstecken.**

## Verdrahtung bleibt

- Schwarz = flache/kurze Seite vom TEPT5600 (Emitter) -> GND
- Rot = runde/lange Seite vom TEPT5600 (Collector) -> GPIO4
- Weiss = gleicher Rot-Knoten ueber 10k Widerstand -> 3.3V
- LM393 Ausgang -> GPIO5 darf stecken bleiben, wird in V5 ignoriert, weil Modulation den Analogwert von GPIO4 braucht
- Pitch-Poti Mitte -> GPIO8, aussen 3.3V und GND
- Kalibration-Knopf -> GPIO6 gegen GND
- Mod-Knopf -> GPIO7 gegen GND (frueher Modus-Knopf)

GPIO4, GPIO5, GPIO6, GPIO7 und GPIO8 sind keine ESP32-S3-Strapping-Pins. Das RST-Blinken kommt deshalb nicht von dieser Pinwahl, wenn wirklich alles abgezogen ist. V5 zeigt den letzten Reset-Grund auf der Statusseite und im Serial Monitor, z. B. Brownout bei zu schwacher Stromversorgung oder Panic bei einem Firmware-Crash.

## Logik

- Hand weg: Sensor dunkel, Rot hoch, ADC hoch, Note aus
- Hand im Strahl: Laser reflektiert auf Sensor, Rot runter, ADC niedrig, Note an
- Staerkere Reflexion / andere Handhoehe: mehr Modulation
- Modulation geht standardmaessig als MIDI CC1 + CC74 raus
- Anschlagstaerke (Velocity) kommt aus der Reflexionsstaerke beim Triggern

## Knoepfe

- GPIO6 kurz: komplette Kalibration
  1. Dunkel: Hand weg, keine Reflexion
  2. Stark: Hand im Strahl, staerkste normale Reflexion ruhig halten
  3. Mod-Sweep: Hand langsam durch den ganzen Spielbereich bewegen, schwach -> stark
- GPIO6 lang: Kalibration abbrechen
- GPIO7 kurz: Mod-Ziel wechseln: CC1+CC74 -> CC1 -> CC74 -> Pitch Bend
- GPIO7 lang: nur Mod-Sweep neu kalibrieren

Kalibration wird im ESP32 gespeichert und bleibt nach Neustart/OTA erhalten.

## Web / OTA

WLAN und ElegantOTA sind immer eingebaut.

- Status und Kalibration per iPad: `http://<ESP32-IP>/`
- OTA-Update: `http://<ESP32-IP>/update`

Wenn der ESP32 mit alter Firmware in einer echten Reset-Schleife haengt und gar nicht ins WLAN kommt, muss V5 einmal per USB geflasht werden. Danach geht OTA wieder.

## Reset-Diagnose / V5-Haertung

V5 ist fuer das echte N16R8-Board gebaut: 16 MB Flash, `qio_opi` fuer Octal-PSRAM, `default_16MB.csv`. Zusaetzlich:

- CPU auf 160 MHz statt 240 MHz
- WLAN startet erst 3 Sekunden nach USB-MIDI und mit reduzierter Sendeleistung, damit Boot-Stromspitzen nicht alle gleichzeitig kommen
- Kalibration blockiert die Loop nicht mehr
- Boot-Zaehler, Uptime, Reset-Grund und SafeMode stehen auf der Statusseite
- Nach 3 Crash-/Brownout-Boots ohne 15 Sekunden stabile Laufzeit startet V5 im SafeMode ohne WLAN/Web/OTA, USB-MIDI laeuft weiter
- GPIO7 beim Einschalten halten erzwingt WLAN, GPIO6 beim Einschalten halten startet absichtlich den SafeMode

Wichtig fuer den ersten V5-Flash: Wenn Partitionstabelle/Bootloader auf 16 MB korrigiert werden sollen, einmal per USB flashen. Ein reines ElegantOTA-App-Update ersetzt Bootloader und Partitionstabelle nicht.

Verifikation auf dem echten Board: ESP32 allein per USB starten, Statusseite oeffnen, Boot-Zaehler notieren, 5 Minuten laufen lassen und Seite neu laden. Uptime muss weiterlaufen und Boot-Zaehler darf sich nicht erhoehen. Danach erst Sensor, Knoepfe und Poti wieder anschliessen und Kalibration testen.
