# Room Assistant Server

The backend provides health, authenticated device heartbeat and test-message
routes, raw audio upload, and an authenticated speech-to-speech assistant turn.
The assistant runs local CPU-based speech recognition, conversation, and speech
generation. It does not control devices or call external AI services.

## Architecture and privacy

- FastAPI listens on `127.0.0.1:8088` through the isolated `api` Compose service.
- The dedicated HTTPS Nginx site proxies only the project's health, device,
  audio, and assistant routes. The LLM has no published host port and is
  reachable only on the project Docker network.
- Device requests use the existing Bearer token and `X-Device-ID` validation.
- Speech input and generated WAV files are held only in memory or the API
  container's bounded `/tmp` tmpfs while processing. Nginx request buffering is
  disabled on audio routes. Raw audio is not written to persistent storage or
  logs.
- Session text is held in memory for up to 30 minutes of inactivity. Generated
  WAV responses are held in memory for up to five minutes. Restarting the API
  clears both; no database or Redis is used.
- Logs include stage durations and byte counts only, never tokens, audio,
  transcripts, or assistant responses.

## Models and resource use

The selected CPU models were benchmarked in disposable, resource-limited
containers on this VPS:

| Component | Selected model | Measured result |
| --- | --- | --- |
| Speech recognition | `whisper.cpp` `tiny.en-q5_1` | 11-second sample in 3.8 seconds, about 129 MiB peak RSS with two CPUs |
| Conversation | Qwen2.5 0.5B Instruct `Q4_K_M` | Simple 32-token prompt completed in 1.05 seconds; 125 MiB container memory after generation |
| Speech generation | Piper `en_US-lessac-medium` (was `en_US-libritts-high`) | libritts-high: warm 2.2-second WAV in 3.2 seconds, about 274 MiB peak RSS with two CPUs. lessac-medium is faster; production switched to it on 2026-12-25 (0.3-4.6 s per reply on the VPS) |

