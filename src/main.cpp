// Laserharfe 1 Saite V5 - Reflexion + Modulation - ESP32-S3
//
// NICHTS UMSTECKEN. Diese Version benutzt exakt die vorhandene Verdrahtung:
//
// SCHWARZ = flache/kurze Seite vom TEPT5600 (Emitter) -> GND
// ROT     = runde/lange Seite vom TEPT5600 (Collector) -> GPIO4
// WEISS   = gleicher ROT-Knoten ueber 10k Widerstand -> 3.3V
// LM393 Ausgang -> GPIO5 darf stecken bleiben, wird aber nicht benutzt,
//                  weil Modulation den echten Analogwert von GPIO4 braucht.
// Pitch-Poti Mitte -> GPIO8, aussen 3.3V und GND
// Kalibration-Knopf -> GPIO6 gegen GND
// Mod-Knopf         -> GPIO7 gegen GND (frueher Modus-Knopf)
//
// REFLEXION-LOGIK:
// Hand weg: Sensor dunkel, ROT hoch Richtung 3.3V, ADC hoch, Note AUS.
// Hand im Strahl: Laser reflektiert auf Sensor, ROT runter, ADC niedrig,
//                 Note AN. Staerkere Reflexion = mehr Modulation.
//
// KNOEPFE:
// GPIO6 kurz: komplette Kalibration (Dunkel -> Stark -> Mod-Sweep)
// GPIO6 lang: Kalibration abbrechen
// GPIO7 kurz: Mod-Ziel wechseln (CC1+CC74 -> CC1 -> CC74 -> Pitch Bend)
// GPIO7 lang: nur Mod-Sweep neu kalibrieren
//
// WLAN + ElegantOTA bleiben immer eingebaut: http://<IP>/update
// Statusseite fuer iPad/Handy: http://<IP>/

#include <Arduino.h>
#include <FS.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ElegantOTA.h>
#include <Preferences.h>
#include <esp_system.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "wifi_config.h"
#include "USB.h"
#include "USBMIDI.h"

WebServer server(80);
USBMIDI midi;
Preferences prefs;

// ---------------- Pins: unveraendert ----------------
const int SENSOR_PIN = 4;       // ROT
const int LM393_PIN = 5;        // darf bleiben, wird ignoriert
const int PITCH_POT_PIN = 8;    // Pitch-Poti Mitte
const int CAL_BUTTON_PIN = 6;  // Kalibration
const int MOD_BUTTON_PIN = 7;  // frueher Modus, jetzt Modulation

const int MIDI_CHANNEL = 0;     // wie bisher, hat so funktioniert
const int BASE_NOTE = 60;       // C4, Poti macht -12 bis +12

// ---------------- Kalibration ----------------
// ADC hoch = dunkel, ADC niedrig = Reflexion gesehen.
int darkAdcCal = 3600;          // Hand weg / keine Reflexion
int brightAdcCal = 900;         // staerkste normale Reflexion
float darkAdcLive = 3600.0f;    // langsame Anpassung gegen Raumlicht
float modMinLight = 0.25f;      // schwaechste Reflexion im Sweep
float modMaxLight = 0.90f;      // staerkste Reflexion im Sweep
bool calibrated = false;

float noteOnLight = 0.30f;
float noteOffLight = 0.20f;

enum ModMode {
  MOD_CC1_CC74 = 0,
  MOD_CC1 = 1,
  MOD_CC74 = 2,
  MOD_PITCH_BEND = 3
};
ModMode modMode = MOD_CC1_CC74;

const char* modModeName() {
  switch (modMode) {
    case MOD_CC1_CC74: return "CC1 + CC74";
    case MOD_CC1: return "CC1 Modwheel";
    case MOD_CC74: return "CC74 Brightness";
    case MOD_PITCH_BEND: return "Pitch Bend";
  }
  return "?";
}

// ---------------- Laufzeit ----------------
int midiNote = BASE_NOTE;
bool noteOn = false;
int currentAdc = 4095;
float adcSmooth = 4095.0f;
float lightAmount = 0.0f;       // 0 = dunkel, 1 = kalibrierte Stark-Reflexion
int modValue = 0;
int lastSentMod = -1;
int triggerCount = 0;
int releaseCount = 0;
unsigned long lastNoteOffAt = 0;
int bootResetReason = 0;
int bootCount = 0;
int bootStreak = 0;
bool safeMode = false;
bool wifiStarted = false;
bool bootStableSaved = false;
char statusText[192] = "Bereit. GPIO6 kurz = Kalibration.";

