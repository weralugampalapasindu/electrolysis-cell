/*
  ELECTROLYSIS PLANT  -  simple menu driven version
  Board: ESP32-S3 N16R8 (Arduino-ESP32 core 3.x)
  Libraries: Adafruit SSD1306, Adafruit GFX, Keypad, OneWire, DallasTemperature

  STORY OF THE PROGRAM
    1. Power on -> connect to your WiFi -> sensors warm up
    2. SAFETY CHECK (first check)           -> then HOME menu
    3. You choose "Start process"
    4. SAFETY CHECK (before) -> run -> SAFETY CHECK (during, all the time)
    5. Process ends -> fan vents the gas -> SAFETY CHECK (after)
    6. Screen says "Safe to open the LID" -> back to HOME

  TWO WAYS TO USE IT
    A) OLED + keypad     B) Web page (type the IP address shown on the OLED)

  KEYPAD
    Menu:  A = up   B = down   # = select      Typing numbers: C = delete, # = OK, * = cancel
    While running: * = stop      Fault: # = clear the fault      D = EMERGENCY STOP (always)
*/

#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Keypad.h>
#include <OneWire.h>
#include <DallasTemperature.h>

// =====================================================================
// 1. SETTINGS  (everything you may want to change is here)
// =====================================================================

// ---- WiFi ----
const char* WIFI_SSID     = "UserName";      // your home WiFi (must be 2.4 GHz)
const char* WIFI_PASSWORD = "Password";

// ---- Pins ----
const int PIN_SDA        = 8;     // I2C data  (OLED + INA3221)
const int PIN_SCL        = 9;     // I2C clock
const int PIN_MOTOR_EN   = 4;     // L298N ENA (PWM)
const int PIN_MOTOR_IN1  = 5;
const int PIN_MOTOR_IN2  = 6;
const int PIN_TEMP       = 7;     // temperature probe
const int PIN_GAS        = 1;     // gas sensor
const int PIN_FLAME      = 2;     // flame sensor
const int PIN_RELAY_FAN  = 15;
const int PIN_RELAY_PUMP = 16;
const int PIN_BUZZER     = 41;

// ---- Keypad ----
byte rowPins[4] = {10, 11, 12, 13};
byte colPins[4] = {14, 21, 39, 40};
char keyMap[4][4] = {
  {'1', '2', '3', 'A'},
  {'4', '5', '6', 'B'},
  {'7', '8', '9', 'C'},
  {'*', '0', '#', 'D'}
};

// ---- Hardware ----
const int   OLED_ADDRESS = 0x3C;
const int   INA_ADDRESS  = 0x40;
const float SHUNT_OHMS   = 0.1;
const bool  RELAY_ACTIVE_LOW = true;    // relay ON when the pin is LOW
const bool  FLAME_ACTIVE_LOW = true;    // flame sensor gives LOW when it sees fire

// ---- Gas sensor ----
const bool  GAS_USE_DO         = true;  // true = DO pin (alarm), false = AO pin (number)
const bool  GAS_DO_ACTIVE_LOW  = true;  // most modules: DO is LOW when gas is detected
const int   GAS_ALARM_VALUE    = 2600;  // AO mode only: alarm when the reading is >= this

// ---- Buzzer ----
const bool BUZZER_PASSIVE = false;     // false = active buzzer (just ON/OFF), true = passive (needs a tone)
const int  BUZZER_FREQ    = 2500;      // tone pitch, used only for a passive buzzer

// ---- Safety limits and times ----
const int   MAX_CURRENT_MA = 1500;      // highest current you may set
const float MAX_TEMP_C     = 45.0;      // stop if the liquid is hotter than this
const unsigned long WARMUP_MS     = 60000;   // sensor warm-up after power on
const unsigned long PRECHECK_MS   = 8000;    // fan + pump run before power is applied
const unsigned long PURGE_MS      = 60000;   // fan runs this long after the process
const unsigned long SAFE_SHOW_MS  = 10000;   // "Safe to open the LID" stays this long
const unsigned long NO_CURRENT_MS = 4000;    // full power but no current = broken circuit

// =====================================================================
// 2. VARIABLES
// =====================================================================