These are smoke benchmarks, not a representative accuracy or latency study.
The API and LLM containers have CPU and memory limits (the API may use 3 of
the VPS's 4 CPUs, with 3 Whisper threads; the LLM 1.5) and accept only one
assistant turn at a time. Whisper is English-only in this v1 contract.

The model downloader pins repository revisions and verifies file sizes and
checksums. Model/runtime terms: whisper.cpp and its tiny English model are
MIT-licensed; Qwen2.5 0.5B is Apache-2.0; the Piper runtime is GPL-3.0-or-later,
and the voices' terms are on their Piper model cards (the LibriTTS voice is based on CC BY 4.0 data; check the Lessac voice's card before redistributing it or the firmware's recorded clips). Retain the required
attribution and review the model/source licenses before redistribution.

## Configuration and device token

The host's ignored `.env` contains the device token and is mode `600`. Do not
commit it, print it into logs, or send it in chat. `.env.example` contains no
production token. For a fresh install:

```sh
cp .env.example .env
chmod 600 .env
```

Generate a 256-bit URL-safe token with:

```sh
python3 -c 'import secrets; print(secrets.token_urlsafe(32))'
```

Set that value as `ROOM_ASSISTANT_DEVICE_TOKEN` and configure the matching
`ROOM_ASSISTANT_DEVICE_ID` (default `room-esp32-01`). If either is unset, device
routes return 503; an unknown device or missing/incorrect token returns 401.
The verifier compares the ID and token in constant time. There is no public
device-registration endpoint.

To rotate/revoke the token, replace it in `.env` and recreate only this
project's API service. Update the device's private credentials separately.

## API

### Existing routes

- `GET /health`
- `POST /api/v1/devices/heartbeat`
- `POST /api/v1/devices/test-message`
- `POST /api/v1/audio/chunk`

The audio chunk route accepts non-empty, even-length raw 16 kHz mono signed
16-bit little-endian PCM with `Content-Type: application/octet-stream`, up to
64 KiB. It only validates and acknowledges a chunk; it does not assemble chunks
or perform speech recognition.

### Assistant turn

`POST /api/v1/assistant/turn` takes one complete utterance, not a WAV file or
an individual 64 KiB chunk. The body is raw 16 kHz mono signed 16-bit
little-endian PCM, without a WAV header. Maximum duration is 30 seconds
(960,000 bytes).

The body may instead be IMA ADPCM, a quarter of the size, with
`Content-Type: audio/x-ima-adpcm`: 16 kHz mono in 256-byte blocks of 505
samples, the layout of a WAV IMA ADPCM `data` chunk without the WAV header
(each block: the first sample as int16, the step index as uint8, a zero byte,
then 252 bytes of 4-bit codes, low nibble first; the last block may be
shorter). The firmware uses it because its link to the VPS is slow
([app/core/adpcm.py](app/core/adpcm.py) is the reference codec).

Required headers:

```text
Authorization: Bearer <DEVICE_TOKEN>
X-Device-ID: room-esp32-01
Content-Type: application/octet-stream
```

Optional continuation header:

```text
X-Session-ID: <session UUID returned by an earlier turn>
```

Omit `X-Session-ID` to start a new session. The response's `session_id` is
device-bound and can be sent on the next turn.

Optional wake word header, used by the firmware's always-on microphone:

```text
X-Wake-Word: required | optional
```

With `required` (the device is asleep), a reply is generated only when the
transcript opens with the wake phrase ("Alexa", or "Hi/Hey Neura"; at most
three words may come before it). Otherwise the answer is 200 with
`processing_status: "no_wake_word"` and only `recognized_text`, so background
speech costs a transcription but no reply. With `optional` (the device is
awake) a leading wake phrase is removed and anything else is answered as usual.
In both modes, the wake phrase alone answers `processing_status:
"wake_word_only"`. A wake phrase followed by a question is answered with the
wake phrase removed from `recognized_text` and from the text the model sees.
Without the header the transcript is used unchanged.

Optional reply format header:

```text
X-Reply-Audio: ima-adpcm
```

With it, the reply audio is resampled to 16 kHz and served as a standard IMA
ADPCM WAV (format 0x11, 256-byte blocks; `sample_format: "ima_adpcm"`,
`sample_rate_hz: 16000` in the response), about a sixth of the size of the
default 22.05 kHz PCM WAV. Any other value is rejected with 422. Example:

```sh
curl --fail-with-body \
  https://assistant.huzaifanasir.dev/api/v1/assistant/turn \
  -H 'Authorization: Bearer <DEVICE_TOKEN>' \
  -H 'X-Device-ID: room-esp32-01' \
  -H 'Content-Type: application/octet-stream' \
  --data-binary @utterance.pcm
```

Successful response:

```json
{
  "processing_status": "completed",
  "session_id": "a8f4b52c-12b3-4f20-a82f-1e9dbcc65b9b",
  "turn_id": "bd0e5a89-6489-42a4-b39d-9f4bba3d36ad",
  "recognized_text": "What time is it?",
  "assistant_text": "I cannot access the current time.",
  "audio": {
    "url": "/api/v1/assistant/turns/bd0e5a89-6489-42a4-b39d-9f4bba3d36ad/audio",
    "content_type": "audio/wav",
    "sample_rate_hz": 22050,
    "channels": 1,
    "sample_format": "pcm_s16le"
  }
}
```

Fetch the generated WAV with authenticated
`GET /api/v1/assistant/turns/{turn_id}/audio`, sending the same
`Authorization` and `X-Device-ID` headers. The WAV is mono PCM signed 16-bit
little-endian; its sample rate is reported in the turn response and the audio
response headers. The relative audio URL uses the same HTTPS hostname.

The API waits for recognition, response generation, and speech generation
before returning `processing_status: "completed"`. It returns 400 for empty or
odd-length PCM or invalid ADPCM, 401 for invalid device credentials, 404 for an unknown/expired
session or audio response, 413 for a body over 960,000 bytes, 415 for an
unsupported content type, 422 when no usable speech is recognized, 503 when
models are unavailable or another device's turn is running, and 504 on model
timeouts. Only one turn runs at a time: a new turn from the device whose turn
is running cancels that turn (it answers 409, "superseded by a newer turn"),
so the user can ask something else without waiting for the previous answer.
The Piper voice stays loaded in memory (it is loaded at startup), so speech
generation takes about 0.1-0.3 s for a short reply.
Spoken replies are limited to 64 generated tokens and 320 characters to keep
responses concise and bound speech-synthesis time.

## Deployment and tests

Run the test suite before deploying:

```sh
docker build --target test -t room-assistant-test .
docker run --rm room-assistant-test
```

Build the API image and install the pinned models into this project's persistent
model volume:

```sh
docker compose build api
docker compose run -T --rm --no-deps --entrypoint python api scripts/download_models.py
```

Start or update only this project's API and LLM services:

```sh
docker compose up -d --no-deps llm api
docker compose ps api llm
docker compose logs --tail 50 api llm
curl --fail http://127.0.0.1:8088/health
```

The API uses the quantized Whisper binary built from the pinned whisper.cpp
source revision. Model files live in the `room-assistant-models` Docker volume;
the downloader is safe to rerun and verifies already-installed files.

The dedicated proxy configuration is
[deploy/nginx/assistant.huzaifanasir.dev.conf](deploy/nginx/assistant.huzaifanasir.dev.conf).
It has route-specific body and timeout limits; HTTPS certificates and global
Nginx configuration are unchanged. Validate before reloading Nginx:

```sh
nginx -t
systemctl reload nginx
```

The VPS copy in `/root/room-assistant-server` is a plain folder, not a git
checkout. To update it, back it up, copy the tracked files over it without
`.env`, `firmware/`, `tools/` and `docker-compose.local.yml`, and rebuild and
restart only the API (the LLM container and Nginx stay as they are):

```sh
ssh root@VPS 'tar czf /root/room-assistant-server.backup-$(date +%F).tgz -C /root room-assistant-server'
git ls-files | grep -v -e '^firmware/' -e '^tools/' -e '^docker-compose.local.yml$' -e '^\.env' \
  | tar cf - -T - | ssh root@VPS 'tar xf - -C /root/room-assistant-server'
ssh root@VPS 'cd /root/room-assistant-server && docker compose build api \
  && docker compose run -T --rm --no-deps --entrypoint python api scripts/download_models.py \
  && docker compose up -d --no-deps api'
curl --fail https://assistant.huzaifanasir.dev/health
```

The firmware in
[firmware/esp32_s3_room_assistant/](firmware/esp32_s3_room_assistant/)
(v0.10.0) runs on its own once powered (a USB phone charger is enough): it
listens with the INMP441 from boot, talks to the server over HTTPS, and keeps
working for the light when the internet is down.

| | Internet up | Internet down |
|---|---|---|
| Asleep | the board listens for "Alexa" itself; nothing is sent | same |
| "Alexa, question" | sent to the server, answer printed and played | says "I'm offline. I can only switch the light." |
| "Alexa, turn on/off the light" | recognized on the board and switched at once; unclear cases go through the server's allow-list below | recognized on the board, no internet needed |
| "go to sleep" / a minute without a question | back to sleep | back to sleep |

How it works:

- **Wake word on the board.** Espressif's ESP-SR (WakeNet9 "Alexa", the
  `wn9_alexa` model) runs on the ESP32. While asleep, no audio leaves the room.
  After "Alexa" (in one breath with the question, or followed by it) each
  utterance is sent with `X-Wake-Word: optional`, so the server removes
  "Alexa" from the transcript. Awake, every utterance is a question until "go
  to sleep" (also "stop listening", "goodbye", "good night") or a minute
  without one. Saying "Alexa" while a reply plays stops it.
