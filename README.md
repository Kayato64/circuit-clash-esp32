# Circuit Clash ESP32

Circuit Clash Simon-style memory game firmware for 30-pin **ESP32 DevKit V1 (ESP32-WROOM-32)** with an SSD1306 OLED display and Firebase Realtime Database backend, supporting both **Solo** and **2-board PVP** modes.

> **Note:** No personal Firebase database URL or Wi-Fi credentials are included in this repository. You must create your own Firebase Realtime Database and enter your own `DB_BASE`, `WIFI_SSID`, and `WIFI_PASS` before flashing.

---

## Sketch Location

Open [`circuit_clash_esp32/circuit_clash_esp32.ino`](circuit_clash_esp32/circuit_clash_esp32.ino) in the Arduino IDE.  
This single sketch is used for **both** boards — set `BOARD_ID` to `'A'` for the first board and `'B'` for the second board.

---

## Hardware Pinout

| Component | Color / Signal | GPIO | Notes |
| --- | --- | --- | --- |
| Button | Red | `32` | Tactile switch to `GND` (`INPUT_PULLUP`) |
| Button | Green | `33` | Tactile switch to `GND` (`INPUT_PULLUP`) |
| Button | Blue | `26` | Tactile switch to `GND` (`INPUT_PULLUP`) |
| Button | Yellow | `27` | Tactile switch to `GND` (`INPUT_PULLUP`) |
| LED | Red | `23` | Series resistor required |
| LED | Green | `22` | Series resistor required |
| LED | Blue | `21` | Series resistor required |
| LED | Yellow | `19` | Series resistor required |
| Passive Buzzer | Signal | `25` | Piezo buzzer |
| SSD1306 OLED (128x64 I2C) | `SDA` / `SCL` | `13` / `14` | `VCC = 3.3V`, `GND = GND` (`0x3C` or `0x3D`) |

---

## Arduino IDE Setup

1. Install the **ESP32** board package in Arduino IDE (includes `WiFi` and `HTTPClient`).
2. Open **Library Manager** and install:
   - `Adafruit SSD1306`
   - `Adafruit GFX Library`
3. Open `circuit_clash_esp32/circuit_clash_esp32.ino`.
4. Edit the configuration block at the top of the sketch:
   - `BOARD_ID`: `'A'` on Board 1, `'B'` on Board 2
   - `WIFI_SSID`: your 2.4 GHz Wi-Fi name
   - `WIFI_PASS`: your Wi-Fi password
   - `DB_BASE`: your own Firebase Realtime Database URL (no trailing `/`)
5. Select your ESP32 board (e.g., **DOIT ESP32 DEVKIT V1**) and upload.

---

## Setting Up Your Own Firebase Backend

1. Go to the [Firebase Console](https://console.firebase.google.com/) and create a new project.
2. Open **Build → Realtime Database** and click **Create Database**.
3. Copy your database URL (e.g., `https://your-project-id-default-rtdb.firebaseio.com`) and paste it into `DB_BASE` in `circuit_clash_esp32.ino` (no trailing slash).
4. Open the **Rules** tab in Realtime Database and paste the contents of [`rules_v4.json`](rules_v4.json), then click **Publish**.
   - [`rules_v4.json`](rules_v4.json) locks down the database root (`".read": false, ".write": false`), restricts boards to `'A'` and `'B'`, validates field types/ranges, and enforces write-once rules on `scores/$scoreId`, `matches/$matchId/info`, and `matches/$matchId/results/$boardId`.
   - *(Note: Because the ESP32 sketch uses unauthenticated REST requests, the game paths themselves allow board/web access without an auth token. If you want stricter access control, add Firebase Auth or a database secret query parameter `?auth=...` to both the sketch and your website.)*

---

## Building the Companion Website — What You Will Need

If you are building your own web dashboard/controller to pair with the two ESP32 boards, here is everything your website needs:

### 1. Tech & Credentials Needed
- **Firebase Web SDK** (v9+ modular or compat) or standard HTTPS `fetch()` calls to your Realtime Database URL.
- Your **Firebase Web App Config** (`apiKey`, `authDomain`, `databaseURL`, `projectId`, `appId`) from **Project Settings → Your apps → Web app**.
- *(Optional)* Static hosting such as Firebase Hosting, Vercel, Netlify, or GitHub Pages.

### 2. Firebase Paths & Data Formats Your Website Must Support

| Feature | Firebase Path | Direction | JSON Format & Behavior |
| --- | --- | --- | --- |
| **Board Status Monitor** | `boards/A`, `boards/B` | Website **reads** | `{ "status": "idle" \| "solo" \| "pvp_waiting" \| "pvp_playing", "ts": <ms> }`. Boards heartbeat every `5 s`; treat a board as offline if `ts` stops updating for `> 20 s`. |
| **Insert Coin / Send Player Name** | `next_player/A`, `next_player/B` | Website **writes**, Board **deletes** | Write `{ "name": "ALICE" }` (the board keeps up to 5 uppercase `A-Z` / `0-9` / space characters and deletes the node once read). |
| **Start PVP Match from Website** | `next_player/A`, `next_player/B` | Website **writes**, Both boards **delete** | Generate a unique `matchId` (e.g. `"m123456"`) and integer `seed`, then write `{ "name": "P1", "mode": "pvp", "match": "<matchId>", "seed": <seed> }` to `next_player/A` and `{ "name": "P2", "mode": "pvp", "match": "<matchId>", "seed": <seed> }` to `next_player/B`. |
| **Solo Leaderboard** | `scores` | Board **POSTs**, Website **reads** | Each entry is `{ "score": <0-99>, "player": "ALICE", "time": <totalSec>, "avg": <secPerRound>, "ts": <ms> }`. `rules_v4.json` indexes `score` and `ts` for sorting. |
| **Live PVP Match Info** | `matches/<matchId>/info` | Board A **writes once**, Website **reads** | `{ "p1": { "board": "A", "name": "..." }, "p2": { "board": "B", "name": "..." }, "seed": <num>, "ts": <ms> }`. |
| **Live PVP Round Progress** | `matches/<matchId>/progress/A` & `B` | Boards **write**, Website **reads** | `{ "round": <1-99> }` updated after each completed round. |
| **PVP Final Results** | `matches/<matchId>/results/A` & `B` | Boards **write once**, Website **reads** | `{ "score": <roundsDone>, "round": <roundNum>, "failed": true \| false, "time": <totalSec>, "avg": <secPerRound> }`. |

*(Internal board-to-board handshake paths `pvp_wait/{A,B}`, `pvp_ready/{A,B}`, and `pvp_go` are managed automatically by the ESP32s.)*

---

## Game & PVP Overview

- **Mode Select**: `RED` = Solo, `BLUE` = PVP.
- **Timing**: Rounds 1–7 play at `0.8 s` per step; rounds 8+ speed up to `0.4 s` per step. Player button presses flash for `0.3 s`.
- **PVP Sync**: Both boards use the same PRNG seed, wait for each other after every completed round, and forfeit on a `20 s` heartbeat timeout or `12 s` match absence.