// The program is always in exactly ONE of these states
enum State { ST_STARTUP, ST_HOME, ST_PRECHECK, ST_RUNNING, ST_PURGING, ST_SAFE, ST_FAULT };
State state = ST_STARTUP;
unsigned long stateStartTime = 0;
unsigned long bootTime = 0;

// What the OLED shows while the state is HOME
enum Screen { UI_MENU, UI_EDIT_CURRENT, UI_EDIT_TIME, UI_SENSORS, UI_NETWORK };
Screen screen = UI_MENU;

const char* menuItems[] = {"Start process", "Set current", "Set time", "Sensors",
                           "Fan on/off", "Pump on/off", "Network info", "Safety check"};
const int MENU_COUNT = 8;
int menuIndex = 0;       // which item the > arrow points at
int menuTop = 0;         // first item shown on screen

// User settings
int setCurrent_mA = 300;
int runTime_min   = 5;

// Sensor readings
float current_mA = 0, voltage_V = 0, temperature_C = -127;
int   gasValue = 0;           // AO mode: 0..4095.  DO mode: 0 or 1
bool  gasAlarm = false;
bool  flameSeen = false;
bool  powerMonitorOk = false;

// Outputs
float pwmDuty = 0;            // 0..1023
bool  fanOn = false, pumpOn = false;

String faultMessage = "";
unsigned long runStartTime = 0;
unsigned long fullPowerSince = 0;

// Typing numbers on the keypad / short messages on the OLED
String typedNumber = "";
String popupText = "";
unsigned long popupUntil = 0;

// Library objects
Adafruit_SSD1306 display(128, 32, &Wire, -1);
bool oledOk = false;
Keypad keypad = Keypad(makeKeymap(keyMap), rowPins, colPins, 4, 4);
OneWire oneWire(PIN_TEMP);
DallasTemperature tempSensor(&oneWire);
WebServer server(80);

// =====================================================================
// 3. OUTPUTS: fan, pump, power
// =====================================================================

void setFan(bool on) {
  fanOn = on;
  digitalWrite(PIN_RELAY_FAN, RELAY_ACTIVE_LOW ? !on : on);
}

void setPump(bool on) {
  pumpOn = on;
  digitalWrite(PIN_RELAY_PUMP, RELAY_ACTIVE_LOW ? !on : on);
}

// 0 = off, 1023 = full power (about 10 V from a 12 V supply)
void setPower(float duty) {
  pwmDuty = constrain(duty, 0, 1023);
  if (pwmDuty < 1) {
    digitalWrite(PIN_MOTOR_IN1, LOW);
    digitalWrite(PIN_MOTOR_IN2, LOW);
    ledcWrite(PIN_MOTOR_EN, 0);
  } else {
    digitalWrite(PIN_MOTOR_IN1, HIGH);
    digitalWrite(PIN_MOTOR_IN2, LOW);
    ledcWrite(PIN_MOTOR_EN, (int)pwmDuty);
  }
}

// ---- Buzzer: switch it on/off ----
void setBuzzer(bool on) {
  static bool lastOn = false;
  if (on == lastOn) return;                        // nothing changed
  lastOn = on;
  if (BUZZER_PASSIVE) {
    if (on) tone(PIN_BUZZER, BUZZER_FREQ); else noTone(PIN_BUZZER);
  } else {
    digitalWrite(PIN_BUZZER, on);
  }
}

// ---- Buzzer: play a pattern without blocking the program ----
// beep(3, 200, 150) = 3 beeps, each 200 ms long, with 150 ms silence between them
int beepsLeft = 0;
unsigned long beepOnMs = 100, beepOffMs = 100;
unsigned long beepChangeTime = 0;
bool beepIsOn = false;

void beep(int count, unsigned long onMs, unsigned long offMs) {
  beepsLeft = count;
  beepOnMs = onMs;
  beepOffMs = offMs;
  beepChangeTime = 0;                              // start straight away
}

void warningBeep() { beep(3, 80, 80); }            // three quick beeps

