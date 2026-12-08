# gateway/ — ESP32-S3 gateway (C)

The brain of the deployed coordinator (`../docs/PLAN.md` 4.2). It talks to the
CC1312 over UART with the host link (`../docs/HOSTLINK.md`) and runs 6LoWPAN,
CoAP and the tado resource model; it publishes device state over MQTT with
Home Assistant discovery, and serves a setup page for pairing devices and
putting them in rooms (setpoints: M3).

## Status

**M1 done (2026-11-18):** the protocol core in `core/`, plain C11 with static
tables, built and tested on the Mac.

**M2 built (2026-11-18), on hardware (2026-12-01):** the application in
`app/`, also plain C and tested on the Mac against the CC1312 firmware, and
its ESP-IDF build for the ESP32-S3 in `esp/`. On the ESP the sensor paired to
the gateway's own key, took a room on the setup page and reports to Home
Assistant; a setpoint and off/on from Home Assistant reached it and were
confirmed. OTA (M3.5) is not in it yet.

**M3 and M4 on hardware (2026-12-01/02):** setpoints, off and child lock
reach the devices; a valve follows the sensor in a room of two; the wall
thermostat joined (its boiler interface id kept, then learned from its own
report), took our configuration and fired the boiler on a room's demand.
Boost, home/away and the flow limit are tested on the Mac only.

```
make test     # 1500+ checks; needs ../.reference/freedo (git submodule) for the replay tests
```

## core/

| File | What |
|---|---|
| `coap` | CoAP encode/decode (RFC 7252), stable option order, extended deltas |
| `lowpan` | 6LoWPAN IPHC build/parse (RFC 6282), UDP/ICMPv6 checksums |
| `reasm` | RFC 4944 fragment reassembly in fixed slots |
| `tado` | device config, zone document, zone state with overlay, Block2 answers, `d/pair`, `auth/token`, `time`, Router Advertisement, 2.04/empty ACK, zone state write; report decoding |
| `session` | the coordinator logic: serves the installation, pairs on command, keeps device overlays and ends them; tells the gateway of each request (answered or not), decoded reports and the joined device |
| `hlc` | the gateway's side of the host link: frames requests, parses replies and events |
| `link.h` | TX requests and events as the session sees them, independent of the wire |

Everything is sans-IO: time comes in as `now_ms`, and TX, logging, random
bytes and wall-clock time go through callbacks.

Shared with the CC1312 firmware, not copied, from `../firmware/src`: `crc`,
`ccm`, `mac`, `bytes.h`, and the host link's `hlframe` (framing, and the
receive buffer that finds frames again after noise or a torn start) and
`hlproto.h` (message types, statuses, flag bits), so both ends read the wire
the same way. The ESP build takes only `crc` and `hlframe`: the gateway opens
no frames itself.

## app/