const char* resetReasonName(int reason) {
  switch (reason) {
    case 1: return "Power-on";
    case 2: return "RST/EN-Pin";
    case 3: return "Software-Reset";
    case 4: return "Panic/Crash";
    case 5: return "Interrupt-Watchdog";
    case 6: return "Task-Watchdog";
    case 7: return "Watchdog";
    case 9: return "Brownout/Strom zu schwach";
    case 11: return "USB-Reset";
    default: return "anderer/unbekannt";
  }
}

void setStatus(const char* text) {
  strncpy(statusText, text, sizeof(statusText) - 1);
  statusText[sizeof(statusText) - 1] = '\0';
  Serial.println(statusText);
}

float clamp01(float v) {
  if (v < 0.0f) return 0.0f;
  if (v > 1.0f) return 1.0f;
  return v;
}

float adcToLight(float adc, float dark, float bright) {
  float range = dark - bright;
  if (range < 50.0f) return 0.0f;
  return clamp01((dark - adc) / range);
}

void updateThresholds() {
  // Die schwaechste Sweep-Position soll noch sicher spielen,
  // aber kleine Nachbar-/Raumlicht-Aenderungen sollen nicht triggern.
  noteOnLight = modMinLight * 0.75f;
  if (noteOnLight < 0.18f) noteOnLight = 0.18f;
  if (noteOnLight > 0.45f) noteOnLight = 0.45f;
  noteOffLight = noteOnLight * 0.65f;
}

void saveCalibration() {
  prefs.begin("laserharp", false);
  prefs.putInt("dark", darkAdcCal);
  prefs.putInt("bright", brightAdcCal);
  prefs.putInt("modMin", (int)(modMinLight * 1000.0f));
  prefs.putInt("modMax", (int)(modMaxLight * 1000.0f));
  prefs.putUChar("modMode", (uint8_t)modMode);
  prefs.putBool("cal", calibrated);
  prefs.end();
}

void loadBootDiagnostics() {
  // Erkennt echte Crash-/Brownout-Schleifen. Nach 3 Boots, die keine
  // 15 Sekunden stabil liefen, startet V5 ohne WLAN/Web/OTA. USB-MIDI
  // und Sensor laufen weiter, damit die Saite testbar bleibt.
  // GPIO7 beim Einschalten halten = WLAN trotzdem erzwingen.
  // GPIO6 beim Einschalten halten = Safe Mode absichtlich starten.
  prefs.begin("laserharp", false);
  bootCount = prefs.getInt("bootCount", 0) + 1;
  bool previousStable = prefs.getBool("stable", true);
  bootStreak = prefs.getInt("bootStreak", 0);

  bool crashLikeReset =
      bootResetReason == 3 || bootResetReason == 4 ||
      bootResetReason == 5 || bootResetReason == 6 ||
      bootResetReason == 7 || bootResetReason == 9;
  if (!previousStable && crashLikeReset) bootStreak++;
  else if (previousStable) bootStreak = 0;

  safeMode = bootStreak >= 3;
  if (digitalRead(MOD_BUTTON_PIN) == LOW) {
    safeMode = false;
    bootStreak = 0;
  }
  if (digitalRead(CAL_BUTTON_PIN) == LOW) safeMode = true;

  prefs.putInt("bootCount", bootCount);
  prefs.putInt("bootStreak", bootStreak);
  prefs.putBool("stable", false);
  prefs.end();

  Serial.printf("Boot #%d, Crash-Serie=%d, SafeMode=%s\n",
                bootCount, bootStreak, safeMode ? "JA" : "nein");
}

void markBootStableIfNeeded() {
  if (bootStableSaved || millis() < 15000) return;
  bootStableSaved = true;
  prefs.begin("laserharp", false);
  prefs.putBool("stable", true);
  prefs.putInt("bootStreak", 0);
  prefs.end();
  Serial.println("Boot stabil: 15s erreicht, Crash-Zaehler zurueckgesetzt.");
}