// Called all the time from loop()
void updateBuzzer() {
  unsigned long now = millis();

  if (state == ST_FAULT) {                         // FAULT = continuous alarm until cleared
    beepsLeft = 0;
    beepIsOn = false;
    setBuzzer((now / 300) % 2 == 0);
    return;
  }

  if (beepIsOn) {                                  // a beep is sounding: stop it when its time is over
    if (now - beepChangeTime >= beepOnMs) { setBuzzer(false); beepIsOn = false; beepChangeTime = now; }
  } else if (beepsLeft > 0) {                      // silence: start the next beep when it is time
    if (now - beepChangeTime >= beepOffMs) { setBuzzer(true); beepIsOn = true; beepChangeTime = now; beepsLeft--; }
  } else {
    setBuzzer(false);
  }
}

// =====================================================================
// 4. SENSORS
// =====================================================================

// Read one 16-bit register from the INA3221 power monitor
int readIna(byte reg) {
  Wire.beginTransmission(INA_ADDRESS);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) { powerMonitorOk = false; return 0; }
  if (Wire.requestFrom((uint8_t)INA_ADDRESS, (uint8_t)2) < 2) { powerMonitorOk = false; return 0; }
  powerMonitorOk = true;
  int high = Wire.read();
  int low  = Wire.read();
  return (int16_t)((high << 8) | low);
}

void readSensors() {
  // --- Current and voltage (INA3221 channel 1) ---
  int shunt = readIna(0x01);                       // voltage across the shunt resistor
  if (powerMonitorOk) {
    float shunt_mV = (shunt >> 3) * 0.04;          // each step = 40 microvolt
    float newCurrent = shunt_mV / SHUNT_OHMS;      // Ohm's law: I = V / R
    current_mA = 0.7 * current_mA + 0.3 * newCurrent;
    voltage_V  = (readIna(0x02) >> 3) * 0.008;     // each step = 8 millivolt
  }

  // --- Gas sensor ---
  if (GAS_USE_DO) {
    static int gasCount = 0;
    int level = digitalRead(PIN_GAS);
    bool gasNow = GAS_DO_ACTIVE_LOW ? (level == LOW) : (level == HIGH);
    gasCount = gasNow ? min(gasCount + 1, 5) : 0;
    gasAlarm = (gasCount >= 3);                    // 3 reads in a row
    gasValue = gasAlarm ? 1 : 0;
  } else {
    long total = 0;
    for (int i = 0; i < 8; i++) total += analogRead(PIN_GAS);
    gasValue = total / 8;
    gasAlarm = (gasValue >= GAS_ALARM_VALUE);
  }

  // --- Flame sensor (3 reads in a row) ---
  static int flameCount = 0;
  int pinValue = digitalRead(PIN_FLAME);
  bool flameNow = FLAME_ACTIVE_LOW ? (pinValue == LOW) : (pinValue == HIGH);
  flameCount = flameNow ? min(flameCount + 1, 5) : 0;
  flameSeen = (flameCount >= 3);

  // --- Temperature (once per second) ---
  static unsigned long lastTempTime = 0;
  if (millis() - lastTempTime >= 1000) {
    float t = tempSensor.getTempCByIndex(0);
    temperature_C = (t < -100) ? -127 : t;         // -127 = probe not found
    tempSensor.requestTemperatures();
    lastTempTime = millis();
  }
}

// =====================================================================
// 5. SAFETY CHECK
//    Returns "" when everything is safe, otherwise a short problem text.
//    The SAME function is used at start-up, before, during and after.
// =====================================================================

String checkSafety(bool processRunning) {
  if (!powerMonitorOk)            return "Power monitor ERR";
  if (flameSeen)                  return "FLAME detected";
  if (gasAlarm)                   return "Gas level HIGH";
  if (temperature_C < -100)       return "Temp probe ERR";
  if (temperature_C > MAX_TEMP_C) return "Over temperature";

  if (processRunning) {
    if (current_mA > MAX_CURRENT_MA) return "Over current";
    if (!fanOn)                      return "Fan not running";
    if (!pumpOn)                     return "Pump not running";

    // Full power but almost no current = wires or electrodes not connected
    if (pwmDuty > 800) {
      if (fullPowerSince == 0) fullPowerSince = millis();
      if (millis() - fullPowerSince > NO_CURRENT_MS && current_mA < 20) return "No cell current";
    } else {
      fullPowerSince = 0;
    }
  }
  return "";
}

