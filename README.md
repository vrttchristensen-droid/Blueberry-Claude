# Multiple-choice reader: proof of concept

Three parts: a **button board** (input + haptic output), a **camera board** (capture + sharpness
ranking), and a **Render server** (job lock, vision, voting).

```
button press ──POST /button──▶ server creates job (rejects new presses while one exists)
                                   │
server ──pushes "capture" over the camera's open WebSocket──▶ camera board
   burst of 8 photos into memory → camera off → ranks by sharpness (JPEG size)
   → sends best 4 over the same WebSocket → saves all 8 to SD while the server works
                                   │
server: starts reading each photo the moment it arrives (all 4 in parallel)
        3 agree → answer immediately   |   3-way agreement impossible → retake
                                   │
server ──pushes the result over the button board's open WebSocket──▶ vibrates → job closed
```

## Setup

### Server (Render)
1. Create a Render Blueprint from this repo (`render.yaml` at the root points at `server/`)
   (or a Web Service with the same build/start commands).
2. Set `DEVICE_KEY` (long random string) and `ANTHROPIC_API_KEY`.
3. Keep **one worker** and **one instance**: job state is in memory.
4. The free plan sleeps when idle, which adds a long delay to the first press. Use a paid plan
   for 24/7.

Optional env vars: `CLAUDE_MODEL`, `JOB_TIMEOUT_S` (90), `RESULT_HOLD_S` (120).
Default model: `claude-fable-5-2` (the most capable). If it declines a photo, that photo is re-read with
`FALLBACK_MODEL` (default `claude-opus-5-5`).
`AI_EFFORT` (default `medium`): how much the model thinks before answering; `medium`/`high` are more careful
but slower. `MAX_TOKENS` (default 4000): newer models' thinking counts toward this, so keep it large.
The model is asked to reply with only the letter (or UNCLEAR), which keeps each read short.
`CLAUDE_MODEL=claude-haiku-5-5` reads photos noticeably faster but is less accurate on hard
questions; the default is `claude-sonnet-5-5`. Render's logs show `image read in X s` for each
photo and `job ... done in X s` for the whole job, so you can compare.

Opening the service URL shows `camera_connected: true` when the camera board's WebSocket is up.

### Wi-Fi networks (both boards)
At the top of each sketch, `WIFI_NETWORKS` lists networks in priority order. On connect the board
scans and joins the highest one in range. Add or remove lines as needed.

### Live view (camera board)
In the camera board's Serial Monitor type **F**: it prints `http://<board-ip>/`. Open that in a
browser on the same Wi-Fi. Type **G** to stop. Button presses still work during live view: the stream
pauses, the 8 full-resolution photos are taken, and the stream resumes. The board runs warm while
live view is on.

### Debug page: see what the AI saw
Open `https://<your-service>.onrender.com/debug?key=<DEVICE_KEY>` in a browser. It shows the last press's
4 photos exactly as the AI received them, what the AI answered for each, and the result. Kept in memory
only (gone after a server restart). Anyone with the link can see it, so don't share it.

### OV5640 autofocus camera (camera board)
The camera board detects an OV5640 automatically. Install the **OV5640 Auto Focus for ESP32 Camera**
library (Library Manager, search "OV5640"). Each job focuses once after the exposure settles and holds
that focus for the whole burst; live view focuses continuously. The Serial Monitor prints
`OV5640 autofocus ready` and `autofocus: focused in N ms`. An OV3660 still works as before. The OV5640
runs hot: fit the included heat sinks.

### Heat guard (camera board)
The camera board reads its chip temperature (approximate) every 2 s and prints it every 30 s;
type **T** to print it now. Above 70 °C live view is switched off and refused. Above 80 °C new jobs
are refused (the button gives the retake buzz, server log reason "too hot") until it cools below
70 °C. Thresholds are `TEMP_WARN_C`, `TEMP_STOP_C`, `TEMP_RESUME_C` near the top of the sketch.

### Button board on a XIAO ESP32-S3 without the fuel gauge
`button_board_s3_nogauge/button_board_s3_nogauge.ino` is the S3 button board firmware with all fuel gauge
(MAX17048) code removed, so the Adafruit MAX1704X library isn't needed. Wiring is the same minus the
gauge. Typing **S** shows whether it's on USB or battery. `/button_board` is unchanged and still works
with or without a gauge.