void loadCalibration() {
  prefs.begin("laserharp", true);
  darkAdcCal = prefs.getInt("dark", darkAdcCal);
  brightAdcCal = prefs.getInt("bright", brightAdcCal);
  modMinLight = prefs.getInt("modMin", (int)(modMinLight * 1000.0f)) / 1000.0f;
  modMaxLight = prefs.getInt("modMax", (int)(modMaxLight * 1000.0f)) / 1000.0f;
  modMode = (ModMode)(prefs.getUChar("modMode", 0) % 4);
  calibrated = prefs.getBool("cal", false);
  prefs.end();

  if (darkAdcCal - brightAdcCal < 250 ||
      modMaxLight - modMinLight < 0.08f) {
    darkAdcCal = 3600;
    brightAdcCal = 900;
    modMinLight = 0.25f;
    modMaxLight = 0.90f;
    calibrated = false;
  }
  darkAdcLive = darkAdcCal;
  updateThresholds();
}

// ---------------- MIDI ----------------
void sendModulation(int value, bool force = false) {
  if (value < 0) value = 0;
  if (value > 127) value = 127;
  if (!force && abs(value - lastSentMod) < 2) return;
  lastSentMod = value;
  modValue = value;

  if (modMode == MOD_CC1_CC74 || modMode == MOD_CC1) {
    midi.controlChange(1, (uint8_t)value, MIDI_CHANNEL);
  }
  if (modMode == MOD_CC1_CC74 || modMode == MOD_CC74) {
    midi.controlChange(74, (uint8_t)value, MIDI_CHANNEL);
  }
  if (modMode == MOD_PITCH_BEND) {
    // 0..127 -> Mitte bis +8191. Nur nach oben, damit die Saite
    // nicht dauerhaft verstimmt klingt.
    uint16_t bend = (uint16_t)(8192 + (value * 8191) / 127);
    midi.pitchBend(bend, MIDI_CHANNEL);
  }
}

void resetModulation() {
  // Alle Ziele einmal sauber zuruecksetzen, auch nach Moduswechsel.
  midi.controlChange(1, 0, MIDI_CHANNEL);
  midi.controlChange(74, 0, MIDI_CHANNEL);
  midi.pitchBend((uint16_t)8192, MIDI_CHANNEL);
  lastSentMod = -1;
  modValue = 0;
}

int velocityFromLight(float light) {
  float t = clamp01((light - modMinLight) /
                    max(0.05f, modMaxLight - modMinLight));
  return 55 + (int)(t * 65.0f);  // 55..120
}

void setNote(bool on) {
  if (on == noteOn) return;
  // Gegen MIDI-Flut, falls Sensor/Poti mal floaten oder wackeln.
  if (on && millis() - lastNoteOffAt < 60) return;
  noteOn = on;
  if (on) {
    int vel = velocityFromLight(lightAmount);
    midi.noteOn(midiNote, vel, MIDI_CHANNEL);
    lastSentMod = -1;  // Modulation sofort hinterherschicken
    Serial.printf("NOTE AN Note=%d Vel=%d Licht=%.2f\n",
                  midiNote, vel, lightAmount);
  } else {
    midi.noteOff(midiNote, 0, MIDI_CHANNEL);
    lastNoteOffAt = millis();
    resetModulation();
    Serial.printf("NOTE AUS Licht=%.2f\n", lightAmount);
  }
}

void blip(int count) {
  // Kleine hoerbare Phasen-Signale, falls ein Synth verbunden ist.
  for (int i = 0; i < count; i++) {
    midi.noteOn(88, 28, MIDI_CHANNEL);
    delay(65);
    midi.noteOff(88, 0, MIDI_CHANNEL);
    delay(65);
  }
}

// ---------------- Kalibration als Zustandsmaschine ----------------
// Nicht blockierend, damit Statusseite und OTA waehrenddessen leben.
enum CalState {
  CAL_IDLE,
  CAL_WAIT_DARK,
  CAL_DARK,
  CAL_WAIT_BRIGHT,
  CAL_BRIGHT,
  CAL_WAIT_SWEEP,
  CAL_SWEEP,
  CAL_WAIT_MOD_ONLY,
  CAL_MOD_ONLY
};

CalState calState = CAL_IDLE;
unsigned long calPhaseStart = 0;
long calSum = 0;
long calCount = 0;
int tempDarkAdc = 0;
int tempBrightAdc = 0;

float sweepValues[400];
int sweepCount = 0;

bool calibrationRunning() { return calState != CAL_IDLE; }