// =====================================================================
// 6. PROCESS CONTROL (state machine)
// =====================================================================

void changeState(State newState) {
  state = newState;
  stateStartTime = millis();
}

// Something is wrong: power off, fan ON to ventilate, wait for the user
void goToFault(String reason) {
  setPower(0);                                     // 1) cut the power to the bath FIRST
  setPump(false);
  setFan(true);
  faultMessage = reason;
  changeState(ST_FAULT);
}

String startProcess() {
  if (state != ST_HOME) return "Not at home";
  String problem = checkSafety(false);
  if (problem != "") { warningBeep(); return problem; }   // power is already off here
  setFan(true);
  setPump(true);
  beep(2, 120, 120);                               // "starting" beeps
  changeState(ST_PRECHECK);
  return "Checking...";
}

String stopProcess() {
  if (state == ST_RUNNING || state == ST_PRECHECK) {
    setPower(0);
    beep(2, 200, 150);
    changeState(ST_PURGING);
    return "Stopping";
  }
  return "Nothing running";
}

String acknowledgeFault() {
  if (state != ST_FAULT) return "No fault";
  String problem = checkSafety(false);
  if (problem != "") return problem;           // still unsafe
  setFan(false);
  faultMessage = "";
  screen = UI_MENU;
  changeState(ST_HOME);
  return "Fault cleared";
}

// Called every 100 ms
void updateProcess() {
  unsigned long now = millis();
  String problem;

  switch (state) {

    case ST_STARTUP:                               // wait for warm-up, then first safety check
      if (now - bootTime >= WARMUP_MS) {
        problem = checkSafety(false);
        if (problem == "") { screen = UI_MENU; beep(2, 100, 100); changeState(ST_HOME); }   // system ready
        else goToFault(problem);
      }
      break;

    case ST_HOME:                                  // keep watching even when idle
      problem = checkSafety(false);
      if (problem != "") goToFault(problem);
      break;

    case ST_PRECHECK:                              // fan + pump run, safety checked
      problem = checkSafety(false);
      if (problem != "") { goToFault(problem); break; }
      if (now - stateStartTime > PRECHECK_MS) {
        runStartTime = now;
        fullPowerSince = 0;
        beep(1, 600, 0);                           // one long beep: power is being applied
        changeState(ST_RUNNING);
      }
      break;

    case ST_RUNNING: {
      problem = checkSafety(true);
      if (problem != "") { goToFault(problem); break; }

      if (now - runStartTime >= (unsigned long)runTime_min * 60000UL) {   // time is up
        setPower(0);
        beep(3, 200, 150);                         // process finished
        changeState(ST_PURGING);
        break;
      }
      // Current control: too low -> more power, too high -> less power
      float error = setCurrent_mA - current_mA;
      setPower(pwmDuty + 0.02 * error);
      break;
    }

    case ST_PURGING:                               // fan vents the gas, then final check
      setPower(0);
      if (now - stateStartTime > 5000) setPump(false);
      if (now - stateStartTime > PURGE_MS) {
        if (checkSafety(false) == "") {
          setFan(false);
          beep(2, 400, 200);                       // two long beeps: safe
          changeState(ST_SAFE);                    // shows "Safe to open the LID"
        } else if (now - stateStartTime > 300000UL) {
          goToFault("Gas not clearing");
        }
      }
      break;

    case ST_SAFE:                                  // message stays for a few seconds
      if (now - stateStartTime > SAFE_SHOW_MS) { screen = UI_MENU; changeState(ST_HOME); }
      break;

    case ST_FAULT:
      setPower(0);
      break;
  }

}

// Network text for the screen
String wifiText() { return WiFi.status() == WL_CONNECTED ? "WiFi connected" : "No WiFi"; }
String ipAddress() { return WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "not connected"; }

// =====================================================================
// 7. OLED SCREEN
//    128 x 32 pixels = 4 lines of 21 characters
// =====================================================================

void show4(String l1, String l2, String l3, String l4) {
  if (!oledOk) return;
  String lines[4] = {l1, l2, l3, l4};
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  for (int i = 0; i < 4; i++) {
    display.setCursor(0, i * 8);
    display.print(lines[i].substring(0, 21));
  }
  display.display();
}

