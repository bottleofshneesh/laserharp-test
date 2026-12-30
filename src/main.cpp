// Laserharfe 1-Saite Test V3 - ESP32-S3
// Platine Kabelfarben:
// SCHWARZ = Emitter (rund/lang) -> GND am ESP32
// ROT     = Collector (flach/kurz) direkt -> GPIO4 am ESP32
// WEISS   = Collector ueber 10k Widerstand -> 3.3V am ESP32
// OpAmp-Modus: LM393 Ausgang -> GPIO5, Pullup 10k -> 3.3V
// Knopf 1 Kalibration: GPIO6 gegen GND
// Knopf 2 Modus: GPIO7 gegen GND
// Licht = ADC niedrig / LM393 Ausgang HIGH, Hand im Strahl = ADC hoch / Ausgang LOW

#include <Arduino.h>
#include <FS.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ElegantOTA.h>
#include "wifi_config.h"
WebServer server(80);
#include "USB.h"
#include "USBMIDI.h"

USBMIDI midi;

const int SENSOR_PIN = 4;
const int OPAMP_PIN = 5;
const int CAL_BUTTON_PIN = 10;
const int MODE_BUTTON_PIN = 11;
const int PITCH_POT_PIN = 8; // Poti Mitte, links 3.3V, rechts GND
int midiNote = 60; // Basis C4, Poti verschiebt -12 bis +12 Halbtone
const int MIDI_CHANNEL = 0;
const int VELOCITY = 100;

bool opAmpMode = false;
bool noteOn = false;
int beamFreeValue = 200;
int beamBlockedValue = 3800;
int threshold = 2000;
int hysteresis = 150;
bool lastCal = HIGH;
bool lastMode = HIGH;

int readSensorAvg(int samples = 10) {
  long sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(SENSOR_PIN);
    delay(2);
  }
  return sum / samples;
}

int sampleForMs(int ms) {
  long sum = 0, count = 0;
  unsigned long start = millis();
  while (millis() - start < (unsigned long)ms) {
    sum += analogRead(SENSOR_PIN);
    count++;
    delay(5);
  }
  return count ? (int)(sum / count) : 0;
}

void note(bool on) {
  if (on == noteOn) return;
  noteOn = on;
  if (on) midi.noteOn(midiNote, VELOCITY, MIDI_CHANNEL);
  else midi.noteOff(midiNote, 0, MIDI_CHANNEL);
  Serial.printf("NOTE %s Modus=%s\n", on ? "ON" : "OFF",
                opAmpMode ? "OpAmp" : "ADC");
}

void calibrate() {
  note(false);
  Serial.println("\n=== KALIBRATION ===");
  Serial.println("Hand WEG, Laser trifft Sensor. Messe 3s...");
  delay(1000);
  beamFreeValue = sampleForMs(3000);
  Serial.printf("Frei: %d\n", beamFreeValue);
  Serial.println("Hand IN Strahl halten. Messe in 2s...");
  delay(2000);
  beamBlockedValue = sampleForMs(3000);
  Serial.printf("Blockiert: %d\n", beamBlockedValue);
  threshold = (beamFreeValue + beamBlockedValue) / 2;
  hysteresis = max(50, abs(beamBlockedValue - beamFreeValue) / 10);
  Serial.printf("Schwelle=%d Hysterese=%d\n", threshold, hysteresis);
  Serial.println("OpAmp-Poti so drehen, dass Ausgang bei Hand umschaltet.");
  Serial.println("===================");
}

bool pressed(int pin, bool &last) {
  bool now = digitalRead(pin);
  bool hit = (last == HIGH && now == LOW);
  last = now;
  if (hit) delay(30);
  return hit && digitalRead(pin) == LOW;
}

void setup() {
  Serial.begin(115200);
  pinMode(CAL_BUTTON_PIN, INPUT_PULLUP);
  pinMode(MODE_BUTTON_PIN, INPUT_PULLUP);
  pinMode(OPAMP_PIN, INPUT);
  analogReadResolution(12);
  midi.begin();
  USB.begin();
  delay(1000);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("WLAN");
  for(int i=0;i<40 && WiFi.status()!=WL_CONNECTED;i++){delay(250);Serial.print(".");}
  if(WiFi.status()==WL_CONNECTED) Serial.printf("\nIP: %s OTA: http://%s/update\n", WiFi.localIP().toString().c_str(), WiFi.localIP().toString().c_str());
  else Serial.println("\nWLAN nicht verbunden, USB-MIDI geht trotzdem");
  server.on("/", [](){server.send(200,"text/plain","Laserharfe lebt :3 OTA: /update");});
  ElegantOTA.begin(&server);
  ElegantOTA.setAuth(OTA_USER, OTA_PASS);
  server.begin();
  Serial.println("Laserharfe bereit :3");
  Serial.println("GPIO6=Kalibration, GPIO7=Modus ADC/OpAmp");
}

void loop() {
  server.handleClient();
  ElegantOTA.loop();
  if (pressed(CAL_BUTTON_PIN, lastCal)) calibrate();

  if (pressed(MODE_BUTTON_PIN, lastMode)) {
    note(false);
    opAmpMode = !opAmpMode;
    Serial.printf("Modus: %s\n", opAmpMode ? "OpAmp GPIO5" : "ADC GPIO4");
  }

  static int potSmooth = -1;
  int potRaw = analogRead(PITCH_POT_PIN);
  if (potSmooth < 0) potSmooth = potRaw;
  potSmooth = (potSmooth * 3 + potRaw) / 4; // leicht glaetten
  int pot = potSmooth;
  int newNote = 60 + map(pot, 0, 4095, -12, 12);
  if (newNote != midiNote) {
    bool wasOn = noteOn;
    if (wasOn) midi.noteOff(midiNote, 0, MIDI_CHANNEL);
    midiNote = newNote;
    Serial.printf("Pitch Poti=%d Note=%d\n", pot, midiNote);
    if (wasOn) midi.noteOn(midiNote, VELOCITY, MIDI_CHANNEL);
  }

  if (opAmpMode) {
    // LM393: Sensor hell -> Ausgang HIGH, Hand blockiert -> Ausgang LOW
    bool blocked = digitalRead(OPAMP_PIN) == HIGH;
    note(blocked);
  } else {
    int value = readSensorAvg();
    if (!noteOn && value < threshold - hysteresis) note(true);
    else if (noteOn && value > threshold + hysteresis) note(false);

    static unsigned long lastPrint = 0;
    if (millis() - lastPrint > 500) {
      lastPrint = millis();
      Serial.printf("ADC=%d Schwelle=%d Note=%s\n",
                    value, threshold, noteOn ? "AN" : "aus");
    }
  }
  delay(5);
}