### Button board on a XIAO ESP32-C6 (external antenna)
`button_board_c6/button_board_c6.ino` is the same button board firmware for a **XIAO ESP32-C6**, using
the **external antenna** on the U.FL connector. Wiring is identical (same D-pin labels). In the Arduino
IDE pick board **XIAO_ESP32C6** (esp32 board package 3.0.0 or newer). Plug the antenna in before powering
it; set `USE_EXTERNAL_ANTENNA` to `false` to use the built-in antenna. The S3 version is unchanged.

### Button board battery
The button board keeps one WebSocket open to the server (`/button/ws`): a press goes up it and the
result is pushed back the moment it's ready, with no polling. It runs the CPU at 80 MHz and Wi-Fi in
max power-save while idle. The orange LED blinks once every 10 s on battery. If the WebSocket is
down, a press falls back to `POST /button` + polling. Needs the **WebSockets** library by Markus Sattler.
Opening the service URL shows `button_connected: true` when it's up.

### Button board
Wiring and libraries are at the top of `button_board/button_board.ino`. Set Wi-Fi, `SERVER`,
`DEVICE_KEY`, and `MOTOR_IS_LRA` to match your motor.

### Camera board
Install the **WebSockets** library by Markus Sattler. Set PSRAM to **OPI PSRAM**, format the card **FAT32** (32 GB is fine), fill in the same config.
After the first job, pull the SD card and check `/jobs/<id>/`:
- images upright and not mirrored? If not, change `set_vflip` / `set_hmirror`.
  This matters, because "topmost question" is judged from the image.
- `scores.txt` shows the sharpness ranking (by JPEG size); the top 4 are the ones that were sent.

Power: between jobs the camera sensor is in standby and released, the SD card is unmounted, the
CPU runs at 80 MHz and Wi-Fi uses modem sleep. A job switches to 240 MHz and full-speed Wi-Fi.
If photos come out dark, raise `WARMUP_MS` (800 ms).

## Button, buzzes and screen (`button_board_s3_nogauge`)

| Action / event | Buzz | Screen |
|---|---|---|
| Tap | asks a question | |
| Hold 3 s (armed) | 3 very fast ticks | |
| Hold 3–10 s, release | saves the page | |
| Hold 10 s | clears saved pages | |
| Board ready / request accepted | 1 short | "Ready" / "Thinking" |
| Answer | N clicks (A=1 … H=8), break, N clicks again | "Answer: C" + the AI's few-word reason |
| Page saved | short, long, short | "Saved" + pages in memory |
| Saved pages cleared | ramp up, strong 2 s, ramp down | "Cleared" |
| Retake / page unreadable | 2 long | "Retake" + why |
| Error / camera not connected | 4 quick short | "Error" / "No camera" + detail |
| Busy | 3 short | "Busy" |
| No Wi-Fi | 1 long + 4 short | "No Wi-Fi" |
| Server unreachable | 1 long + 6 short | "No server" |

Saved pages: while any page is saved, every question is answered with those pages as context.
They expire after 15 minutes unused (`PAGE_TTL_MIN`), at most 10 are kept (`MAX_PAGES`), and the
debug page lists them. The OLED is a 0.96" SSD1306 (128×64, I2C 0x3C) on SDA/SCL with the
DRV2605L; it turns off 30 s after the last update. Libraries: add **Adafruit SSD1306**.

Answers are reported **by position**: "C" means the third option, whatever its printed label.

## Failure handling
- Camera board not connected when the button is pressed → immediate error pattern.
- Any job stuck → error after 90 s, button unlocked.
- Result never collected (button board died) → auto-closed after 120 s.
- Fewer than 3 usable images → retake.

## Things to tighten past proof of concept
- **TLS:** both boards use `setInsecure()`. Pin Render's root CA with `tls.setCACert(...)`.
- **Battery:** the button board keeps Wi-Fi up. Light sleep with button wake would extend runtime
  a lot, at the cost of ~1–2 s reconnect per press.
- **Sharpness:** whole-frame Laplacian variance. If background clutter wins over the page,
  score only a center crop.
- **SD space:** each job is ~8 × 200–400 KB. Nothing is deleted automatically.