void showPopup(String text) {
  popupText = text;
  popupUntil = millis() + 2000;
}

const char* stateName() {
  switch (state) {
    case ST_STARTUP:  return "STARTING";
    case ST_HOME:     return "HOME";
    case ST_PRECHECK: return "CHECKING";
    case ST_RUNNING:  return "RUNNING";
    case ST_PURGING:  return "VENTING";
    case ST_SAFE:     return "SAFE";
    default:          return "FAULT";
  }
}

String timeLeftText(long seconds) {
  if (seconds < 0) seconds = 0;
  char buf[12];
  snprintf(buf, sizeof(buf), "%02ld:%02ld", seconds / 60, seconds % 60);
  return String(buf);
}

void updateDisplay() {
  char a[30], b[30], c[30], d[30];
  char tempText[12];
  if (temperature_C < -100) strcpy(tempText, "n/a");
  else snprintf(tempText, sizeof(tempText), "%.1fC", temperature_C);

  // A short message (after a key press) is shown first
  if (millis() < popupUntil) { show4("", popupText, "", ""); return; }

  switch (state) {

    case ST_STARTUP: {
      long left = (long)(WARMUP_MS / 1000) - (long)((millis() - bootTime) / 1000);
      show4("Starting up...", ipAddress(), "Safety check in", timeLeftText(left));
      return;
    }

    case ST_PRECHECK:
      show4("SAFETY CHECK", "Fan + pump ON", "Please wait...", "* = cancel");
      return;

    case ST_RUNNING: {
      long left = (long)runTime_min * 60 - (long)((millis() - runStartTime) / 1000);
      snprintf(a, sizeof(a), "RUNNING  %s", timeLeftText(left).c_str());
      snprintf(b, sizeof(b), "I:%d / %d mA", (int)current_mA, setCurrent_mA);
      snprintf(c, sizeof(c), "V:%.1f  T:%s", voltage_V, tempText);
      show4(a, b, c, "* = stop");
      return;
    }

    case ST_PURGING: {
      long left = (long)(PURGE_MS / 1000) - (long)((millis() - stateStartTime) / 1000);
      show4("Process finished", "Venting the gas...", "Fan is ON", "Final check " + timeLeftText(left));
      return;
    }

    case ST_SAFE:
      show4("SAFETY CHECK OK", "Safe to open", "the LID", "");
      return;

    case ST_FAULT:
      show4("!! FAULT !!", faultMessage, "Fix the problem,", "then press #");
      return;

    case ST_HOME:
      break;                                        // handled below
  }

  // ---- HOME screens ----
  if (screen == UI_MENU) {
    String header = "MENU  A/B move #=OK";
    String l[3];
    for (int i = 0; i < 3; i++) {
      int item = menuTop + i;
      if (item < MENU_COUNT) l[i] = String(item == menuIndex ? ">" : " ") + menuItems[item];
      else l[i] = "";
    }
    show4(header, l[0], l[1], l[2]);
  } else if (screen == UI_EDIT_CURRENT) {
    show4("Set current (mA)", typedNumber + "_", "# = OK   * = cancel", "C = delete");
  } else if (screen == UI_EDIT_TIME) {
    show4("Set time (minutes)", typedNumber + "_", "# = OK   * = cancel", "C = delete");
  } else if (screen == UI_SENSORS) {
    snprintf(a, sizeof(a), "V:%.2f  I:%d mA", voltage_V, (int)current_mA);
    snprintf(b, sizeof(b), "Temp: %s", tempText);
    if (GAS_USE_DO) snprintf(c, sizeof(c), "Gas: %s", gasAlarm ? "ALARM" : "ok");
    else            snprintf(c, sizeof(c), "Gas: %d (alarm %d)", gasValue, GAS_ALARM_VALUE);
    snprintf(d, sizeof(d), "Flame: %s", flameSeen ? "YES" : "no");
    show4(a, b, c, d);
  } else {
    show4(wifiText(), ipAddress(), "Open in a browser", "* = back");
  }
}

// =====================================================================
// 8. KEYPAD
// =====================================================================