const char* calStateName() {
  switch (calState) {
    case CAL_IDLE: return "Bereit / keine Kalibration";
    case CAL_WAIT_DARK: return "Stufe 1/3 DUNKEL vorbereiten";
    case CAL_DARK: return "Stufe 1/3 DUNKEL messen";
    case CAL_WAIT_BRIGHT: return "Stufe 2/3 STARK vorbereiten";
    case CAL_BRIGHT: return "Stufe 2/3 STARK messen";
    case CAL_WAIT_SWEEP: return "Stufe 3/3 MOD-SWEEP vorbereiten";
    case CAL_SWEEP: return "Stufe 3/3 MOD-SWEEP laeuft";
    case CAL_WAIT_MOD_ONLY: return "MOD-KAL vorbereiten";
    case CAL_MOD_ONLY: return "MOD-KAL Sweep laeuft";
  }
  return "?";
}

const char* calInstruction() {
  switch (calState) {
    case CAL_IDLE: return "GPIO6 kurz = komplette Kalibration, GPIO7 lang = nur Mod-Sweep.";
    case CAL_WAIT_DARK: return "Hand weg vom Strahl, keine Reflexion.";
    case CAL_DARK: return "Hand weg lassen, Dunkelwert wird gemessen.";
    case CAL_WAIT_BRIGHT: return "Hand in den Strahl, staerkste Reflexion vorbereiten.";
    case CAL_BRIGHT: return "Hand ruhig in staerkster Reflexion halten.";
    case CAL_WAIT_SWEEP: return "Hand bereit machen fuer langsame Bewegung.";
    case CAL_SWEEP: return "Hand langsam schwach -> stark durch den Spielbereich bewegen.";
    case CAL_WAIT_MOD_ONLY: return "Hand bereit machen fuer langsame Bewegung.";
    case CAL_MOD_ONLY: return "Hand langsam schwach -> stark durch den Spielbereich bewegen.";
  }
  return "";
}

int calPhaseDurationMs() {
  switch (calState) {
    case CAL_WAIT_DARK: return 2000;
    case CAL_DARK: return 3000;
    case CAL_WAIT_BRIGHT: return 3000;
    case CAL_BRIGHT: return 3000;
    case CAL_WAIT_SWEEP: return 2000;
    case CAL_SWEEP: return 6000;
    case CAL_WAIT_MOD_ONLY: return 2000;
    case CAL_MOD_ONLY: return 6000;
    case CAL_IDLE: return 0;
  }
  return 0;
}

int calSecondsLeft() {
  int duration = calPhaseDurationMs();
  if (duration <= 0) return 0;
  long left = duration - (long)(millis() - calPhaseStart);
  if (left < 0) left = 0;
  return (int)((left + 999) / 1000);
}

void beginPhase(CalState state, const char* text) {
  calState = state;
  calPhaseStart = millis();
  calSum = 0;
  calCount = 0;
  setStatus(text);
}

void startFullCalibration() {
  setNote(false);
  resetModulation();
  beginPhase(CAL_WAIT_DARK,
             "KAL 1/3 DUNKEL: Hand weg, keine Reflexion. Gleich messen...");
}

void startModCalibration() {
  if (!calibrated) {
    startFullCalibration();
    return;
  }
  setNote(false);
  resetModulation();
  beginPhase(CAL_WAIT_MOD_ONLY,
             "MOD-KAL: Hand bereit. Gleich langsam schwach -> stark bewegen...");
}

void cancelCalibration() {
  if (!calibrationRunning()) return;
  calState = CAL_IDLE;
  setNote(false);
  resetModulation();
  setStatus("Kalibration abgebrochen. Alte Werte bleiben.");
}

int compareFloats(const void* a, const void* b) {
  float fa = *(const float*)a;
  float fb = *(const float*)b;
  if (fa < fb) return -1;
  if (fa > fb) return 1;
  return 0;
}

bool finishSweep(bool fullCalibration) {
  if (sweepCount < 40) {
    setStatus("Kalibration fehlgeschlagen: zu wenige Sweep-Werte. Alte Werte bleiben.");
    return false;
  }

  qsort(sweepValues, sweepCount, sizeof(float), compareFloats);
  // 5% und 95% statt Min/Max, damit ein einzelner Ausreisser
  // nicht den ganzen Mod-Bereich kaputt macht.
  float newMin = sweepValues[(sweepCount * 5) / 100];
  float newMax = sweepValues[(sweepCount * 95) / 100];

  bool expanded = false;
  if (newMax - newMin < 0.12f) {
    float center = (newMin + newMax) * 0.5f;
    newMin = clamp01(center - 0.06f);
    newMax = clamp01(center + 0.06f);
    expanded = true;
  }

  if (fullCalibration) {
    darkAdcCal = tempDarkAdc;
    brightAdcCal = tempBrightAdc;
    darkAdcLive = darkAdcCal;
  }
  modMinLight = newMin;
  modMaxLight = newMax;
  calibrated = true;
  updateThresholds();
  saveCalibration();

  char buf[192];
  snprintf(buf, sizeof(buf),
           "Kalibration fertig%s: Dunkel=%d Stark=%d Mod %.0f%%..%.0f%%, Note an ab %.0f%% Licht.",
           expanded ? " (Sweep klein, Bereich erweitert)" : "",
           darkAdcCal, brightAdcCal,
           modMinLight * 100.0f, modMaxLight * 100.0f,
           noteOnLight * 100.0f);
  setStatus(buf);
  blip(3);
  return true;
}

