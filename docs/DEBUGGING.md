# Debugging Lokado

What to look at when something does not work, and what to send with an issue.

## 1. Collect diagnostics

On the setup page (or the **Heating** panel in Home Assistant): **Settings →
Advanced → Log → Diagnostics**. It collects, in one text file:

- the firmware, the uptime and what started the gateway last (`power on`,
  `software restart`, `panic`, `task watchdog`, …),
- the settings, every room (target, mode, schedule's next change, its
  temperature and who measures it) and every device (battery, signal, last
  seen, status),
- the gateway's log: about 64 KB of its most recent lines, and the last lines
  from before its previous restart, marked `before the restart:`.

**Anonymise** is on by default: device serials, radio addresses, the home id,
sensor topics and IP addresses become placeholders (`VA-1`, `eui-2`,
`home-id`, …), the same placeholder for the same value throughout. Room names
stay. The file never holds the WiFi, MQTT or page passwords or the network
key: the gateway does not show them anywhere. Read it before you share it all
the same.

**Download** saves it as a file; in the Home Assistant app on a phone, where
downloads may not work, use **Copy** and paste it into the issue.

## 2. Open an issue

[New issue](https://github.com/svenrienstra/tado-local-coordinator/issues/new/choose),
"Something does not work". Say what you did, what you expected, what happened
and when (the time helps find it in the log), and attach the diagnostics.

## Other ways to the log

- **The page:** Settings → Advanced → Log → **Show log**, newest at the bottom;
  **Load older** pages back.
- **HTTP:** `curl -u admin:<page password> http://<gateway>/api/log` gives the
  newest lines as JSON (`{"from","to","more","text"}`); add `?before=<from>`
  for the page before.
- **MQTT:** the gateway's notices (not every radio line) go to
  `tado/gateway/log` as they happen: `mosquitto_sub -t tado/gateway/log -v`.
- **USB serial** (`idf.py monitor`, 115200 baud, the board's "UART" port)
  shows everything, ESP-IDF's own lines too. Opening the port resets the
  ESP32 on most boards, so use it to watch a start, not to catch a problem
  already happening.

## Reading the log

Each line starts with its time (`12-08 10:15:03`, the home's time zone), or
`+123s` (seconds since start) before the clock is set. Lines worth knowing:

| Line | Means |
|---|---|
| `started: <why>; firmware <build>` | the gateway started; `<why>` is what restarted it |
| `before the restart: …` | the last lines from before that restart (not after a power cut) |
| `wifi up` / `wifi down`, `mqtt connected` / `mqtt disconnected` | the network; the devices keep heating without it |
| `<serial> <eui> waits for a room: …` | a device joined and has no room yet |
| `GET d/<serial>/config …`, `schedule: asking … to read its week again` | a device reading its settings or its week |
| `cc1312: …` | the radio chip: a reset, a lost event, its link to the ESP32 |
| `room <name>: …` | a change to a room: setpoint, schedule, window, who measures it |
| `firmware … kept: it runs` | a new build stayed after 30 s; without this line the next restart goes back to the previous build |

## Common problems

- **A device does not join.** The pair window lasts 120 s (Add device). A
  valve: hold the button above the batteries for 3 s; one paired before may
  need its batteries out and back in. A device stays with one coordinator: one
  still paired to the tado bridge must be reset first. Look for its serial in
  the log.
- **A valve keeps its wrench lit.** It has not had its configuration yet. Put
  it in a room; its Calibration in Home Assistant goes to `done` once it has
  homed its motor.
- **A room shows "unconfirmed".** Its device has not reported the new target
  yet. Battery devices answer in their next window, within minutes; check the
  device's last seen and signal. Below about -85 dBm links get unreliable.
- **Nothing in Home Assistant.** Check MQTT in the log (`mqtt connected`), and
  that Home Assistant's MQTT integration uses the same broker. Entities appear
  through MQTT discovery under the `homeassistant/` prefix.
- **The boiler does not fire.** It runs on the wall thermostat: only rooms
  with a demand above 0 % ask for heat, and the thermostat passes it on in
  its own cycle, often a minute or two later. Its Boiler problem and boiler
  code in Home Assistant show what the boiler reports.
- **The gateway restarts.** The diagnostics' first lines say why
  (`started: panic`, `task watchdog`, …) and `before the restart:` lines show
  what it was doing. The devices keep heating meanwhile: the radio chip keeps
  them served.

## For developers

- Host tests: `cd gateway && make test`; the radio firmware: `cd firmware &&
  make test`.
- `tools/trace` turns a capture of the link between the ESP32 and the CC1312
  into a redacted text trace.
- Device and protocol notes: `docs/SENSOR.md`, `docs/JOIN.md`, freedo's
  `docs/PROTOCOL.md` (`.reference/freedo`).