void runMenuItem(int item) {
  switch (item) {
    case 0: showPopup(startProcess()); break;
    case 1: typedNumber = ""; screen = UI_EDIT_CURRENT; break;
    case 2: typedNumber = ""; screen = UI_EDIT_TIME; break;
    case 3: screen = UI_SENSORS; break;
    case 4: setFan(!fanOn);   showPopup(fanOn ? "Fan ON" : "Fan OFF"); break;
    case 5: setPump(!pumpOn); showPopup(pumpOn ? "Pump ON" : "Pump OFF"); break;
    case 6: screen = UI_NETWORK; break;
    case 7: {
      String problem = checkSafety(false);
      showPopup(problem == "" ? "Safety check OK" : problem);
      break;
    }
  }
}

void handleHomeKey(char key) {
  if (screen == UI_MENU) {
    if (key == 'A' && menuIndex > 0)              menuIndex--;
    if (key == 'B' && menuIndex < MENU_COUNT - 1) menuIndex++;
    if (menuIndex < menuTop)     menuTop = menuIndex;       // keep the arrow on screen
    if (menuIndex > menuTop + 2) menuTop = menuIndex - 2;
    if (key == '#') runMenuItem(menuIndex);
    return;
  }

  if (screen == UI_EDIT_CURRENT || screen == UI_EDIT_TIME) {
    if (key >= '0' && key <= '9' && typedNumber.length() < 4) {
      typedNumber += key;
    } else if (key == 'C' && typedNumber.length() > 0) {
      typedNumber.remove(typedNumber.length() - 1);
    } else if (key == '*') {
      screen = UI_MENU;
    } else if (key == '#' && typedNumber.length() > 0) {
      int value = typedNumber.toInt();
      if (screen == UI_EDIT_CURRENT) {
        if (value >= 50 && value <= MAX_CURRENT_MA) { setCurrent_mA = value; screen = UI_MENU; }
        else { showPopup("Use 50 - 1500"); warningBeep(); }
      } else {
        if (value >= 1 && value <= 240) { runTime_min = value; screen = UI_MENU; }
        else { showPopup("Use 1 - 240"); warningBeep(); }
      }
    }
    return;
  }

  screen = UI_MENU;                                // sensors / network: any key goes back
}

void handleKey(char key) {
  if (key == 'D') {                                // emergency stop: works in every state
    goToFault("EMERGENCY STOP");
    return;
  }
  switch (state) {
    case ST_HOME:     handleHomeKey(key); break;
    case ST_PRECHECK:
    case ST_RUNNING:  if (key == '*') showPopup(stopProcess()); break;
    case ST_SAFE:     screen = UI_MENU; changeState(ST_HOME); break;
    case ST_FAULT:    if (key == '#') showPopup(acknowledgeFault()); break;
    default: break;
  }
}

// =====================================================================
// 9. WEB APP
// =====================================================================