void updateCalibration() {
  if (!calibrationRunning()) return;
  unsigned long elapsed = millis() - calPhaseStart;

  switch (calState) {
    case CAL_WAIT_DARK:
      if (elapsed >= 2000) {
        blip(1);
        beginPhase(CAL_DARK, "KAL 1/3 misst DUNKEL: Hand weg lassen...");
      }
      break;

    case CAL_DARK:
      calSum += currentAdc;
      calCount++;
      if (elapsed >= 3000) {
        tempDarkAdc = calCount ? (int)(calSum / calCount) : currentAdc;
        char buf[192];
        snprintf(buf, sizeof(buf),
                 "KAL 2/3 STARK: Hand in Strahl, staerkste Reflexion. Dunkel=%d",
                 tempDarkAdc);
        beginPhase(CAL_WAIT_BRIGHT, buf);
      }
      break;

    case CAL_WAIT_BRIGHT:
      if (elapsed >= 3000) {
        blip(2);
        beginPhase(CAL_BRIGHT, "KAL 2/3 misst STARK: Hand ruhig halten...");
      }
      break;

    case CAL_BRIGHT: {
      calSum += currentAdc;
      calCount++;
      if (elapsed >= 3000) {
        tempBrightAdc = calCount ? (int)(calSum / calCount) : currentAdc;
        if (tempDarkAdc - tempBrightAdc < 250) {
          calState = CAL_IDLE;
          char buf[192];
          snprintf(buf, sizeof(buf),
                   "Kalibration fehlgeschlagen: Dunkel=%d Stark=%d. Reflexion muss ADC deutlich runterziehen. Alte Werte bleiben.",
                   tempDarkAdc, tempBrightAdc);
          setStatus(buf);
          blip(1);
        } else {
          sweepCount = 0;
          beginPhase(CAL_WAIT_SWEEP,
                     "KAL 3/3 MOD-SWEEP: Hand bereit, gleich langsam schwach -> stark bewegen...");
        }
      }
      break;
    }

    case CAL_WAIT_SWEEP:
      if (elapsed >= 2000) {
        sweepCount = 0;
        blip(1);
        beginPhase(CAL_SWEEP,
                   "KAL 3/3 SWEEP laeuft: Hand langsam durch ganzen Spielbereich bewegen...");
      }
      break;

    case CAL_WAIT_MOD_ONLY:
      if (elapsed >= 2000) {
        sweepCount = 0;
        blip(1);
        beginPhase(CAL_MOD_ONLY,
                   "MOD-SWEEP laeuft: Hand langsam schwach -> stark bewegen...");
      }
      break;

    case CAL_SWEEP:
    case CAL_MOD_ONLY: {
      bool full = (calState == CAL_SWEEP);
      float dark = full ? tempDarkAdc : darkAdcLive;
      float bright = full ? tempBrightAdc : brightAdcCal;
      if (sweepCount < 400) {
        sweepValues[sweepCount++] = adcToLight(adcSmooth, dark, bright);
      }
      if (elapsed >= 6000) {
        calState = CAL_IDLE;
        finishSweep(full);
      }
      break;
    }

    case CAL_IDLE:
      break;
  }
}

// ---------------- Knoepfe: kurz/lang, entprellt ----------------
struct Button {
  int pin;
  bool stablePressed = false;
  bool lastRawPressed = false;
  unsigned long rawChangedAt = 0;
  unsigned long pressedAt = 0;
  bool longFired = false;
};

Button calButton{CAL_BUTTON_PIN};
Button modButton{MOD_BUTTON_PIN};