| File | What |
|---|---|
| `gwlink` | the host link over a byte stream: blocking requests (a `TX` returns the CC1312's handle, `HL_BUSY` retried every 100 ms for 8 s), events that arrive meanwhile queued with their own copy of the bytes |
| `gateway` | configures the CC1312, and again whenever it rebooted (a `boot` line after our `CONFIG`, or a `TX` refused as not configured); frame counters in blocks of 65536, the floor in flash moved on before the CC1312 gets near it; the carrier the CC1312 retunes to; rooms and joined devices: pair first, then put the device in a room, whose zone is served from then on (one device per room until M4); each room's setpoint, written to its device; reports out to MQTT, commands in |
| `install` | rooms and devices as they are kept in flash |
| `web` | the setup page's JSON API (routes in `web.h`), form bodies, HTTP Basic |
| `ha` | Home Assistant topics and payloads: retained state per device and zone (named after its room), a discovery config per sensor once it has a value |

The ESP-IDF code in `esp/main/main.c` gives the gateway its platform: the UART,
NVS, the clock (no `time` answer before SNTP set it), WiFi and MQTT. MQTT
messages reach the gateway task through a queue. The gateway publishes what
changed once per loop, after the devices were answered, with
`esp_mqtt_client_enqueue`, so the broker does not hold up an answer.

## esp/ — build and flash

ESP-IDF v6.1 (`esp-mqtt` is a managed component since v6.0, fetched on the
first build). Wiring: `../docs/WIRING.md`.

```
. ~/esp/esp-idf-v6.1.1/export.sh
cd esp
idf.py set-target esp32s3   # once; reads sdkconfig.defaults (and sdkconfig.secrets, if there)
idf.py build flash monitor  # the board's "UART" USB port
```

**Network settings.** A gateway with no WiFi name starts in setup mode: an
open access point **Lokado-setup** with a page at http://192.168.4.1 that
takes the WiFi (with a scan of the networks in range), the MQTT broker and a
password for the gateway's page (user `admin`), keeps them in NVS and
restarts into them. Holding the setup button (BOOT, GPIO0;
`CONFIG_TADO_SETUP_BUTTON_GPIO`) for 5 s restarts into setup mode again, to
change them. In setup mode the gateway keeps serving the devices, but has no
MQTT and no page of its own; a build that is still on trial never opens it
(without WiFi it goes back to the one before).

A build may also carry them, for a gateway flashed for yourself:

```
cat > sdkconfig.secrets <<'EOF'
CONFIG_TADO_WIFI_SSID="..."
CONFIG_TADO_WIFI_PASSWORD="..."
CONFIG_TADO_MQTT_URI="mqtt://192.168.1.10"
CONFIG_TADO_MQTT_USERNAME="..."
CONFIG_TADO_MQTT_PASSWORD="..."
CONFIG_TADO_WEB_PASSWORD="..."
EOF
```

These are used only where NVS has none: what the setup page saved wins.
`sdkconfig.secrets` and the generated `sdkconfig` then hold the credentials
and stay out of git, and so does every `.bin` built with them: never share
such a build. After changing `sdkconfig.secrets`, delete `sdkconfig` so it is
read again.

On first boot the gateway mints its own identity (coordinator EUI, network key,
home id) into NVS, and every device must be paired to it. To keep the devices
already joined to the Java bench tool, flash its identity instead, before the
first boot:

```
python tools/identity_nvs.py ../../host/state/coordinator.properties identity.csv
python -m esp_idf_nvs_partition_gen generate identity.csv identity.bin 0x10000
esptool.py --chip esp32s3 write_flash 0x9000 identity.bin
rm identity.csv identity.bin   # they hold the network key
```

### Updates over WiFi

Once the board runs a build with rollback (a bootloader from 2026-12-04 or
later: one `idf.py flash` over USB, which leaves NVS alone), later builds go
in over WiFi, from the setup page (Settings, Firmware) or:

```
curl -u admin:<web password> -H 'X-Tado: 1' --data-binary @build/tado_gateway.bin http://<gateway>/api/firmware
```

The image goes to the other app slot and is checked (chip, hash, project
name) before the gateway restarts into it. A new build is kept once it has run
30 s with WiFi up; a crash or watchdog restart before that boots the previous
one. The `.bin` holds the WiFi and MQTT credentials: send it to the gateway
only, never publish it. `/api/state` shows the running build under
`resources.firmware`.

**The log.** The gateway keeps its recent lines (its own, the session's and
the ESP's: WiFi, MQTT, updates) with their time, 64 KB in PSRAM; the last
3 KB are also kept in RTC memory, so after a restart other than a power cut
they come back as `before the restart:` lines. `GET /api/log[?before=<n>]`
gives them as `{"from","to","more","text"}`, a page of whole lines ending
before position `n`; the page shows them and builds a diagnostics file
(Settings, Advanced; `../docs/DEBUGGING.md`).

An ESP restart of its own (an update, a crash, a watchdog) leaves the CC1312
running: it keeps the devices joined and takes CONFIG again. At power-on, or
a restart from the USB port, the ESP resets it first. A CC1312 that
stops answering is reset by the gateway (5 s of silence, then less and less
often while it stays silent), and a gateway task stuck for 60 s restarts the
ESP (task watchdog).

NVS is not encrypted: anyone with the board can read the network key from
flash. NVS is never erased by the firmware (a failed `nvs_flash_init` stops it
instead), as erasing it would lose the key.

### The setup page

`http://<gateway address>/`, user `admin` (`CONFIG_TADO_WEB_USERNAME`) and
`CONFIG_TADO_WEB_PASSWORD`; with no password set the page refuses everyone.
No TLS (`../docs/PLAN.md` 3.3).

**In Home Assistant.** The app in `../homeassistant/tado_gateway` shows the
page as a sidebar panel, behind Home Assistant's login and remote access, so
the gateway itself need not be exposed. Add this repository in Settings →
Apps → App store → ⋮ → Repositories, install "Lokado" (the "Heating" panel), and set the
gateway's IP address and login in its configuration (`DOCS.md` there).

As in the tado app, a device is paired first and then put in a room:

1. **Add device** opens a 120 s pair window: long-press the device's button
   (a valve: the pairing button above its batteries, 3 s; a valve that was
   paired before may need its batteries out and back in first).
2. The device joins and is listed under **No room**. It asks for its config
   about once a minute and is marked "waiting for a room" until it has one.
3. Add a room, and pick it in the device's room list. The gateway answers the
   device's next config request with that room's zone. A room takes up to
   four devices: the one that measures it best owns it (wall thermostat, then
   sensor, then valve; the tile says "measures"), the others follow it, and the
   gateway forwards the zone traffic between them. A device that was in the
   room already learns of a new member at its next config check (hourly, or
   at once after a restart). A valve also gets its
   configuration written at once (`PUT d/config`), as the bridge does: it homes
   its motor and calibrates on it (its Calibration in Home Assistant goes to
   `done`). Without that write a valve keeps its wrench lit.

A wall thermostat (`RU...`) is the heat source: the first one that joins
drives the boiler on every room's demand, gets its configuration even in no
room, and every valve and sensor in a room gets its config written once when
it arrives. Its boiler shows on its device in Home Assistant: burner, flow,
return and hot water temperatures, flow setpoint, boiler demand, the boiler's
status (`S.04` burner on, as a Vaillant shows it), Boiler problem, the
applied flow limit and the boiler interface module it runs (heating and
modulation too, where the boiler reports them). Its boiler interface module
id is kept while it reports it, and can be set on the setup page for one
that lost it (a factory reset). **Flow limit** under Settings caps the flow
temperature the thermostat asks of the boiler (30-75 °C, 0: the boiler's own
maximum); a lower one keeps the return cool and the boiler condensing.
Before moving a thermostat, see
`../docs/JOIN.md` "Moving the wall thermostat".

Each room tile has a setpoint (5-25 °C); a change goes to the room's device
in its next window, as one from Home Assistant's climate entity does
(`tado/zone/<n>/setpoint/set`). The tile's status line shows what the device
confirmed.

**Schedules.** Each room has a weekly program: per day up to 12 blocks from
00:00, each a temperature or off. Heat and Auto on the tile (and the climate
entity's modes heat and auto, `tado/zone/<n>/mode/set`) choose between the
room's own setpoint and its schedule; the calendar button opens the week
editor, with copies Monday → Tuesday-Friday, Monday → every day and Saturday
→ Sunday. The gateway runs the schedule itself, in the home's time zone
(Settings: picked by name, like Europe/Amsterdam, which the page turns into
the POSIX TZ the gateway runs, `CET-1CEST,M3.5.0,M10.5.0/3`; a rule can also be
typed), so it keeps running without Home Assistant. A setpoint set in Auto, on the tile, in Home
Assistant or on the device, holds until the schedule's next change; a boost
runs on over a block; Away and Off take precedence. Home Assistant shows the
next change and its temperature as sensors. The week travels as text,
`00:00=17,06:30=21,22:30=17;...` (Monday first), over HTTP
(`GET`/`POST /api/rooms/<n>/schedule`) and MQTT (`tado/zone/<n>/schedule`,
retained, and `.../schedule/set`; a week sent is echoed back, also an
unchanged one, a refused one is not). Schedules are kept in flash apart from
the rest, written only when one changes. Firmware older than 12 blocks a day
reads a saved week with more blocks as none, and gives that room one block
all week.

**A week from elsewhere.** Something else can own a room's week, say a
script or an automation that sends it over MQTT. It names itself with
`tado/zone/<n>/source/set` (any name up to 63 bytes, like `Home Assistant`,
without quotes or backslashes; `none` ends it), which the gateway keeps in
flash and shows in `/api/state`. While a room has a source, the page's week
editor is read-only and says where the week comes from (`POST .../schedule`
answers 409); "Edit it here instead" there sets `none`. The source's own
`schedule/set` still comes in, so stop it sending too, or it takes the week
back the next time it does.

The devices hold a copy for when the gateway is down: after 25 minutes
without it they run the week on their own, on the home's offset from UTC,
which the gateway serves them and moves at DST. The copy is what the room
does now: in Auto its schedule, else all week its setpoint, its away
temperature while away, or off. A device is asked to read it again 30 s
after it changes.

Home or Away (top of the page, or the Away switch in Home Assistant) is for
the whole home: in away each room follows its away temperature (the moon
button; empty means off in away). The bolt button boosts a room to 25 °C
for 30 minutes, as the climate entity's boost preset does. A setpoint set while away is held
over the away temperature until changed (the tile says "Hold").

The power button switches a room off, home and away, as the climate entity's
off mode does (`tado/zone/<n>/mode/set`, `off` or `heat`): the device gets
`61e0=0` and no `6200`. Off ends a boost and refuses a new one; a setpoint set
while off is kept for when the room is on again (the tile says "On at").

The lock button next to a valve turns its child lock on or off, as the
**Child lock** switch on the valve's device in Home Assistant does
(`tado/device/<serial>/lock/set`, `ON` or `OFF`). The gateway keeps it in
flash, serves it when the valve reads it (a valve reads it after its config
and goes no further without an answer) and writes it to the valve on its next
sample. Only valves (serial `VA…`) have one.

A valve's device in Home Assistant also shows its **Status** (its fault word
as freedo names it: `ok`, `notMounted`, `lowVoltage`, …), its
**Calibration** (`idle`, `started`, `done`, or `failed (<why>)`) and
**Problem**, on for a fault or a device warning. A valve sends these when they
change, so after a gateway restart they show again at its next change.

**Open window.** A valve that sees the air cool fast reports an open window
(`PUT z/<n>/ow`); the gateway then holds the room off (`62e0=1` to its owner,
an overlay kept) for the room's window time, 15 minutes by default, and
writes it closed after that, or at once when the valve says so. A window can
also be told from outside, for a door or window contact in Home Assistant:
`tado/zone/<n>/window/set` with `open` (holds until `closed`, at most two
hours; send `open` again to keep it), `closed`, or `reset` (a person closed
it: also ends what a valve detected), and the same words as `state=` on
`POST /api/rooms/<n>/window`. Each room has a **Window** binary sensor and a
**Close window** button; the tile shows "Window open", click it to close.

**Room settings** (the sliders button) set a room's heating response and its
open-window detection and time (5-60 minutes), also `GET`/`POST
/api/rooms/<n>/options`. The response is a preset of the controller gains Kp,
Ki and Kd: Standard is tado's 1000/500/1500, Gentle 600/300/900 and Strong
1500/750/2250 (steps from tado's, not yet tried on the plant). With
**Controller tuning** shown (Settings, Advanced; kept in the browser) the
gains can be typed as well (Kp 100-5000, Ki 0-2000, Kd 0-7500, our own bounds
since the valve takes any value); a room with gains of its own shows Custom. Nothing is
written to the valves: the room's zone document changes, and they take it at
their next config read, within the hour, resetting their controller then. A
valve that has not read a new window time yet still runs its old one; the
gateway's hold ends at the new one.

**Measured by the gateway** (docs/PLAN.md "Virtual devices", phase A of
two). A room can take its temperature from Home Assistant: send it to
`tado/zone/<n>/temperature/set` (degrees C, 0-50, or `none`) every few
minutes, as the gateway takes no retained command; it is used while 30
minutes fresh. Or give the room a sensor's own topic (Room settings,
Temperature; `POST /api/rooms/<n>/measure` `topic=`), such as Zigbee2MQTT's
`zigbee2mqtt/<sensor>`: the gateway subscribes to it and its `/availability`
and reads the JSON's `temperature` (or a plain number), fresh for 2 hours
(such a sensor reports when its value changes), dropped when it goes
offline; a retained reading is left out, its age unknown. The page offers
Zigbee2MQTT's temperature sensors as topics to pick (`GET /api/sensors`):
the gateway reads Zigbee2MQTT's device list (`zigbee2mqtt/bridge/devices`,
on the default base topic), scanning it as it comes, since it can be 100 KB. `by=gateway`
(zones 1-99) or `by=device` chooses who measures, kept in flash with the
topic. The gateway runs the valve's own
controller for every room once a minute, on the sent temperature in a room
so measured, else on its device's (an hour at most since it reported; with
neither the demand is 0), and shows its demand in `/api/state`
(`controller`) beside the device's. Nothing of it goes on air yet: the
devices still measure and regulate the room themselves until phase B makes
the gateway the room's owner.