const char WEB_PAGE[] PROGMEM = R"HTML(
<!DOCTYPE html>
<html>
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Electrolysis</title>
  <style>
    body   { font-family: sans-serif; max-width: 480px; margin: 20px auto; padding: 0 12px; background: #eef3f4; color: #123; }
    .box   { background: white; border-radius: 8px; padding: 12px; margin-bottom: 12px; }
    #state { font-size: 1.6rem; font-weight: bold; }
    #msg2  { font-weight: bold; margin-top: 6px; }
    button { padding: 10px 14px; margin: 3px 0; font-size: 1rem; border: 0; border-radius: 6px; background: #0b5fa5; color: white; }
    button.red { background: #b00020; }
    input  { width: 80px; padding: 6px; font-size: 1rem; }
  </style>
</head>
<body>
  <div class="box">
    <div id="state">...</div>
    <div id="msg2"></div>
  </div>

  <div class="box" id="data">Loading...</div>

  <div class="box">
    Current (mA): <input id="ma" type="number">
    Time (min): <input id="min" type="number">
    <button onclick="saveSettings()">Save</button>
  </div>

  <div class="box">
    <button onclick="send('start')">Start</button>
    <button onclick="send('stop')">Stop</button>
    <button onclick="send('ack')">Clear fault</button>
    <button onclick="send('check')">Safety check</button><br>
    <button onclick="send('fan')">Fan</button>
    <button onclick="send('pump')">Pump</button>
    <button class="red" onclick="send('estop')">EMERGENCY STOP</button>
    <div id="reply"></div>
  </div>

<script>
  let firstLoad = true;

  function refresh() {
    fetch('/status')
      .then(r => r.json())
      .then(d => {
        const stateBox = document.getElementById('state');
        const msg = document.getElementById('msg2');
        stateBox.textContent = d.state;
        msg.textContent = '';
        stateBox.style.color = '#123';
        if (d.state == 'SAFE')    { stateBox.textContent = 'Safe to open the LID'; stateBox.style.color = '#0a7d5a'; }
        if (d.state == 'FAULT')   { msg.textContent = d.fault; msg.style.color = '#b00020'; stateBox.style.color = '#b00020'; }
        if (d.state == 'RUNNING') { msg.textContent = 'Time left: ' + d.left + ' s'; msg.style.color = '#123'; }
        if (d.state == 'STARTING'){ msg.textContent = 'Sensors warming up, safety check soon'; msg.style.color = '#123'; }

        document.getElementById('data').innerHTML =
          'Current: <b>' + d.current.toFixed(0) + ' mA</b> (set ' + d.setCurrent + ')<br>' +
          'Voltage: <b>' + d.voltage.toFixed(1) + ' V</b><br>' +
          'Temperature: <b>' + (d.temp < -100 ? 'no probe' : d.temp.toFixed(1) + ' &deg;C') + '</b><br>' +
          'Gas: <b>' + (d.gasDigital ? (d.gasAlarm ? 'ALARM' : 'ok') : d.gas + (d.gasAlarm ? ' (ALARM)' : ' (ok)')) + '</b><br>' +
          'Flame: <b>' + (d.flame ? 'DETECTED' : 'none') + '</b><br>' +
          'Fan: <b>' + (d.fan ? 'on' : 'off') + '</b> &nbsp; Pump: <b>' + (d.pump ? 'on' : 'off') + '</b>';
        if (firstLoad) {
          document.getElementById('ma').value  = d.setCurrent;
          document.getElementById('min').value = d.setTime;
          firstLoad = false;
        }
      })
      .catch(() => { document.getElementById('state').textContent = 'No connection'; });
  }

  function send(command) {
    fetch('/cmd?c=' + command)
      .then(r => r.text())
      .then(t => { document.getElementById('reply').textContent = t; refresh(); });
  }

  function saveSettings() {
    const ma  = document.getElementById('ma').value;
    const min = document.getElementById('min').value;
    fetch('/set?ma=' + ma + '&min=' + min)
      .then(r => r.text())
      .then(t => { document.getElementById('reply').textContent = t; });
  }

  refresh();
  setInterval(refresh, 1000);
</script>
</body>
</html>
)HTML";

void sendPage() {
  server.send(200, "text/html", WEB_PAGE);
}

void sendStatus() {
  long left = 0;
  if (state == ST_RUNNING) left = (long)runTime_min * 60 - (long)((millis() - runStartTime) / 1000);

  String json = "{";
  json += "\"state\":\"" + String(stateName()) + "\",";
  json += "\"fault\":\"" + faultMessage + "\",";
  json += "\"current\":" + String(current_mA, 1) + ",";
  json += "\"voltage\":" + String(voltage_V, 2) + ",";
  json += "\"temp\":" + String(temperature_C, 1) + ",";
  json += "\"gas\":" + String(gasValue) + ",";
  json += "\"gasAlarm\":" + String(gasAlarm ? "true" : "false") + ",";
  json += "\"gasDigital\":" + String(GAS_USE_DO ? "true" : "false") + ",";
  json += "\"flame\":" + String(flameSeen ? "true" : "false") + ",";
  json += "\"fan\":" + String(fanOn ? "true" : "false") + ",";
  json += "\"pump\":" + String(pumpOn ? "true" : "false") + ",";
  json += "\"setCurrent\":" + String(setCurrent_mA) + ",";
  json += "\"setTime\":" + String(runTime_min) + ",";
  json += "\"left\":" + String(left);
  json += "}";
  server.send(200, "application/json", json);
}

void handleCommand() {
  String c = server.arg("c");
  String reply = "Unknown command";

  if      (c == "start") reply = startProcess();
  else if (c == "stop")  reply = stopProcess();
  else if (c == "ack")   reply = acknowledgeFault();
  else if (c == "estop") { goToFault("EMERGENCY STOP"); reply = "Emergency stop"; }
  else if (c == "check") { String p = checkSafety(false); reply = (p == "") ? "Safety check OK" : p; }
  else if (c == "fan")   { if (state == ST_HOME) { setFan(!fanOn);   reply = "Fan toggled"; }  else reply = "Only at home"; }
  else if (c == "pump")  { if (state == ST_HOME) { setPump(!pumpOn); reply = "Pump toggled"; } else reply = "Only at home"; }

  server.send(200, "text/plain", reply);
}

void handleSettings() {
  int ma  = server.arg("ma").toInt();
  int min = server.arg("min").toInt();

  if (state != ST_HOME) { server.send(200, "text/plain", "Only at home"); return; }
  if (ma < 50 || ma > MAX_CURRENT_MA || min < 1 || min > 240) {
    server.send(200, "text/plain", "Current 50-1500 mA, time 1-240 min");
    return;
  }
  setCurrent_mA = ma;
  runTime_min = min;
  server.send(200, "text/plain", "Saved");
}

// =====================================================================
// 10. WIFI
// =====================================================================

void connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);                     // keeps trying if the WiFi drops
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long startTime = millis();
  String dots = "";
  while (WiFi.status() != WL_CONNECTED && millis() - startTime < 15000) {
    delay(500);
    dots += ".";
    show4("Connecting to WiFi", WIFI_SSID, dots, "");
  }

  if (WiFi.status() == WL_CONNECTED) Serial.println("WiFi OK  " + WiFi.localIP().toString());
  else Serial.println("WiFi not connected (it keeps trying; keypad still works)");
}