// Rueckgabe: 0 = nichts, 1 = kurz losgelassen, 2 = lang erreicht
int updateButton(Button& b) {
  bool rawPressed = digitalRead(b.pin) == LOW;
  unsigned long now = millis();

  if (rawPressed != b.lastRawPressed) {
    b.lastRawPressed = rawPressed;
    b.rawChangedAt = now;
  }

  if (rawPressed != b.stablePressed && now - b.rawChangedAt >= 35) {
    b.stablePressed = rawPressed;
    if (b.stablePressed) {
      b.pressedAt = now;
      b.longFired = false;
    } else if (!b.longFired && now - b.pressedAt < 800) {
      return 1;
    }
  }

  if (b.stablePressed && !b.longFired && now - b.pressedAt >= 900) {
    b.longFired = true;
    return 2;
  }
  return 0;
}

void cycleModMode() {
  setNote(false);
  resetModulation();
  modMode = (ModMode)(((int)modMode + 1) % 4);
  saveCalibration();
  char buf[192];
  snprintf(buf, sizeof(buf), "Mod-Ziel: %s", modModeName());
  setStatus(buf);
  blip(1);
}

// ---------------- Pitch-Poti ----------------
float potSmooth = -1.0f;
int candidateNote = BASE_NOTE;
unsigned long candidateSince = 0;

void updatePitchPot() {
  static unsigned long lastRead = 0;
  if (millis() - lastRead < 50) return;
  lastRead = millis();

  int raw = analogRead(PITCH_POT_PIN);
  if (potSmooth < 0) potSmooth = raw;
  potSmooth = potSmooth * 0.75f + raw * 0.25f;

  int newCandidate = BASE_NOTE + map((int)potSmooth, 0, 4095, -12, 12);
  if (newCandidate != candidateNote) {
    candidateNote = newCandidate;
    candidateSince = millis();
  }

  // Erst uebernehmen, wenn der neue Schritt kurz stabil ist.
  // So zittert die Note an Poti-Grenzen nicht.
  if (candidateNote != midiNote && millis() - candidateSince >= 150) {
    bool wasOn = noteOn;
    if (wasOn) midi.noteOff(midiNote, 0, MIDI_CHANNEL);
    midiNote = candidateNote;
    Serial.printf("Pitch-Poti Note=%d\n", midiNote);
    if (wasOn && !calibrationRunning()) {
      midi.noteOn(midiNote, velocityFromLight(lightAmount), MIDI_CHANNEL);
      lastSentMod = -1;
    }
  }
}

// ---------------- WLAN / Web / OTA ----------------
unsigned long lastWifiTry = 0;
bool wifiWasConnected = false;

void updateWifi() {
  if (safeMode) return;

  // WLAN erst 3s nach USB-MIDI starten. Das trennt die Stromspitzen
  // von USB-Enumeration und WLAN-Verbindung beim Booten.
  if (!wifiStarted) {
    if (millis() < 3000) return;
    wifiStarted = true;
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.setTxPower(WIFI_POWER_11dBm);  // weniger Stromspitzen als Max-Power
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    lastWifiTry = millis();
    Serial.println("WLAN startet jetzt (3s nach Boot).");
    return;
  }

  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiWasConnected) {
    Serial.printf("WLAN verbunden, IP: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("Status: http://%s/  OTA: http://%s/update\n",
                  WiFi.localIP().toString().c_str(),
                  WiFi.localIP().toString().c_str());
  }
  wifiWasConnected = connected;

  if (!connected && millis() - lastWifiTry >= 15000) {
    lastWifiTry = millis();
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  }
}