**Battery.** Each device has **Battery level** (%) and **Battery low**, as
freedo rates them: the level is the highest reading of the last 1.5-3 hours
(a cell sags while the motor or radio runs), low below 1.10 V a cell and back
above 1.15 V, 0-100 % linear from 1.10 to 1.50 V a cell. A valve has two
cells, the wall thermostat and the sensor three.

After the gateway starts, each room is written to its device once, so the
room is confirmed by the device's own ACK (a 2.04 to a state write means the
device holds that state; it echoes the state only when it changed) rather
than whenever it next reports. That also ends an overlay set on the device, as the device's
next read of its state would.

Moving a device that already took a room's config reaches it only at its
next config read: forcing that (a config write or `d/reboot`) is M4. Progress
also goes to `tado/gateway/log`; `tado/gateway/pair/set` opens a pair window
too (any message that is not empty or retained). No window opens while
the device table (16) is full.

## Tests

- `golden/vectors.txt` (freedo's builders) and `golden/host_vectors.txt` (the
  Java host's): every datagram and document is checked byte for byte. The
  Java host is the spec; regenerate its vectors with
  `cd ../host && ./mvnw test -Dtest=HostVectorsTest -Dgolden.write=true`.
- freedo's captured frames (`../.reference/freedo/tado/testdata`): all 370 open
  and parse, fragmented zone documents reassemble, corrupt frames fail the MIC.
- `test/test_session.c`: the Java `JoinSessionTest` cases, one for one, plus
  what only the C session does (a pair window while serving, a refused
  `d/pair`, reports, requests and the joined device handed to the gateway, no
  `time` before the clock is set).
- `test/test_hlc.c`: the host-link client against the real CC1312 firmware
  (`coordinator.c` and `hostlink.c` built for the Mac with the stub radio of
  `test/fw_peer.c`), including a device report end to end: sealed frame in,
  `RX` event, the session's 2.04 out as a `TX` the firmware seals for the
  device.
- `test/test_gateway.c`: the gateway against the same firmware over a byte
  stream: configuring, reboots, counter blocks, the carrier; pairing a device,
  its config request unanswered until it is put in a room through the page's
  API, then answered with that room's zone, and the rooms back after a
  restart; rooms renamed and deleted; the sensor's report out as Home
  Assistant messages.
- `test/test_ha.c`: discovery configs (sensors and the climate entity) and
  state payloads byte for byte; setpoints as Home Assistant sends them.
- `test/test_web.c`: the installation's encoding, room names, form bodies and
  HTTP Basic.