- **"Hi Alexa" and "Hey Alexa".** The model is trained on "Alexa" alone, and
  at its built-in threshold (about 0.64) a run-together "Hey Alexa" often
  scored too low. The firmware sets 0.55. Measured with 30 Piper clips in 10
  voices played through PC speakers, plus 24 sentences without the wake word:

  | Threshold | "Alexa" | "Hi Alexa" | "Hey Alexa" | False wakes |
  |---|---|---|---|---|
  | built-in (~0.64) | 6/10 | 3/10 | 1/10 | 0/24 |
  | 0.60 | 9/10 | 5/10 | 5/10 | 1/24 |
  | 0.55 (default) | 10/10 | 6/10 | 7/10 | 2/24 |
  | 0.48 | 10/10 | 7/10 | 8/10 | 2/24 |

  The false wakes came from words that sound like it ("electric", "a
  lexicon"). When the wake word fired well inside a recording, the board asks
  the server to confirm "Alexa" is in the transcript (`X-Wake-Word: required`)
  and goes back to sleep, silently, if it isn't. `T0.6` makes it stricter.
- **Light commands on the board first.** The board itself recognizes fixed
  phrases (MultiNet7 English): "turn on/off the light", "switch on/off the
  light", "turn the light on/off", "go to sleep", and the short "lights
  on/off", "light on/off". It listens for them for about 6 seconds after
  "Alexa", and all the time while awake (not while a reply plays, so the
  reply's words can't switch the light). Online, a full phrase in an
  utterance no longer than 3.5 s is carried out on the board within about a
  second, with no upload; the short phrases (which "is the light on?" also
  matches), longer sentences and everything else go to the server, whose
  allow-list handles questions, negations and other devices. Measured with
  Piper clips: right after "Alexa" the board recognized 20 of 24 commands; while
  already awake, without "Alexa", only about 3 in 10 (Espressif's command model
  does best in a window that opens at the wake word). What it misses goes to the
  server and is still switched, about 5 s later. In about 100 tries it never
  picked a wrong command. A known limit: a short negation such as "don't turn
  on the light" can still match on the board; the board says "Light on." so it
  is noticed.
- **Offline.** When the server can't be reached, all of those phrases work
  after "Alexa"; anything else ends with "I'm offline". The board counts as offline when Wi-Fi is down, the clock
  isn't set yet (HTTPS needs it), or the last request got no answer; heartbeats
  every 30 seconds bring it back online. Wi-Fi reconnects, the clock sync, the
  heartbeat and reopening a dropped server connection (a new TLS handshake
  takes 4-6 s) all run in a background task, so neither a dead router nor a
  slow handshake keeps the board from hearing commands.
- **Spoken offline replies.** The ESP32 has no English text-to-speech, so the
  few things it says without the server ("Light on.", "Light off.", "I'm
  offline...", "Going to sleep.", "Only the light is connected.", "I can't
  reach the server right now.") are clips recorded once with the server's own
  Piper voice by [firmware/tools/make_voice_clips.py](firmware/tools/make_voice_clips.py)
  into `voice_clips.h` (16 kHz, about 250 KB of flash).
- **Fast over a slow link.** The board's TCP window is fixed at 5.7 KB, which
  limits it to about 12 KB/s over the ~0.5 s round trip to the VPS. So
  questions are sent as IMA ADPCM (a quarter of the size of 16-bit PCM), the
  reply comes back as 16 kHz ADPCM (`X-Reply-Audio: ima-adpcm`, about 8 KB per
  second of speech, a sixth of the PCM WAV), playback starts once 1 s of it
  is buffered instead of after the whole download, and all requests share one
  kept-open HTTPS connection (no new TLS handshake per request; the heartbeat
  every 30 s keeps it under Nginx's 75 s idle limit). Against an older server
  that refuses ADPCM (415) it falls back to PCM. Measured on the VPS:
  "Alexa, what is the capital of France?" is answered 5.2 s after the
  question ends and the voice starts 0.4 s later (it was 17-20 s in v0.9.0);
  a request on the kept connection takes 0.2-1 s.
- **Short memory.** The board sends back the server's `session_id`
  (`X-Session-ID`), so a follow-up ("and Spain?") continues the conversation.
  It starts a new one after 5 minutes without a question, when the server says
  the session expired (404), or on `n`.
- **Status LED** (the board's RGB LED, GPIO48): off = asleep, blue = awake,
  yellow = waiting for the server, green flash = light switched, a short red
  blink every 2 seconds = offline.

Flashing, once per board (the speech models live in their own flash
partition):

1. `python firmware/tools/build_srmodels.py --install` downloads Espressif's
   esp-sr 2.6.2 release (about 190 MB, once), checks every model file against
   Espressif's published SHA-256 checksums, and writes
   `firmware/srmodels/srmodels.bin` (`wn9_alexa`, `mn7_en`, `fst`,
   `vadnet1_medium`; 3.3 MB, ESPRESSIF MIT License). `--install` also copies it
   to where the Arduino core's upload step looks for it. Rerun it after
   updating the ESP32 core.
2. In the Arduino IDE choose Tools > Partition Scheme > "ESP SR 16M (3MB
   APP/6MB SPIFFS/3.9MB MODEL)" and upload as usual; the models are flashed at
   0xC10000 with the sketch. With arduino-cli, add `PartitionScheme=esp_sr_16`
   to the FQBN and copy `srmodels.bin` into the build folder before uploading.

Without the models the firmware still runs: it prints that on-board speech did
not start and falls back to the server-side wake word (`X-Wake-Word:
required`, every utterance is sent and only those starting with "Alexa" are
answered). [firmware/sr_test/](firmware/sr_test/) is a standalone check of the
wake word and commands (no Wi-Fi).

Over the serial monitor, `t` turns listening off and on, `a` turns the wake
word off (every utterance answered) and on, `n` forgets the conversation,
`T<value>` sets the wake word threshold (0.4-0.99, lower wakes more easily;
`T0` restores the default), `M<value>` sets the board's command threshold
for testing (a restart restores the default), `i` prints the wake threshold,
the last command the board heard with its probability and the recognizer's
counters, `m` toggles a level meter, `r` records 5 seconds and prints sample, duration, byte
and RMS figures, and `s` records 5 seconds and sends it. `x`, `w`, `p` and `l`
are microphone diagnostics (the on-board recognizer pauses while they run);
`w` pairs with [firmware/tools/capture_wav.py](firmware/tools/capture_wav.py)
to save a recording as a WAV. To hear every utterance listening mode sends,
run [firmware/tools/listen_monitor.py](firmware/tools/listen_monitor.py)
instead of the Arduino Serial Monitor: it turns on `d` (stream each recording
over USB), prints the device output, and saves each utterance as a WAV in a
`recordings` folder next to this repository. Recordings stay on the PC; the
server still never stores audio.
After a successful turn it downloads the reply WAV
(`GET /api/v1/assistant/turns/{turn_id}/audio`) and plays it on the MAX98357A
speaker; `b` plays a test beep, `P<audio path>` plays a given reply (used by
the laptop client below), and `S` stops the reply that is playing. At boot the
firmware prints why it last restarted (for example a brownout, which means the
supply voltage dipped). HTTPS certificate validation stays
on (the firmware trusts Let's Encrypt's ISRG Root X1 and X2); plain HTTP is
allowed only when `secrets.h` defines `ALLOW_INSECURE_LAN_HTTP`.
The turn request waits up to 65 seconds for the reply (the `HTTPClient` maximum).

Relay control (Stage 8) runs entirely on the ESP32. The language model never
switches anything: after each turn the firmware compares the recognized text
with a fixed set of phrases ("turn on the light", "lights off", "switch off the
lamp", ...). If one matches, it switches the relay, beeps, and skips the spoken
reply (it says "Light on/off." instead). Questions and negations ("is the light on", "don't turn on the light")
never switch anything (nor does any text ending in "?", because speech
recognition sometimes drops the question word: "the light on?"), and asking for a device that is not connected ("turn on
the fan") is refused. Serial commands: `c light <on|off|toggle>`, `c status`,
`c polarity <low|high>` (saved in flash; single-relay boards are either active
low or active high), and `V<text>` to test a phrase without speaking it. `k`
reports whether a wire on GPIO15 is connected to GND, which finds NO and NC on
unlabeled relay terminals without a multimeter (at rest, COM is connected to
NC). The relay is off at boot and after a reset.

Firmware wiring (ESP32-S3 N16R8): INMP441 SCK→GPIO4, WS→GPIO5, SD→GPIO6,
L/R→GND (left slot), VDD→3V3. MAX98357A BCLK→GPIO7, LRC→GPIO8, DIN→GPIO9,
SD→GPIO10, VIN→5V; the firmware holds SD low (amplifier off) except while
playing. 1-channel 5 V relay module (Songle SRD-05VDC-SL-C):
IN→GPIO11, VCC→5V, GND→GND; the coil does not switch on 3V3. On the 220 V side,
live goes through a fuse to COM and NO goes to the appliance; NC stays unused.
In the default active-low mode the pin is driven open-drain, so the relay stays
off while the ESP32 is booting or unpowered. Arduino
IDE board settings: ESP32S3 Dev Module, Flash Size 16MB, PSRAM "OPI PSRAM", USB
CDC On Boot "Enabled", Partition Scheme "ESP SR 16M". Without the laptop, power
the board from a USB phone charger; the amplifier's VIN and the relay's VCC
need 5 V from that charger too (shared GND).

## Local development

To test the firmware against a server on your own computer before deploying:

1. Use a **local-only** device token in `.env`. The device talks to a local
   server over plain HTTP, so the token crosses the LAN unencrypted; never reuse
   the VPS token.
2. Build, download the models, and start the stack with the local override.
   It publishes port 8088 on all interfaces instead of `127.0.0.1`, gives each
   container 4 CPU cores and 4 threads (the VPS: 3 CPUs and 3 Whisper threads
   for the API, 1.5 CPUs and 2 threads for the LLM; both use the
   `en_US-lessac-medium` voice). On an 8-core PC a warm turn takes about
   4 s (speech to text ~1.5-2 s, reply ~0.5 s, voice ~1.8 s).

   ```sh
   docker compose build api
   docker compose run -T --rm --no-deps --entrypoint python api scripts/download_models.py
   docker compose -f docker-compose.yml -f docker-compose.local.yml up -d llm api
   ```

3. On Windows, allow inbound TCP 8088 on the Private network profile only.
4. In the firmware's `secrets.h`, set `BACKEND_BASE_URL` to
   `http://<computer-LAN-IP>:8088`, define `ALLOW_INSECURE_LAN_HTTP`, and use
   the same local token.

Never use `docker-compose.local.yml` on the VPS.

### Laptop microphone client

[tools/voice_client.py](tools/voice_client.py) talks to the same
`/api/v1/assistant/turn` API as the ESP32, using the computer's microphone and
speakers. It is useful for testing the server without the device hardware. It
reads the device ID and token from `.env`, keeps the conversation session
between turns, saves each utterance as a WAV in the `recordings` folder next to
this repository, and plays the spoken reply.

It waits for a wake word, detected on the laptop by
[openWakeWord](https://github.com/dscripka/openWakeWord) (the model downloads
once, then it runs offline). After the wake word it answers every question
until you say "go to sleep" ("goodbye", "stop listening" and "good night" also
work), or after 60 s without speech. While it is thinking you can simply ask
something else; while it is speaking, say the wake word to interrupt it. The
wake word is "Hi Neura" once `tools/hi_neura.onnx` exists (see
[tools/wakeword/TRAINING.md](tools/wakeword/TRAINING.md)), otherwise "Alexa".
openWakeWord's ready-made models, including "Alexa", are licensed for
non-commercial use only.

```sh
python -m pip install numpy sounddevice scipy openwakeword
python tools/voice_client.py                        # say the wake word, then talk
python tools/voice_client.py --always-listen        # no wake word: just talk
python tools/voice_client.py --push-to-talk         # Enter to start/stop
python tools/voice_client.py --file utterance.wav   # send a WAV once
python tools/voice_client.py --url https://assistant.huzaifanasir.dev   # VPS
python tools/voice_client.py --esp                  # reply plays on the ESP32 speaker
```

With `--esp` (needs `pyserial` and firmware 0.5.0+), the client first sends the
recognized text to the ESP32, which switches a relay if it is one of the fixed
commands. Otherwise the client sends the reply's audio path to the ESP32 over USB; the ESP32 downloads the WAV from the server
over Wi-Fi with its own credentials and plays it. The ESP32 and the client must
use the same device ID, because reply audio is bound to the device that asked.

The Compose project has its own network and named volumes. Do not use global
Docker cleanup commands; `docker compose down` stops only this project and
preserves its named volumes.