String statusHtml() {
  String html;
  html.reserve(2200);
  html += "<!doctype html><html><head><meta charset='utf-8'>";
  html += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  html += "<meta http-equiv='refresh' content='1'>";
  html += "<title>Laserharfe V5</title>";
  html += "<style>body{font-family:system-ui;background:#10131f;color:#f4f1ff;padding:20px}";
  html += ".card{max-width:560px;margin:auto;background:#1b2033;border-radius:18px;padding:20px}";
  html += ".big{font-size:42px;font-weight:700}.bar{height:22px;background:#333a55;border-radius:99px;overflow:hidden}";
  html += ".fill{height:100%;background:#7CFC9A}button{font-size:17px;padding:12px 16px;margin:6px;border:0;border-radius:12px}";
  html += "a{color:#c9b8ff}</style></head><body><div class='card'>";
  html += "<h1>Laserharfe V5 :3</h1>";
  html += "<p><b>";
  html += statusText;
  html += "</b></p>";
  html += "<div style='background:#2a2140;border:2px solid #a98bff;border-radius:14px;padding:14px;margin:14px 0'>";
  html += "<div style='font-size:26px;font-weight:700'>";
  html += calStateName();
  html += "</div><div>";
  html += calInstruction();
  if (calibrationRunning()) {
    html += "<br><b>Noch ca. ";
    html += String(calSecondsLeft());
    html += " Sekunden</b>";
  }
  html += "</div></div>";
  html += "<div class='big'>";
  html += String((int)(lightAmount * 100.0f));
  html += "% Licht</div>";
  html += "<div class='bar'><div class='fill' style='width:";
  html += String((int)(lightAmount * 100.0f));
  html += "%'></div></div>";
  html += "<p>ADC ROT/GPIO4: ";
  html += String(currentAdc);
  html += " &middot; Note: ";
  html += noteOn ? "AN" : "aus";
  html += " &middot; MIDI-Note: ";
  html += String(midiNote);
  html += "<br>Modulation: ";
  html += String(modValue);
  html += " &middot; Ziel: ";
  html += modModeName();
  html += "<br>Kalibriert: ";
  html += calibrated ? "ja" : "noch nicht";
  html += " &middot; Dunkel: ";
  html += String(darkAdcCal);
  html += " &middot; Stark: ";
  html += String(brightAdcCal);
  html += "<br>Mod-Bereich: ";
  html += String((int)(modMinLight * 100.0f));
  html += "% bis ";
  html += String((int)(modMaxLight * 100.0f));
  html += "% &middot; Note an ab ";
  html += String((int)(noteOnLight * 100.0f));
  html += "%<br>Letzter Reset: ";
  html += resetReasonName(bootResetReason);
  html += " (";
  html += String(bootResetReason);
  html += ")<br>Boot #";
  html += String(bootCount);
  html += " &middot; Uptime ";
  html += String((int)(millis() / 1000));
  html += "s &middot; SafeMode ";
  html += safeMode ? "JA" : "nein";
  html += "</p>";
  html += "<form method='post' action='/calibrate'><button>Komplette Kalibration</button></form>";
  html += "<form method='post' action='/modcal'><button>Nur Mod-Sweep</button></form>";
  html += "<form method='post' action='/mode'><button>Mod-Ziel wechseln</button></form>";
  html += "<p>Hand weg = dunkel/Note aus. Hand im Strahl = Reflexion/Note an.</p>";
  html += "<p><a href='/update'>ElegantOTA Update</a></p>";
  html += "</div></body></html>";
  return html;
}

void setupWeb() {
  server.on("/", HTTP_GET, []() {
    server.send(200, "text/html; charset=utf-8", statusHtml());
  });
  server.on("/calibrate", HTTP_POST, []() {
    startFullCalibration();
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Kalibration startet");
  });
  server.on("/modcal", HTTP_POST, []() {
    startModCalibration();
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Mod-Kalibration startet");
  });
  server.on("/mode", HTTP_POST, []() {
    cycleModMode();
    server.sendHeader("Location", "/");
    server.send(303, "text/plain", "Mod-Ziel gewechselt");
  });
  server.on("/status", HTTP_GET, []() {
    char buf[320];
    snprintf(buf, sizeof(buf),
             "adc=%d light=%.3f note=%d midiNote=%d mod=%d mode=%s calibrated=%d dark=%d bright=%d boot=%d uptime=%lu reset=%d safeMode=%d calState=%s calLeft=%d status=%s\n",
             currentAdc, lightAmount, noteOn ? 1 : 0, midiNote,
             modValue, modModeName(), calibrated ? 1 : 0,
             darkAdcCal, brightAdcCal, bootCount,
             (unsigned long)(millis() / 1000), bootResetReason,
             safeMode ? 1 : 0, calStateName(), calSecondsLeft(), statusText);
    server.send(200, "text/plain; charset=utf-8", buf);
  });

  ElegantOTA.begin(&server);
  ElegantOTA.setAuth(OTA_USER, OTA_PASS);
  server.begin();
}

