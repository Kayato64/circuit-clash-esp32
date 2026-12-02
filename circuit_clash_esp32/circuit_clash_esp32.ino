/*
  Circuit Clash Game for 30-pin ESP32 DevKit V1 (ESP32-WROOM-32)
  OLED + Firebase, solo + 2-board PVP

  ONE SKETCH FOR BOTH BOARDS: change BOARD_ID below to 'A' or 'B'.

  Buttons: RED (GPIO32), GREEN (33), BLUE (26), YELLOW (27)

  Flow on the board
  - Mode select:   RED = SOLO, BLUE = PVP
  - SOLO:          name (typed on the website) or RED = GUEST -> BLUE = START
                   -> countdown -> game -> result (saved to Firebase).
                   Then, if the other board is waiting for a PVP match, a
                   challenge pop-up shows for 10 s: GREEN = accept, RED = decline.
                   Accept -> insert a coin again (new name on the website) -> both ready.
                   Decline -> the waiting board keeps waiting.
  - PVP:           check the other board.
                     free  -> name -> PVP ready -> wait for the other player
                     busy  -> "wait for it?" GREEN yes / RED no
                              yes -> name -> PVP waiting 30 s (flag set, YELLOW = cancel)
                              no  -> back to the menu
  - Both ready -> countdown -> same seed -> PVP game -> result -> Firebase.

  Game rules
  - Rounds 1-7  (score 0-6) each light + tone lasts 0.8 s
  - Rounds 8+   (score 7+)  each light + tone lasts 0.4 s
  - A button the player presses flashes for 0.3 s
  - Score = rounds completed
  - Time  = answering time of the completed rounds (from YOUR TURN to the
            last correct press), uploaded as total seconds and seconds per round.

  PVP rules
  - Both boards play the same sequence (same seed) and stay on the same round:
    after a correct round a board waits for the other one.
  - The first mistake ends the match. The other player wins, unless they also
    made a mistake on the same round (then it is a draw).
  - A board that goes silent for 20 s, or leaves the match for 12 s, forfeits.

  Hardware
  - Four tactile buttons (GPIO32, 33, 26, 27; switch to GND)
  - Four LEDs (GPIO23, 22, 21, 19; each with a series resistor)
  - Passive piezo buzzer (GPIO25)
  - SSD1306 128x64 I2C OLED SDA=GPIO13, SCL=GPIO14, VCC=3.3V, GND=GND

  Install using Arduino IDE Library Manager
  - Adafruit SSD1306
  - Adafruit GFX Library
  (WiFi and HTTPClient come with the ESP32 board package)

  Firebase paths (X = this board, Y = the other board). Use rules_v4.json.
    boards/X                 PUT    {status: idle|solo|pvp_waiting|pvp_playing, ts}  every 5 s
    next_player/X            GET    name typed on the website, then DELETE
    scores                   POST   solo result
    pvp_wait/Y               PUT    {from:X, name, ts}  "X is waiting for the busy board Y"
                                    (read by Y after its solo game = the challenge)
    pvp_ready/X              PUT    {name, ts}          "X is ready for PVP"
                             PATCH  {reply:"yes|no", rname}  written by Y to answer a challenge
    pvp_go                   PUT    {id, seed, a, b}    written by board A once both are ready
    matches/ID/info          PUT    written by board A (write-once)
    matches/ID/progress/X    PUT    {round}             after every correct round
    matches/ID/results/X     PUT    {score, round, failed, time, avg}  once
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <esp_random.h>

// ---------- EDIT THESE ----------
const char BOARD_ID = 'A';                                  // 'A' for the first board, 'B' for the second
const char* WIFI_SSID = "YOUR_WIFI_NAME";                   // 2.4 GHz only
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
// Replace with your own Firebase Realtime Database URL (no slash at the end)
const char* DB_BASE = "https://YOUR-FIREBASE-PROJECT-default-rtdb.firebaseio.com";
// --------------------------------

// Times from the flowchart
const unsigned long PVP_WAIT_SEC     = 30;   // "PVP waiting 30 s"
const unsigned long CHALLENGE_SEC    = 10;   // "Challenge pop-up, Player 1, 10 s"
const unsigned long ACCEPT_COIN_SEC  = 40;   // time Player 1 has to insert the coin again
const unsigned long MENU_TIMEOUT_SEC = 60;   // name / BLUE START screens go back to the menu after this
const uint8_t SOLO_COUNTDOWN_SEC = 3;
const uint8_t START_DELAY_SEC    = 5;        // PVP countdown (also the website PVP start)

const char OTHER_ID = (BOARD_ID == 'A') ? 'B' : 'A';

const uint8_t buttonPins[4] = {32, 33, 26, 27};   // Red, green, blue, yellow
const uint8_t ledPins[4]    = {23, 22, 21, 19};   // Red, green, blue, yellow
const uint8_t SPEAKER_PIN = 25;
enum { BTN_RED = 0, BTN_GREEN = 1, BTN_BLUE = 2, BTN_YELLOW = 3 };

const uint8_t OLED_SDA = 13;
const uint8_t OLED_SCL = 14;
const uint8_t SCREEN_WIDTH = 128;
const uint8_t SCREEN_HEIGHT = 64;
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

const uint8_t BUTTON_COUNT = 4;
const uint8_t MAX_GAME_LENGTH = 99;
const uint16_t gameTones[BUTTON_COUNT] = {196, 262, 330, 784};
const uint16_t PRESS_MS = 300;   // flash time when the player presses a button
const unsigned long OPPONENT_SILENT_MS = 20000;   // other board counts as lost after this
const unsigned long OPPONENT_AWAY_MS   = 12000;   // ... or when it is not in the match for this long
const int64_t BOARD_FRESH_MS = 20000;             // a heartbeat this close to ours counts as online
uint8_t gameSequence[MAX_GAME_LENGTH] = {0};
uint8_t gameLength = 0;

char playerName[7] = "PLAYER";   // up to 5 characters + end marker
char oppName[7] = "";            // PVP opponent (when known)
bool hasHeldName = false;        // a name arrived on the website before the player chose a mode

unsigned long roundStart = 0;    // when YOUR TURN appeared for the current round
unsigned long totalMs = 0;       // answering time of all completed rounds

// Defined up here so the IDE's auto-generated prototypes can see it.
struct BoardInfo {
  bool present;
  char status[16];
  uint64_t ts;
};

// ---------- state shared with the background task ----------
enum BoardStatus : uint8_t { ST_IDLE = 0, ST_SOLO = 1, ST_PVP = 2, ST_WAIT = 3 };
const char* const STATUS_NAMES[4] = {"idle", "solo", "pvp_playing", "pvp_waiting"};
volatile uint8_t gStatus = ST_IDLE;
volatile bool hbNow = false;            // send a heartbeat right away

bool pvpMode = false;                   // the current game is a PVP match
char matchId[24] = "";
uint32_t pvpSeed = 0;
volatile bool pvpActive = false;        // background task polls the other board
volatile bool oppFailed = false;        // other player made a mistake
volatile long oppFailRound = 0;
volatile long oppRound = 0;             // last round the other board completed
volatile bool oppLost = false;          // other board went silent or left the match

void setStatus(uint8_t s) {
  gStatus = s;
  hbNow = true;
}

// ---------- buttons: presses are latched by an interrupt ----------
// The network calls take about a second, so a short press would be missed if
// the code only looked at the pin. The latch remembers it.
volatile bool latched[4] = {false, false, false, false};
volatile unsigned long lastEdge[4] = {0, 0, 0, 0};

#define BTN_ISR(n) void IRAM_ATTR isr##n() { \
  unsigned long t = millis(); \
  if (t - lastEdge[n] > 40) latched[n] = true; \
  lastEdge[n] = t; }
BTN_ISR(0)
BTN_ISR(1)
BTN_ISR(2)
BTN_ISR(3)

void clearPresses() {
  for (uint8_t i = 0; i < 4; i++) latched[i] = false;
}

bool takePress(uint8_t i) {
  if (latched[i]) { latched[i] = false; return true; }
  return false;
}

// Waits up to ms for one of the buttons in mask (bit n = button n).
// Returns the button, or -1 on timeout.
int waitPress(uint8_t mask, unsigned long ms) {
  clearPresses();
  unsigned long t0 = millis();
  while (millis() - t0 < ms) {
    for (uint8_t i = 0; i < 4; i++) {
      if ((mask & (1 << i)) && takePress(i)) return i;
    }
    delay(10);
  }
  return -1;
}

// ---------- tiny JSON helpers (Firebase answers are small and flat) ----------
bool jsonString(const String& b, const char* key, char* out, size_t outLen) {
  String k = String("\"") + key + "\":\"";
  int i = b.indexOf(k);
  if (i < 0) return false;
  i += k.length();
  int j = b.indexOf("\"", i);
  if (j < 0) return false;
  size_t n = 0;
  for (int x = i; x < j && n < outLen - 1; x++) out[n++] = b[x];
  out[n] = 0;
  return true;
}

long jsonNumber(const String& b, const char* key, long def) {
  String k = String("\"") + key + "\":";
  int i = b.indexOf(k);
  if (i < 0) return def;
  return b.substring(i + k.length()).toInt();
}

// Server timestamps do not fit in 32 bits.
uint64_t jsonU64(const String& b, const char* key) {
  String k = String("\"") + key + "\":";
  int i = b.indexOf(k);
  if (i < 0) return 0;
  return strtoull(b.c_str() + i + k.length(), nullptr, 10);
}

// The {...} that belongs to a child key, e.g. "A":{...}. Children are flat.
String jsonObj(const String& b, char key) {
  String k = String("\"") + key + "\":{";
  int i = b.indexOf(k);
  if (i < 0) return String("");
  i += k.length() - 1;
  int j = b.indexOf("}", i);
  if (j < 0) return String("");
  return b.substring(i, j + 1);
}

String dbUrl(const String& path) {
  return String(DB_BASE) + path + ".json";
}

// One request on the main thread. Returns the HTTP code (or -1).
int httpDo(const char* method, const String& path, const String& body, String* out) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  WiFiClientSecure client;
  client.setInsecure();   // fine for a demo
  HTTPClient http;
  http.setTimeout(5000);
  if (!http.begin(client, dbUrl(path))) return -1;
  int code;
  if (strcmp(method, "GET") == 0) {
    code = http.GET();
  } else {
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(method, body);
  }
  if (out) *out = (code > 0) ? http.getString() : String("");
  http.end();
  return code;
}

// Same, for the background task. It keeps its own connection open (reuse).
int bgDo(const char* method, const String& path, const String& body, String* out) {
  static WiFiClientSecure client;
  static bool ready = false;
  if (!ready) { client.setInsecure(); ready = true; }
  HTTPClient http;
  http.setReuse(true);
  http.setTimeout(4000);
  if (!http.begin(client, dbUrl(path))) return -1;
  int code;
  if (strcmp(method, "GET") == 0) {
    code = http.GET();
  } else {
    http.addHeader("Content-Type", "application/json");
    code = http.sendRequest(method, body);
  }
  if (out) *out = (code > 0) ? http.getString() : String("");
  http.end();
  return code;
}

// ---------- background task (core 0): heartbeat + watching the other board ----------
void bgTask(void* arg) {
  unsigned long lastBeat = 0, lastPoll = 0;
  unsigned long lastTsChange = millis(), lastPlaying = millis();
  unsigned long long lastTs = 0;
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      unsigned long now = millis();

      // Tell the website and the other board what this board is doing.
      // The server fills in ts.
      if (hbNow || now - lastBeat >= 5000) {
        hbNow = false;
        lastBeat = now;
        String b = String("{\"status\":\"") + STATUS_NAMES[gStatus] + "\",\"ts\":{\".sv\":\"timestamp\"}}";
        bgDo("PUT", String("/boards/") + BOARD_ID, b, nullptr);
      }

      if (pvpActive && now - lastPoll >= 1000) {
        lastPoll = now;
        String base = String("/matches/") + matchId;
        String body;

        // Did the other player make a mistake?
        if (bgDo("GET", base + "/results/" + OTHER_ID, "", &body) == 200 && !body.startsWith("null")) {
          if (body.indexOf("\"failed\":true") >= 0) {
            oppFailRound = jsonNumber(body, "round", 0);
            oppFailed = true;
          }
        }
        // How far did the other board get?
        if (bgDo("GET", base + "/progress/" + OTHER_ID, "", &body) == 200 && !body.startsWith("null")) {
          oppRound = jsonNumber(body, "round", 0);
        }
        // Is the other board still alive and still in the match?
        if (bgDo("GET", String("/boards/") + OTHER_ID, "", &body) == 200 && !body.startsWith("null")) {
          unsigned long long ts = jsonU64(body, "ts");
          if (ts != lastTs) { lastTs = ts; lastTsChange = millis(); }
          char st[16] = "";
          jsonString(body, "status", st, sizeof(st));
          if (strcmp(st, "pvp_playing") == 0) lastPlaying = millis();
        }
        oppLost = (millis() - lastTsChange > OPPONENT_SILENT_MS) ||
                  (millis() - lastPlaying > OPPONENT_AWAY_MS);
      } else if (!pvpActive) {
        lastTsChange = millis();
        lastPlaying = millis();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ---------- OLED screens ----------

void drawScreen(const char* status, uint8_t score, uint8_t round) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(10, 0);
  display.print("SIMON MEMORY GAME");
  display.drawFastHLine(0, 11, SCREEN_WIDTH, SSD1306_WHITE);

  display.setCursor(5, 17);
  display.print("SCORE");
  display.setCursor(83, 17);
  display.print("ROUND");

  display.setTextSize(3);
  display.setCursor(5, 29);
  display.print(score);

  display.setTextSize(2);
  display.setCursor(85, 35);
  display.print(round);

  display.setTextSize(1);
  display.setCursor(5, 56);
  display.print(status);

  // player name at the bottom right
  int len = strlen(playerName);
  display.setCursor(SCREEN_WIDTH - 5 - len * 6, 56);
  display.print(playerName);
  display.display();
}

// Simple 3-line message screen. Each line can hold 21 characters.
void drawMessage(const char* l1, const char* l2, const char* l3) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(10, 0);
  display.print("SIMON MEMORY GAME");
  display.drawFastHLine(0, 11, SCREEN_WIDTH, SSD1306_WHITE);
  display.setCursor(5, 20);
  display.print(l1);
  display.setCursor(5, 34);
  display.print(l2);
  display.setCursor(5, 48);
  display.print(l3);
  display.display();
}

// Same as drawMessage, with a short text on the right of the first line (a timer)
void drawMessageR(const char* l1, const char* right, const char* l2, const char* l3) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(10, 0);
  display.print("SIMON MEMORY GAME");
  display.drawFastHLine(0, 11, SCREEN_WIDTH, SSD1306_WHITE);
  display.setCursor(5, 20);
  display.print(l1);
  display.setCursor(SCREEN_WIDTH - 5 - strlen(right) * 6, 20);
  display.print(right);
  display.setCursor(5, 34);
  display.print(l2);
  display.setCursor(5, 48);
  display.print(l3);
  display.display();
}

// "WAITING FOR B / 27 SECONDS / YELLOW CANCEL" with a big number
void drawWaitBig(const char* l1, int secs, const char* l3) {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(10, 0);
  display.print("SIMON MEMORY GAME");
  display.drawFastHLine(0, 11, SCREEN_WIDTH, SSD1306_WHITE);
  display.setCursor(5, 19);
  display.print(l1);
  display.setTextSize(3);
  display.setCursor(5, 30);
  display.print(secs);
  display.setTextSize(1);
  display.setCursor(secs >= 10 ? 48 : 30, 40);
  display.print("SECONDS");
  display.setCursor(5, 54);
  display.print(l3);
  display.display();
}

// ---------- WiFi ----------

void connectWifi() {
  WiFi.persistent(false);
  WiFi.disconnect(true, true);
  delay(500);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(500);
    Serial.print("WiFi status ");
    Serial.println(WiFi.status());
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("WiFi connected, IP ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("WiFi failed");
  }
}

bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  connectWifi();
  return WiFi.status() == WL_CONNECTED;
}

// ---------- Sound and light ----------

void playNote(uint16_t frequency, uint16_t durationMs) {
  tone(SPEAKER_PIN, frequency);
  delay(durationMs);
  noTone(SPEAKER_PIN);
}

// rounds 1-7 (score 0-6) = 0.8 s, round 8 and later (score 7+) = 0.4 s
uint16_t lightMs() {
  return (gameLength <= 7) ? 800 : 400;
}

void lightLedAndPlayTone(uint8_t index, uint16_t ms) {
  digitalWrite(ledPins[index], HIGH);
  tone(SPEAKER_PIN, gameTones[index]);
  delay(ms);
  noTone(SPEAKER_PIN);
  digitalWrite(ledPins[index], LOW);
}

void playSequence() {
  uint16_t ms = lightMs();
  for (uint8_t i = 0; i < gameLength; i++) {
    lightLedAndPlayTone(gameSequence[i], ms);
    delay(160);
  }
}

void playLevelUpSound() {
  const uint16_t notes[] = {330, 392, 659, 523, 587, 784};
  for (uint16_t note : notes) {
    playNote(note, 120);
    delay(20);
  }
}

void playGameOverSound() {
  playNote(622, 240);
  playNote(587, 240);
  playNote(554, 240);
  playNote(523, 420);
}

// ---------- Names from the website ----------

// Reads next_player/X once.
//   0 = nothing there
//   1 = a plain name (a coin was inserted on the website)
//   2 = a PVP start made by the website (match id and seed are inside)
// The name is stored in playerName and the slot is deleted.
int pollName() {
  String slot = String("/next_player/") + BOARD_ID;
  String body;
  int code = httpDo("GET", slot, "", &body);
  if (code != 200 || body.indexOf("\"name\"") < 0) return 0;

  char raw[24] = "";
  jsonString(body, "name", raw, sizeof(raw));
  char clean[7];
  int n = 0;
  for (int i = 0; raw[i] != 0 && n < 5; i++) {
    char c = toupper(raw[i]);
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ') clean[n++] = c;
  }
  clean[n] = 0;

  httpDo("DELETE", slot, "", nullptr);   // free the slot for the next player
  if (n == 0) return 0;
  strcpy(playerName, clean);

  if (body.indexOf("\"mode\":\"pvp\"") >= 0) {
    jsonString(body, "match", matchId, sizeof(matchId));
    pvpSeed = (uint32_t)jsonNumber(body, "seed", 1);
    oppName[0] = 0;
    Serial.print("Website PVP start for ");
    Serial.println(playerName);
    return 2;
  }
  Serial.print("Name from the website: ");
  Serial.println(playerName);
  return 1;
}

// Waits for a name from the website (checks every 1.5 s). RED = GUEST when
// allowGuest. YELLOW = back. Returns 1 = got a name, 2 = website PVP start,
// 0 = back or timeout. A name that arrived earlier (hasHeldName) is used at once.
int acquireName(const char* l1, const char* l2, const char* l3, bool allowGuest, unsigned long timeoutMs) {
  if (hasHeldName) {
    hasHeldName = false;
    return 1;
  }
  drawMessage(l1, l2, l3);
  clearPresses();
  unsigned long t0 = millis();
  unsigned long nextPoll = 0;
  while (millis() - t0 < timeoutMs) {
    if (takePress(BTN_YELLOW)) return 0;
    if (allowGuest && takePress(BTN_RED)) {
      strcpy(playerName, "GUEST");
      Serial.println("Player GUEST");
      return 1;
    }
    if (millis() >= nextPoll) {
      if (!ensureWifi()) { drawMessage("NO WIFI", "check the router", ""); delay(1500); drawMessage(l1, l2, l3); }
      int r = pollName();
      if (r) return r;
      nextPoll = millis() + 1500;
    }
    delay(10);
  }
  return 0;
}

// ---------- Board status helpers ----------

BoardInfo parseBoard(const String& body, char id) {
  BoardInfo b;
  b.present = false;
  b.status[0] = 0;
  b.ts = 0;
  String o = jsonObj(body, id);
  if (o.length() == 0) return b;
  b.present = true;
  jsonString(o, "status", b.status, sizeof(b.status));
  b.ts = jsonU64(o, "ts");
  return b;
}

// The other board counts as online when its heartbeat is close to ours.
bool isFresh(const BoardInfo& me, const BoardInfo& o) {
  if (!o.present) return false;
  if (!me.present || me.ts == 0) return true;   // no clock to compare, trust it
  int64_t d = (int64_t)me.ts - (int64_t)o.ts;
  return d <= BOARD_FRESH_MS && d >= -BOARD_FRESH_MS;
}

// 0 = offline, 1 = free (idle or already waiting for PVP), 2 = busy
int checkOtherBoard() {
  String body;
  if (httpDo("GET", "/boards", "", &body) != 200) return 0;
  BoardInfo me = parseBoard(body, BOARD_ID);
  BoardInfo o = parseBoard(body, OTHER_ID);
  if (!isFresh(me, o)) return 0;
  if (strcmp(o.status, "idle") == 0 || strcmp(o.status, "pvp_waiting") == 0) return 1;
  return 2;
}

// ---------- Countdowns ----------

// Shows STARTING IN 5..4..3..2..1 on the OLED with a beep each second
void countdownScreen(int secs, bool pvp) {
  for (int s = secs; s >= 1; s--) {
    char l2[22], l3[22];
    snprintf(l3, sizeof(l3), "STARTING IN %d", s);
    if (pvp) {
      if (oppName[0]) snprintf(l2, sizeof(l2), "%s VS %s", playerName, oppName);
      else snprintf(l2, sizeof(l2), "%s", playerName);
      drawMessage("PVP READY", l2, l3);
    } else {
      drawMessage("GET READY,", playerName, l3);
    }
    tone(SPEAKER_PIN, 659);
    delay(100);
    noTone(SPEAKER_PIN);
    delay(900);
  }
}

// ---------- Buttons (during the game) ----------

bool anyButtonPressed() {
  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    if (digitalRead(buttonPins[i]) == LOW) return true;
  }
  return false;
}

// Returns the pressed button, or -1 if (PVP) the other player made a mistake
// and the match is over.
int readButton(bool pvp) {
  while (true) {
    if (pvp && oppFailed) return -1;
    for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
      if (digitalRead(buttonPins[i]) == LOW) {
        delay(25);   // switch debounce
        if (digitalRead(buttonPins[i]) == LOW) return i;
      }
    }
    delay(1);
  }
}

// Checks the player's answer for the current round.
// 1 = correct, 0 = mistake, 2 = stopped because the other player already failed.
// When the LAST button of a correct round is pressed, the time since
// roundStart is added to totalMs.
int checkAnswer(bool pvp) {
  while (anyButtonPressed()) delay(5);

  for (uint8_t i = 0; i < gameLength; i++) {
    int pressed = readButton(pvp);
    if (pressed < 0) return 2;
    unsigned long pressedAt = millis();
    lightLedAndPlayTone(pressed, PRESS_MS);

    while (anyButtonPressed()) delay(5);   // count one press only
    delay(35);

    if (pressed != gameSequence[i]) return 0;
    if (i == gameLength - 1) totalMs += pressedAt - roundStart;
  }
  return 1;
}

// ---------- Solo ----------

// Upload the finished solo game to scores.json
void submitScore(int score) {
  float totalSec = totalMs / 1000.0;
  float avgSec = score > 0 ? totalSec / score : 0;

  Serial.print("Total time ");
  Serial.print(totalSec, 1);
  Serial.print(" s, per round ");
  Serial.print(avgSec, 1);
  Serial.println(" s");

  if (!ensureWifi()) {
    Serial.println("No WiFi, score not uploaded");
    return;
  }

  char body[140];
  snprintf(body, sizeof(body),
           "{\"score\":%d,\"player\":\"%s\",\"time\":%.1f,\"avg\":%.1f,\"ts\":{\".sv\":\"timestamp\"}}",
           score, playerName, totalSec, avgSec);
  Serial.print("Sending ");
  Serial.println(body);

  String reply;
  int code = httpDo("POST", "/scores", String(body), &reply);
  Serial.print("Firebase response ");   // 200 = success
  Serial.println(code);
  if (code != 200) Serial.println(reply);
}

void soloGameOver() {
  uint8_t score = gameLength - 1;
  Serial.print("Game over! Final score ");
  Serial.println(score);
  drawScreen("GAME OVER", score, gameLength);
  playGameOverSound();
  delay(1200);

  drawScreen("SAVING...", score, gameLength);
  submitScore(score);
  gameLength = 0;
}

// One round of the solo game. Returns true = go on, false = the game is over
// (the score has been uploaded).
bool soloRound() {
  if (gameLength >= MAX_GAME_LENGTH) {
    Serial.println("Congratulations! You completed all 99 rounds!");
    drawScreen("YOU WIN!", 99, 99);
    playLevelUpSound();
    delay(1500);
    drawScreen("SAVING...", 99, 99);
    submitScore(99);
    gameLength = 0;
    return false;
  }

  gameSequence[gameLength] = random(0, BUTTON_COUNT);
  gameLength++;

  Serial.print("Round ");
  Serial.println(gameLength);

  drawScreen("WATCH", gameLength - 1, gameLength);
  delay(550);
  playSequence();
  delay(220);

  drawScreen("YOUR TURN", gameLength - 1, gameLength);
  roundStart = millis();   // the answering clock starts here
  if (checkAnswer(false) == 1) {
    drawScreen("CORRECT!", gameLength, gameLength);
    Serial.print("Correct! Score ");
    Serial.println(gameLength);
    delay(200);
    playLevelUpSound();
    delay(400);
    return true;
  }
  soloGameOver();
  return false;
}

// ---------- PVP: playing the match ----------

// Writes this board's result once. score = rounds completed, round = the round
// we were on, failed = this player made a mistake.
void pvpWriteResult(uint8_t doneRounds, uint8_t round, bool failed) {
  float totalSec = totalMs / 1000.0;
  float avgSec = doneRounds > 0 ? totalSec / doneRounds : 0;
  char body[120];
  snprintf(body, sizeof(body),
           "{\"score\":%d,\"round\":%d,\"failed\":%s,\"time\":%.1f,\"avg\":%.1f}",
           doneRounds, round, failed ? "true" : "false", totalSec, avgSec);
  String path = String("/matches/") + matchId + "/results/" + BOARD_ID;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (!ensureWifi()) break;
    int code = httpDo("PUT", path, String(body), nullptr);
    Serial.print("Result upload ");
    Serial.println(code);
    if (code == 200) break;
    delay(300);
  }
}

void pvpEnd() {
  pvpActive = false;
  pvpMode = false;
  gameLength = 0;
  setStatus(ST_IDLE);
  delay(300);
}

// The match ended for this board.
// mistake = this player made a mistake. Otherwise this player had none and wins.
void pvpFinish(uint8_t doneRounds, uint8_t round, bool mistake, const char* note) {
  pvpWriteResult(doneRounds, round, mistake);
  Serial.print("PVP finished: ");
  Serial.println(note);

  if (!mistake) {
    drawScreen("YOU WIN!", doneRounds, round);
    playLevelUpSound();
    delay(3000);
  } else {
    drawScreen("MISTAKE", doneRounds, round);
    playGameOverSound();
    // Give the other board a moment to report, then say draw or lose.
    // Both wrong on the same round = draw.
    unsigned long t0 = millis();
    while (millis() - t0 < 3000 && !oppFailed) delay(100);
    bool draw = oppFailed && oppFailRound == round;
    drawScreen(draw ? "DRAW" : "YOU LOSE", doneRounds, round);
    delay(3000);
  }
  pvpEnd();
}

void playPvp() {
  // The same seed gives the same sequence on both boards.
  uint32_t s = pvpSeed;
  for (uint8_t i = 0; i < MAX_GAME_LENGTH; i++) {
    s = s * 1664525UL + 1013904223UL;
    gameSequence[i] = (s >> 16) & 3;
  }
  gameLength = 0;
  totalMs = 0;
  oppFailed = false;
  oppFailRound = 0;
  oppRound = 0;
  oppLost = false;
  setStatus(ST_PVP);
  pvpActive = true;   // start watching the other board

  for (uint8_t round = 1; round <= MAX_GAME_LENGTH; round++) {
    gameLength = round;
    Serial.print("PVP round ");
    Serial.println(round);

    drawScreen("WATCH", round - 1, round);
    delay(550);
    playSequence();
    delay(220);

    drawScreen("YOUR TURN", round - 1, round);
    roundStart = millis();
    int result = checkAnswer(true);

    if (result == 2) { pvpFinish(round - 1, round, false, "other player made a mistake"); return; }
    if (result == 0) { pvpFinish(round - 1, round, true, "mistake"); return; }

    // Correct: tell the other board, then wait for it to finish this round too.
    String progress = String("{\"round\":") + round + "}";
    httpDo("PUT", String("/matches/") + matchId + "/progress/" + BOARD_ID, progress, nullptr);
    drawScreen("WAITING...", round, round);

    while (true) {
      if (oppFailed) { pvpFinish(round, round, false, "other player made a mistake"); return; }
      if (oppRound >= round) break;
      if (oppLost) { pvpFinish(round, round, false, "other board lost"); return; }
      delay(100);
    }
    playLevelUpSound();
    delay(200);
  }

  // All 99 rounds done by both players
  pvpFinish(MAX_GAME_LENGTH, MAX_GAME_LENGTH, false, "all rounds completed");
}

// ---------- PVP: getting both boards ready ----------
//
// Both boards write pvp_ready/X. Board A is the host: when it sees both boards
// ready and online it creates the match (matches/ID/info) and pvp_go. Board B
// reads pvp_go. Stale pvp_go is removed by both boards when they enter the
// lobby, before they write their own ready flag, so an old one is never used.

// Board A: both boards are ready, create the match.
bool hostCreateMatch(const String& theirs) {
  String bb;
  if (httpDo("GET", "/boards", "", &bb) != 200) return false;
  BoardInfo me = parseBoard(bb, BOARD_ID);
  BoardInfo o = parseBoard(bb, OTHER_ID);
  // The other board must be online and in the PVP lobby (a leftover flag from
  // a board that lost power is ignored).
  if (!isFresh(me, o) || strcmp(o.status, "pvp_waiting") != 0) return false;

  char bName[7] = "";
  jsonString(theirs, "name", bName, sizeof(bName));

  uint32_t seed = (esp_random() & 0x7FFFFFFF) | 1;
  char id[16];
  snprintf(id, sizeof(id), "m%08lx", (unsigned long)esp_random());

  String info = String("{\"p1\":{\"board\":\"A\",\"name\":\"") + playerName +
                "\"},\"p2\":{\"board\":\"B\",\"name\":\"" + bName +
                "\"},\"seed\":" + String((unsigned long)seed) + ",\"ts\":{\".sv\":\"timestamp\"}}";
  if (httpDo("PUT", String("/matches/") + id + "/info", info, nullptr) != 200) return false;

  String go = String("{\"id\":\"") + id + "\",\"seed\":" + String((unsigned long)seed) +
              ",\"a\":\"" + playerName + "\",\"b\":\"" + bName + "\"}";
  if (httpDo("PUT", "/pvp_go", go, nullptr) != 200) return false;

  strcpy(matchId, id);
  pvpSeed = seed;
  strncpy(oppName, bName, sizeof(oppName) - 1);
  oppName[sizeof(oppName) - 1] = 0;
  return true;
}

// Board B: has A created the match?
bool readGo() {
  String body;
  if (httpDo("GET", "/pvp_go", "", &body) != 200 || body.startsWith("null")) return false;
  char id[24];
  if (!jsonString(body, "id", id, sizeof(id))) return false;
  strcpy(matchId, id);
  pvpSeed = (uint32_t)jsonNumber(body, "seed", 1);
  jsonString(body, "a", oppName, sizeof(oppName));
  return true;
}

void patchReady(char board, const String& body) {
  httpDo("PATCH", String("/pvp_ready/") + board, body, nullptr);
}

// The PVP lobby: "PVP ready" (other board free) or "PVP waiting 30 s" (other
// board busy, flag set so it can challenge us after its solo game).
// Returns true when the match is set up (matchId, pvpSeed, oppName are filled in).
bool pvpLobby(bool waitingForBusy) {
  clearPresses();
  oppName[0] = 0;
  httpDo("DELETE", "/pvp_go", "", nullptr);   // never use an old match

  String ready = String("{\"name\":\"") + playerName + "\",\"ts\":{\".sv\":\"timestamp\"}}";
  httpDo("PUT", String("/pvp_ready/") + BOARD_ID, ready, nullptr);
  if (waitingForBusy) {
    // The flag: "I am waiting for the busy board" (the busy board reads it
    // after its solo game and shows the challenge).
    String w = String("{\"from\":\"") + BOARD_ID + "\",\"name\":\"" + playerName +
               "\",\"ts\":{\".sv\":\"timestamp\"}}";
    httpDo("PUT", String("/pvp_wait/") + OTHER_ID, w, nullptr);
  }
  setStatus(ST_WAIT);

  unsigned long deadline = millis() + PVP_WAIT_SEC * 1000UL;
  bool accepted = false;
  char accName[7] = "";
  bool matched = false;
  int lastShown = -1;
  bool redraw = true;
  unsigned long nextPoll = 0;
  char otherTxt[22];

  while (millis() < deadline) {
    if (takePress(BTN_YELLOW)) break;   // cancel -> menu

    int left = (int)((deadline - millis() + 999) / 1000);
    if (left != lastShown || redraw) {
      lastShown = left;
      redraw = false;
      if (accepted) {
        char l1[22];
        if (accName[0]) snprintf(l1, sizeof(l1), "%s ACCEPTED!", accName);
        else snprintf(l1, sizeof(l1), "CHALLENGE ACCEPTED");
        drawMessage(l1, "INSERTING COIN...", "YELLOW CANCEL");
      } else if (waitingForBusy) {
        snprintf(otherTxt, sizeof(otherTxt), "WAITING FOR %c", OTHER_ID);
        drawWaitBig(otherTxt, left, "YELLOW CANCEL");
      } else {
        char t[8];
        snprintf(t, sizeof(t), "%ds", left);
        snprintf(otherTxt, sizeof(otherTxt), "WAITING FOR %c", OTHER_ID);
        drawMessageR("PVP READY", t, otherTxt, "YELLOW CANCEL");
      }
    }

    if (millis() >= nextPoll) {
      String body;
      if (httpDo("GET", "/pvp_ready", "", &body) == 200 && !body.startsWith("null")) {
        String mine = jsonObj(body, BOARD_ID);
        String theirs = jsonObj(body, OTHER_ID);

        // The challenged board answered?
        char reply[6] = "";
        if (waitingForBusy && mine.length() && jsonString(mine, "reply", reply, sizeof(reply))) {
          char rn[7] = "";
          jsonString(mine, "rname", rn, sizeof(rn));
          patchReady(BOARD_ID, "{\"reply\":null}");   // clear it
          if (strcmp(reply, "no") == 0) {
            // Decline: keep waiting, the 30 s clock keeps running
            char l1[22];
            if (rn[0]) snprintf(l1, sizeof(l1), "%s DECLINED", rn);
            else snprintf(l1, sizeof(l1), "CHALLENGE DECLINED");
            drawMessage(l1, "STILL WAITING...", "");
            delay(2000);
            if (accepted) {
              // They accepted but never put the coin in: back to a short wait
              accepted = false;
              if (deadline > millis() + 15000) deadline = millis() + 15000;
            }
            redraw = true;
            clearPresses();
          } else if (strcmp(reply, "yes") == 0) {
            strcpy(accName, rn);
            accepted = true;
            unsigned long more = millis() + (ACCEPT_COIN_SEC + 15) * 1000UL;
            if (more > deadline) deadline = more;   // give Player 1 time to insert the coin
            redraw = true;
          }
        }

        if (BOARD_ID == 'A') {
          if (theirs.length() && mine.length() && hostCreateMatch(theirs)) { matched = true; break; }
        }
      }
      // Board B looks for the match every time
      if (BOARD_ID == 'B' && readGo()) { matched = true; break; }
      nextPoll = millis() + 1500;
    }
    delay(10);
  }

  // Clean up our flags
  httpDo("DELETE", String("/pvp_ready/") + BOARD_ID, "", nullptr);
  if (waitingForBusy) httpDo("DELETE", String("/pvp_wait/") + OTHER_ID, "", nullptr);
  if (!matched) setStatus(ST_IDLE);
  return matched;
}

// A match was set up: count down and play.
void runMatch(bool hostDelay) {
  pvpMode = true;
  setStatus(ST_PVP);
  // Board A created the match; give board B a moment to find it so both
  // countdowns start about together.
  if (hostDelay && BOARD_ID == 'A') {
    drawMessage("PVP READY", oppName, "STARTING...");
    delay(1500);
  }
  countdownScreen(START_DELAY_SEC, true);
  playPvp();
}

// The website made the match (name with mode "pvp"): wait until the other
// board has read its name too, then play.
void webPvpFlow() {
  pvpMode = true;
  setStatus(ST_PVP);
  drawMessage("PVP MATCH", playerName, "WAITING OPPONENT");
  String otherSlot = String("/next_player/") + OTHER_ID;
  bool ok = false;
  unsigned long t0 = millis();
  while (millis() - t0 < 30000) {
    String body;
    int code = httpDo("GET", otherSlot, "", &body);
    if (code == 200 && body.startsWith("null")) { ok = true; break; }
    delay(300);
  }
  if (!ok) {
    drawMessage("MATCH CANCELLED", "Other board did", "not answer");
    delay(3000);
    pvpMode = false;
    setStatus(ST_IDLE);
    return;
  }
  countdownScreen(START_DELAY_SEC, true);
  playPvp();
}

// ---------- The challenge after a solo game ----------

// Is the other board waiting for us? (Flag pvp_wait/X from the waiting board,
// and the waiting board must be online and in the PVP lobby.)
bool findWaiting(char* waiterName, size_t nameLen) {
  String flag;
  if (httpDo("GET", String("/pvp_wait/") + BOARD_ID, "", &flag) != 200 || flag.startsWith("null")) return false;
  char from[3] = "";
  jsonString(flag, "from", from, sizeof(from));
  if (from[0] != OTHER_ID) return false;

  String bb;
  if (httpDo("GET", "/boards", "", &bb) != 200) return false;
  BoardInfo me = parseBoard(bb, BOARD_ID);
  BoardInfo o = parseBoard(bb, OTHER_ID);
  if (!isFresh(me, o) || strcmp(o.status, "pvp_waiting") != 0) return false;

  waiterName[0] = 0;
  jsonString(flag, "name", waiterName, nameLen);
  if (waiterName[0] == 0) strncpy(waiterName, "PLAYER", nameLen - 1);
  return true;
}

void replyChallenge(bool yes) {
  String body = String("{\"reply\":\"") + (yes ? "yes" : "no") + "\",\"rname\":\"" + playerName + "\"}";
  patchReady(OTHER_ID, body);
}

// After a finished solo game. Returns true when a PVP match is set up.
bool challengeFlow() {
  char wName[7] = "";
  if (!findWaiting(wName, sizeof(wName))) return false;   // "Anyone waiting?" no

  // Challenge pop-up, Player 1, 10 s
  Serial.print("Challenge from ");
  Serial.println(wName);
  char l2[22];
  snprintf(l2, sizeof(l2), "%s WANTS PVP", wName);
  clearPresses();
  playNote(880, 120);
  unsigned long t0 = millis();
  int shown = -1;
  int answer = 0;   // 1 = accept
  while (millis() - t0 < CHALLENGE_SEC * 1000UL) {
    int left = (int)(CHALLENGE_SEC - (millis() - t0) / 1000);
    if (left != shown) {
      shown = left;
      char t[8];
      snprintf(t, sizeof(t), "%ds", left);
      drawMessageR("CHALLENGE!", t, l2, "GREEN YES RED NO");
    }
    if (takePress(BTN_GREEN)) { answer = 1; break; }
    if (takePress(BTN_RED)) { answer = 0; break; }
    delay(20);
  }

  if (!answer) {   // decline, or no answer in 10 s
    replyChallenge(false);
    drawMessage("CHALLENGE", "DECLINED", "");
    delay(1200);
    return false;
  }

  replyChallenge(true);
  // Insert coin, Player 1 again: a new name on the website
  int r = acquireName("CHALLENGE ACCEPTED", "INSERT COIN AGAIN", "YELLOW CANCEL", false,
                      ACCEPT_COIN_SEC * 1000UL);
  if (r == 2) { webPvpFlow(); return false; }
  if (r != 1) {
    replyChallenge(false);   // no coin: tell the waiting board
    return false;
  }
  setStatus(ST_WAIT);
  return pvpLobby(false);
}

// ---------- The two ways from the menu ----------

void soloFlow() {
  setStatus(ST_SOLO);   // the other board sees us as busy from now on
  pvpMode = false;
  int r = acquireName("SOLO   YELLOW BACK", "Name on the website", "or RED = GUEST",
                      true, MENU_TIMEOUT_SEC * 1000UL);
  if (r == 2) { webPvpFlow(); return; }
  if (r != 1) { setStatus(ST_IDLE); return; }

  // Blue start
  char l1[22];
  snprintf(l1, sizeof(l1), "%s READY?", playerName);
  drawMessage(l1, "BLUE   START", "YELLOW BACK");
  int k = waitPress((1 << BTN_BLUE) | (1 << BTN_YELLOW), MENU_TIMEOUT_SEC * 1000UL);
  if (k != BTN_BLUE) {
    hasHeldName = (strcmp(playerName, "GUEST") != 0);   // keep the typed name for next time
    setStatus(ST_IDLE);
    return;
  }

  countdownScreen(SOLO_COUNTDOWN_SEC, false);
  gameLength = 0;
  totalMs = 0;
  while (soloRound()) {}

  // Result is saved. Anyone waiting?
  if (challengeFlow()) {
    runMatch(true);
  } else if (!pvpMode) {
    setStatus(ST_IDLE);
  }
}

void pvpFlow() {
  drawMessage("PVP", "CHECKING BOARD...", "");
  int st = checkOtherBoard();
  char l1[22];

  if (st == 0) {   // offline
    snprintf(l1, sizeof(l1), "BOARD %c OFFLINE", OTHER_ID);
    drawMessage(l1, "Check its power", "and WiFi");
    delay(2500);
    return;
  }

  bool waitingForBusy = (st == 2);
  if (waitingForBusy) {
    snprintf(l1, sizeof(l1), "BOARD %c IS BUSY", OTHER_ID);
    drawMessage(l1, "WAIT FOR IT?", "GREEN YES RED NO");
    int k = waitPress((1 << BTN_GREEN) | (1 << BTN_RED), 15000);
    if (k != BTN_GREEN) return;   // No -> menu
  }

  // Name (typed on the website) or guest
  int r = acquireName("PVP    YELLOW BACK", "Name on the website", "or RED = GUEST",
                      true, MENU_TIMEOUT_SEC * 1000UL);
  if (r == 2) { webPvpFlow(); return; }
  if (r != 1) { return; }

  if (pvpLobby(waitingForBusy)) {
    runMatch(true);
  } else {
    drawMessage("PVP", "NO MATCH STARTED", "Back to the menu");
    delay(2000);
  }
}

// ---------- Menu ----------

// Returns 1 = SOLO, 2 = PVP, 3 = the website started a PVP match
int menuScreen() {
  setStatus(ST_IDLE);
  pvpMode = false;
  char l1[22];
  if (hasHeldName) snprintf(l1, sizeof(l1), "WHO PLAYS, %s?", playerName);
  else snprintf(l1, sizeof(l1), "WHO PLAYS?");
  drawMessage(l1, "RED   SOLO", "BLUE  PVP");
  clearPresses();

  unsigned long nextPoll = 0;
  while (true) {
    if (takePress(BTN_RED)) return 1;
    if (takePress(BTN_BLUE)) return 2;

    // A coin was inserted on the website while we sit in the menu
    if (millis() >= nextPoll) {
      nextPoll = millis() + 2000;
      if (!ensureWifi()) { drawMessage("NO WIFI", "check the router", ""); delay(1500); return 0; }
      int r = pollName();
      if (r == 2) return 3;
      if (r == 1) {
        hasHeldName = true;
        snprintf(l1, sizeof(l1), "WHO PLAYS, %s?", playerName);
        drawMessage(l1, "RED   SOLO", "BLUE  PVP");
      }
    }
    delay(10);
  }
}

// ---------- Arduino ----------

void setup() {
  Serial.begin(115200);

  for (uint8_t i = 0; i < BUTTON_COUNT; i++) {
    pinMode(ledPins[i], OUTPUT);
    digitalWrite(ledPins[i], LOW);
    pinMode(buttonPins[i], INPUT_PULLUP);
  }
  pinMode(SPEAKER_PIN, OUTPUT);
  attachInterrupt(digitalPinToInterrupt(buttonPins[0]), isr0, FALLING);
  attachInterrupt(digitalPinToInterrupt(buttonPins[1]), isr1, FALLING);
  attachInterrupt(digitalPinToInterrupt(buttonPins[2]), isr2, FALLING);
  attachInterrupt(digitalPinToInterrupt(buttonPins[3]), isr3, FALLING);

  Wire.begin(OLED_SDA, OLED_SCL);

  // Find the common 0x3C / 0x3D I2C OLED addresses.
  uint8_t oledAddress = 0;
  const uint8_t candidates[] = {0x3C, 0x3D};
  for (uint8_t address : candidates) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) {
      oledAddress = address;
      break;
    }
  }

  if (oledAddress == 0) {
    Serial.println("OLED not detected! Check SDA=13, SCL=14, power, and GND.");
    while (true) delay(1000);
  }

  // Wire is already initialized with custom pins. Don't call Wire.begin() again.
  if (!display.begin(SSD1306_SWITCHCAPVCC, oledAddress, true, false)) {
    Serial.println("OLED initialization failed.");
    while (true) delay(1000);
  }

  randomSeed(esp_random());
  drawMessage("CONNECTING WIFI...", WIFI_SSID, "");
  connectWifi();

  // Heartbeat and PVP watching run on core 0 so they never slow the game down.
  xTaskCreatePinnedToCore(bgTask, "bg", 10240, NULL, 1, NULL, 0);

  // Remove flags left over from before a restart (they can only be ours)
  httpDo("DELETE", String("/pvp_ready/") + BOARD_ID, "", nullptr);
  httpDo("DELETE", String("/pvp_wait/") + OTHER_ID, "", nullptr);

  Serial.print("ESP32 Simon Game started, board ");
  Serial.println(BOARD_ID);
}

void loop() {
  int m = menuScreen();
  if (m == 1) soloFlow();
  else if (m == 2) pvpFlow();
  else if (m == 3) webPvpFlow();
}