// =====================================================================
// 11. setup() runs once, loop() runs forever
// =====================================================================

void setup() {
  Serial.begin(115200);

  // Put every output in a SAFE state first
  digitalWrite(PIN_RELAY_FAN,  RELAY_ACTIVE_LOW);
  digitalWrite(PIN_RELAY_PUMP, RELAY_ACTIVE_LOW);
  pinMode(PIN_RELAY_FAN, OUTPUT);
  pinMode(PIN_RELAY_PUMP, OUTPUT);
  pinMode(PIN_MOTOR_IN1, OUTPUT);
  pinMode(PIN_MOTOR_IN2, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_FLAME, INPUT);
  pinMode(PIN_GAS, INPUT);
  ledcAttach(PIN_MOTOR_EN, 5000, 10);              // PWM 5 kHz, 10-bit (0..1023)
  setPower(0);
  analogReadResolution(12);

  setBuzzer(true);                                 // power-on beep (waiting here is fine at start-up)
  delay(300);
  setBuzzer(false);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS);
  if (!oledOk) Serial.println("OLED not found - check wiring");
  show4("Electrolysis plant", "Starting...", "", "");

  tempSensor.begin();
  tempSensor.setWaitForConversion(false);
  tempSensor.requestTemperatures();

  connectWifi();

  server.on("/",       sendPage);
  server.on("/status", sendStatus);
  server.on("/cmd",    handleCommand);
  server.on("/set",    handleSettings);
  server.begin();

  bootTime = millis();
  changeState(ST_STARTUP);
}

void loop() {
  static unsigned long lastSensorTime = 0;
  static unsigned long lastProcessTime = 0;
  static unsigned long lastDisplayTime = 0;
  unsigned long now = millis();

  server.handleClient();                           // answer web requests

  char key = keypad.getKey();                      // check the keypad
  if (key) {
    beep(1, 40, 0);                                // short click for every key press
    handleKey(key);                                // (the key's action may start a longer sound)
  }
  updateBuzzer();                                  // keeps the buzzer patterns running

  if (now - lastSensorTime >= 50)   { lastSensorTime = now;  readSensors(); }
  if (now - lastProcessTime >= 100) { lastProcessTime = now; updateProcess(); }
  if (now - lastDisplayTime >= 250) { lastDisplayTime = now; updateDisplay(); }
}