// ---------------- Setup / Loop ----------------
void setup() {
  Serial.begin(115200);
  delay(300);
  bootResetReason = (int)esp_reset_reason();
  Serial.printf("\nLaserharfe V5 Reflexion+Modulation, Reset-Grund=%d (%s)\n",
                bootResetReason, resetReasonName(bootResetReason));

  pinMode(CAL_BUTTON_PIN, INPUT_PULLUP);
  pinMode(MOD_BUTTON_PIN, INPUT_PULLUP);
  pinMode(LM393_PIN, INPUT_PULLUP);  // nur damit GPIO5 nicht floatet
  analogReadResolution(12);
  analogSetPinAttenuation(SENSOR_PIN, ADC_11db);
  analogSetPinAttenuation(PITCH_POT_PIN, ADC_11db);

  loadBootDiagnostics();
  loadCalibration();

  midi.begin();
  USB.begin();

  if (!safeMode) {
    setupWeb();
  } else {
    Serial.println("SAFE MODE: WLAN/Web/OTA aus. GPIO7 beim Einschalten halten erzwingt WLAN.");
  }

  if (safeMode) {
    setStatus("SAFE MODE ohne WLAN: USB-MIDI laeuft. GPIO7 beim Einschalten halten = WLAN erzwingen.");
  } else if (calibrated) {
    setStatus("Bereit mit gespeicherter Kalibration. Hand rein = Note an + Modulation.");
  } else {
    setStatus("Bereit, noch nicht kalibriert. GPIO6 kurz druecken.");
  }
  Serial.println("Pins unveraendert: ROT GPIO4, Pitch GPIO8, Kal GPIO6, Mod GPIO7.");
  Serial.println("GPIO7 kurz=Mod-Ziel, lang=nur Mod-Sweep.");
}

void loop() {
  if (!safeMode) {
    server.handleClient();
    ElegantOTA.loop();
  }
  updateWifi();
  markBootStableIfNeeded();

  int calEvent = updateButton(calButton);
  if (calEvent == 1 && !calibrationRunning()) startFullCalibration();
  if (calEvent == 2) cancelCalibration();

  int modEvent = updateButton(modButton);
  if (modEvent == 1 && !calibrationRunning()) cycleModMode();
  if (modEvent == 2 && !calibrationRunning()) startModCalibration();

  // Sensor alle 10 ms lesen. Vier schnelle Samples mitteln.
  static unsigned long lastSensorRead = 0;
  if (millis() - lastSensorRead >= 10) {
    lastSensorRead = millis();
    long sum = 0;
    for (int i = 0; i < 4; i++) sum += analogRead(SENSOR_PIN);
    currentAdc = (int)(sum / 4);

    if (adcSmooth > 4000.0f && currentAdc < 1000) adcSmooth = currentAdc;
    adcSmooth = adcSmooth * 0.65f + currentAdc * 0.35f;
    lightAmount = adcToLight(adcSmooth, darkAdcLive, brightAdcCal);

    updateCalibration();
    updatePitchPot();

    if (!calibrationRunning()) {
      // Langsame Dunkel-Anpassung gegen Raumlicht/Nachbarstrahlen.
      // Nur wenn wirklich keine Hand da ist und nur in engem Bereich.
      if (!noteOn && lightAmount < 0.06f) {
        float range = max(250.0f, (float)(darkAdcCal - brightAdcCal));
        float lowLimit = darkAdcCal - range * 0.12f;
        float highLimit = darkAdcCal + range * 0.12f;
        darkAdcLive += (adcSmooth - darkAdcLive) * 0.002f;
        if (darkAdcLive < lowLimit) darkAdcLive = lowLimit;
        if (darkAdcLive > highLimit) darkAdcLive = highLimit;
        lightAmount = adcToLight(adcSmooth, darkAdcLive, brightAdcCal);
      }

      // Drei gleiche Samples hintereinander gegen Flackern/Crosstalk.
      if (!noteOn) {
        if (lightAmount >= noteOnLight) {
          if (++triggerCount >= 3) {
            triggerCount = 0;
            releaseCount = 0;
            setNote(true);
          }
        } else {
          triggerCount = 0;
        }
      } else {
        if (lightAmount <= noteOffLight) {
          if (++releaseCount >= 3) {
            releaseCount = 0;
            triggerCount = 0;
            setNote(false);
          }
        } else {
          releaseCount = 0;
        }
      }

      if (noteOn) {
        float t = clamp01((lightAmount - modMinLight) /
                          max(0.05f, modMaxLight - modMinLight));
        // Leichte Kurve: unten feiner spielbar, oben trotzdem voll.
        t = powf(t, 0.75f);
        sendModulation((int)(t * 127.0f));
      }
    }
  }

  static unsigned long lastPrint = 0;
  if (millis() - lastPrint >= 5000) {
    lastPrint = millis();
    Serial.printf("ADC=%d Licht=%.0f%% Note=%s Mod=%d (%s) %s\n",
                  currentAdc, lightAmount * 100.0f,
                  noteOn ? "AN" : "aus", modValue, modModeName(),
                  calibrationRunning() ? statusText : "");
  }

  delay(2);
}
