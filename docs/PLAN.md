# Build plan — clean-room tado coordinator on CC1312 + ESP32

Status: **M0 works on air, M1 done, M2 passed on the ESP32-S3 (2026-12-01)
with the sensor and a valve, M3 setpoint and off/on on hardware**. This document is the agreed design and
sequencing. It supersedes ad-hoc notes; update it as decisions firm
up.

---

## 1. Goal

Replace the tado internet bridge for the radiator valves and wall thermostats of
one home, under fully local control, built from scratch, as one self-contained
device:

- **CC1312R1** as the radio / MAC / CSL real-time engine.
- An **ESP32-S3 gateway** running the tado protocol and the coordinator logic. It
  publishes device state (temperature, setpoint, battery, …) as **MQTT** events
  and takes commands (setpoint, pair window, …) over MQTT.
- **Home Assistant** picks the devices up through MQTT discovery. No container or
  always-on server is needed.

The Java program in `host/` is the **bench tool** for M-1 (CC1312 on USB to a
Mac). It is not deployed.

No tado cloud, no HomeKit, no device key extraction (we mint the network key as
the coordinator — see the README).

## 2. Guiding principles

1. **Two tiers, timing on-chip.** The CC1312 owns everything with a deadline;
   the ESP32 owns everything without one.
2. **Keep the CC1312 small and stable.** Its firmware is the hard part to
   update: remote reflash may not be possible on this board
   ([`WIRING.md`](WIRING.md)). The ESP32 updates over WiFi (OTA), so logic that
   will change (the tado resource model, MQTT, device handling) lives there.
3. **Reuse what is proven.** freedo's `tado/` package and `docs/PROTOCOL.md` as
   an executable spec + golden fixtures, and our own captures of real traffic.
4. **Risk first.** The project lives or dies on one question: does a device
   accept a network key *we* mint? Prove that (M-1) before building any stack,
   then confirm CSL timing (M0).
5. **Safety.** It controls heating. Keep a manual fallback, keep devices on their
   offline behaviour, keep the CC1312 bootloader unlocked, never lock fuses.

## 3. Topology and the constraints it forces

```
[valves / wall thermostat]
   |  868 MHz CSL  (hard real-time)
[CC1312]   PHY + MAC + CSL + CCM* sealing + keepalive autonomy
   |  UART 460800, host link (framed, CRC'd; docs/HOSTLINK.md)
[ESP32]    gateway: 6LoWPAN + CoAP + tado resources + device DB + MQTT + SNTP + OTA
   |  WiFi / LAN, MQTT (no TLS)
[MQTT broker]  e.g. Mosquitto (Home Assistant add-on)
   |
[Home Assistant]
```

The CC1312 and the ESP32 sit next to each other, wired by UART and powered
together. The only network hop is MQTT.

### 3.1 All real-time work lives on the CC1312
CSL timing cannot survive a UART round-trip through the ESP. Reference timings,
measured on our CC1312 against the commercial bridge (2026-11-17, 154 trains
and 286 ACKs; `firmware/README.md` "On air"):

- Enhanced-ACK starts **0.35-0.45 ms after the Data frame ends** (ours: 0.70 ms;
  the frame reaches our main loop 0.49 ms after its end and the ACK is posted
  by about 0.66 ms).
- Data frame **0.52 ms (broadcast) or a median 0.82 ms (unicast) after the last
  wake-up frame ends**. freedo's "9 to 24 ms after the last wake-up frame
  (median 12 ms)" is wrong; a train built on it wakes a device 16-24 ms early
  and the Data frame misses it.
- Wake-up trains, **3968 us frame step** (12.4 rendezvous units): rendezvous
  248->0 in 21 frames centred on the device's sample, or 3125->0 in 254 frames
  / 1.05 s. Only the coordinator sends trains; a broadcast goes behind the full
  train.
- A device's sample: Enhanced-ACK end minus its CSL phase x 320 us, then every
  1 s; stable within 0.3 ms over minutes.
- Pairing beacon answer: no wake-up train, 2.4-7.4 ms after the request.
- Retransmits: devices after 1.5-3.6 s, the coordinator after 2-6 s.

Enhanced-ACKs are **not secured** (a software FCS only, no MIC), so the ACK path
needs no crypto. The host link carries **only** non-time-critical application
messages (decoded frames up; CoAP/commands down).

### 3.2 Failure domains
Two things can go away while the valves must stay joined:

- **WiFi or the MQTT broker.** The ESP keeps running the network: it answers
  `time`, `auth/token` and device uplinks, and keeps its device state. Home
  Assistant loses control and readings until MQTT returns. Commands sent while
  disconnected are lost, not replayed (3.7).
- **The ESP itself** (OTA reboot, crash, watchdog reset: seconds). The CC1312
  keeps Enhanced-ACKing uplinks and broadcasting Router Advertisements, so the
  valves do not notice. The RA payload is pre-built by the ESP and cached on
  the CC1312, which only re-secures it with a fresh seq/counter. Zone traffic
  between devices (3.8) pauses, because the ESP relays it; the wall thermostat
  keeps the last heat demand it got for up to its 30-minute Max-Age, so a
  reboot of seconds goes unnoticed.

Known (freedo `PROTOCOL.md`, "Router advertisement"): a device that receives no
ICMPv6 Router Advertisement for about **20 minutes stops reporting** and floods
Router Solicitations; an advertisement brings it back within ~4 minutes. The
CC1312 broadcasts an RA every 200-600 s (behind a 254-frame wake-up train) and
answers Router Solicitations (not within 3 s of the last one).

Still open, to answer from freedo + observation before M4:

- `time` must be answered within 5 s of the request (the valve discards later
  answers), so it goes unanswered while the ESP reboots; does a missing answer
  matter in steady state?
- Downlink queue for sleeping devices: depth per device, entry expiry.

Persistence: both chips lose power together, so state lives on the ESP (NVS
flash): the network key, the frame-counter floor (3.5) and the device table. The
ESP sends them to the CC1312 with `CONFIG` after every CC1312 boot; the CC1312
keeps them in RAM only.

### 3.3 No transport encryption on the LAN
The UART is a wire on the bench, inside one enclosure, so the host link is not
encrypted. MQTT runs without TLS, with broker username and password.

Accepted risk: anyone who can sniff the LAN sees heating state and the MQTT
credentials, and with those could change setpoints. The **network key never
leaves the ESP** and is never published over MQTT. If the LAN is not trusted
later, ESP-IDF's MQTT client supports TLS; switching it on changes no topics.

### 3.4 Host link
The CC1312<->ESP protocol stays the framed v0 protocol of
[`HOSTLINK.md`](HOSTLINK.md): length-prefixed, CRC'd, sequence-numbered, with a
resync marker and request/reply retransmit. Over a direct UART this covers
resets of either side and line noise. Mirror freedo's `interface_module`
*semantics* (RX-up, timed-TX-down, key provisioning, pair-window control) so
freedo stays usable as an oracle.

### 3.5 One owner for MAC seq and frame counter
The CCM* nonce is `frame[0:13]` = FCF + MAC seq + destination EUI + 2 source
bytes; the application frame counter sits in the encrypted payload and is
**not** in the nonce. Devices accept lower counters (no anti-replay). So
nonce uniqueness rests on the 1-byte MAC seq, and retransmissions reuse the seq
with a new counter — nonce reuse is a property of the protocol, not something
we can engineer away. What we can keep clean is bookkeeping: the commercial
coordinator increments the counter once per frame with no reuse, and broadcasts
take "last unicast counter + 1".

Rule: **the CC1312 is the sole allocator of MAC seq and frame counter and the
sole encryptor** of outgoing link frames (it must originate beacons, RAs and
autonomy traffic anyway). The ESP reserves the counter in blocks: it stores a
floor N ahead in NVS and gives the CC1312 the old floor in `CONFIG` (freedo uses
4096). The ESP builds plaintext payloads and uses CCM* for **decryption /
validation only**.

### 3.6 Radio duty cycle
868.0-868.6 MHz is an ETSI EN 300 220 sub-band with a 1 % duty-cycle limit
without LBT+AFA (confirm the exact band rules), and freedo found LBT broke
delivery on air. 1 % = 36 s/hour of TX; a full 1.003 s wake-up train is ~1 s,
so long trains are a scarce budget shared across all devices. The firmware
enforces an **airtime limiter** and the ESP plans traffic against it (prefer
short trains for synchronised devices, batch writes).

### 3.7 MQTT interface
A first sketch; fixed in M2/M3. Home Assistant controls **rooms (zones, 3.8)**,
not single valves.

As built in M2 and M3 (`gateway/app/ha.c`): sensors, each published
(discovery, retained) once it has a value: per device temperature, humidity,
battery (V), signal and last seen; per zone temperature, setpoint and heating
demand, named after the room. Each room is also a climate entity (heat or
off, 5-25 C in 0.1 steps): its target, current temperature and action (heating or
idle) come from `tado/zone/<n>/state`, so what the device reported; a new
target goes to `tado/zone/<n>/setpoint/set`. `tado/gateway/pair/set` opens a
pair window, `tado/home/set` takes `home` or `away` (an Away switch on the
gateway's device), `tado/zone/<n>/mode/set` takes `heat` or `off`,
`tado/zone/<n>/preset/set` takes `boost` or `none` (the climate entity's
preset), and `tado/device/<serial>/lock/set` takes `ON` or `OFF` (a valve's
Child lock switch). A valve's device also has Status, Calibration and Problem
(its fault word and calibration, named as freedo names them). Empty and retained commands are ignored: an
old command again at every reconnect, or its clearing.

- **Discovery:** for each zone, a retained config message on
  `homeassistant/climate/tado_zone_<n>/config`: one climate entity per room.
  Each device also gets sensors (battery, signal, its own temperature, valve
  opening). Devices and zones appear at runtime, so discovery messages are
  published and removed as they come and go.
- **Zone state (retained):** `tado/zone/<n>/state`, JSON, e.g.
  `{"temperature": 20.4, "setpoint": 21.0, "demand": 35, "target": 21.5,
  "confirmed": false}`. The temperature is the zone's measure (3.8), and
  temperature, setpoint and demand are what the devices reported, never what
  was asked for. `target` is the gateway's own word (the room's setpoint, away
  temperature or boost), which the climate entity shows so its slider stays
  where it was set; `confirmed` says whether the device took it (no write
  pending and its report agrees). The climate entity carries `confirmed` and
  `reported_setpoint` as attributes (decided 2026-11-18). A room whose device has not
  confirmed for a set time (setup page, default 30 min, 0: never) gets
  `"stale": true` and its climate entity goes unavailable; a missed write
  normally heals within about 20 minutes, when the device reads its zone
  state again and gets the gateway's.
- **Device state (retained):** `tado/device/<serial>/state`, e.g.
  `{"temperature": 20.9, "battery": "ok", "rssi": -71, "last_seen": "…"}`;
  a valve's also `child_lock`, `status`, `problem` and `calibration`.
- **Commands (not retained):** `tado/zone/<n>/setpoint/set` with a number in °C.
  The gateway writes the zone's writer (3.8). Devices sleep between CSL
  wake-ups, so a write is queued, sent in the device's next window, and
  confirmed by the next report. A command that cannot be delivered within an
  expiry time is dropped and logged.
- **Gateway:** `tado/gateway/status` online/offline (MQTT last will),
  `tado/gateway/pair/set` opens a pair window, `tado/gateway/log` carries
  warnings and the CC1312 `LOG` lines.

Schedules and away mode stay in Home Assistant for now (automations writing
zone setpoints). Which tado features the gateway exposes beyond that is decided
after M3.

### 3.8 Zones (rooms) and the boiler
The devices regulate the rooms and the boiler themselves; the coordinator
**configures** that and **relays** the traffic between them. Everything here is
from freedo's `docs/PROTOCOL.md` (firmware reading plus one plant), not yet
from our own captures.

- **A zone is a document the coordinator serves**, `h/<home>/z/<n>/config`
  (about 300 bytes, sent block-wise): its kind (heating or hot water), its
  members, its **owner** (the measuring endpoint), the circuit it belongs to,
  and the controller gains. Each device learns its zone and role from tag
  `015e` in its own `d/config`.
- **The owner measures and decides.** In a room with a wall thermostat, the
  thermostat is the natural owner: its temperature is the room's temperature.
  In a room with only valves, one valve is elected. The owner runs a PI(D)
  controller on its temperature against the zone setpoint and publishes a heat
  demand (0-100 %). The other valves in the zone follow the owner's measure and
  demand, so two valves in one room open together on the thermostat's reading.
- **The boiler is the wall thermostat's job.** It is the heat source of the
  circuit: it observes each zone owner's demand, takes the maximum over the
  zones of its circuit, and drives the boiler. The coordinator never writes a
  boiler setpoint; it only binds each heating zone to the thermostat's circuit
  in the zone document, and can cap the flow temperature (M4). The
  thermostat also carries the hot water zone.
- **Devices do not talk directly.** Every device sleeps between CSL windows, so
  zone traffic (measures, demand, setpoint echoes) goes through the coordinator,
  which forwards each message byte for byte into the recipient's next window.
- **Setpoints go to one device per zone**, the zone's writer: the owner where
  there is one. The others take the new setpoint from its echo.
- **Gateway state:** a room table in NVS (zone number, name, kind, members,
  owner) and the joined devices. As in the tado app, a device is paired
  first and then put in a room on the setup page (3.9).
- **The owner is the room's controller**, chosen by default by what measures
  the room best: the wall thermostat if the room has one, else a wireless
  temperature sensor (`SENSOR.md`: it runs a zone as owner), else a valve.
  The setup page can pick another one (3.9).
- **Later option:** the coordinator as owner of a zone, regulating on a
  temperature sensor from Home Assistant. freedo does this; it adds a
  controller on the gateway.
- **Wanted, to test (M5): rooms that heat only while the boiler already
  runs.** No command sets a valve's opening directly; a valve opens from its
  zone's demand. Two ways to keep a room's demand away from the boiler, both
  untested on any device:
  1. Leave the zone out of the boiler circuit (no tag `6060` in its zone
     document). Its valves still regulate to their setpoint, but freedo reads
     the thermostat firmware as sending such a zone's demand to a circuit
     nobody serves.
  2. The coordinator as zone owner (above), sending the valves one demand and
     the thermostat 0 %.

  The gateway sees whether the boiler runs from the thermostat's reports
  (`c/1/act`, `hvac/mon`), so it can also open such rooms only then.

Consequence: the wall thermostat matters for every room, because the boiler
only fires on its demand. Its pairing is not verified anywhere yet (M-1 check
before M4).

### 3.9 Setup page
Rooms are configured on a small web page that the ESP serves (ESP-IDF HTTP
server, one static page plus a JSON API, password-protected, no TLS — as 3.3).
Home Assistant stays the place for daily use (temperatures, setpoints,
schedules); it cannot offer a decent form for this.

- **Pair first, then assign a room**, as in the tado app. Add device opens a
  pair window; the device that joins is listed under **No room**. Until it
  has a room its `GET d/<serial>/config` goes unanswered, and it asks again
  about once a minute: the sensor did exactly this after its first join
  (`SENSOR.md`), and took the config the first time one was served. Putting
  it in a room makes the gateway answer, so the device picks up its room
  within a minute and nothing is written to it.
- Rooms: create, rename, delete (its devices go back to No room); move
  devices between rooms; the room's controller (its owner, 3.8): the
  thermostat or sensor by default, any member on request; the zone options
  of 3.8.
- Devices: list with status, battery and last seen, and whether one is
  waiting for a room.
- Moving a device that already holds a room's config takes a config write or
  `POST d/reboot` to reach it, and rewriting a valve's `d/config` makes it
  home its motor (a full stroke, battery): such changes are applied
  explicitly (edit, then apply), not per click. Not built yet (M4); until
  then a move reaches a device at its next config read.

**Built first (M2, 2026-11-18):** Add device, rooms (create, rename,
delete), putting a device in a room or back to No room, and the device list.
One device per room until M4 brings members, so that device is the
controller; choosing one comes with members.

**Fallback if the ESP runs out of room** (flash, heap, or CPU next to the
protocol work; measured at M4): move the setup page off the ESP, either into a
custom Home Assistant integration (freedo's route) or a small container on the
LAN that talks to the gateway's JSON API. The gateway keeps the room table
either way.

## 4. Components

### 4.1 CC1312 firmware — the MAC engine (C)
- Base: raw TI driverlib + NoRTOS RF driver (no Contiki/TI-15.4 netstack) — the
  right level for tight RF-core control. TX and RX both written here.
- PHY: TX + RX on the RF core via `CMD_PROP_TX` / `CMD_PROP_RX`, RAT-timed (4 MHz
  radio timer). PHY params, from freedo's working CC1101 register set
  (`cc1101/cc1101.go`): ~868.3 MHz (freedo: channel 26 = 868.324 MHz),
  50 kbps 2-GFSK, 25 kHz deviation, sync word `0xD391` on air, **1-byte length
  field**, no whitening, CC1101-style hardware CRC-16.
- MAC: 802.15.4-2015 framing, seq + frame counters (3.5), dedup, Enhanced-ACK
  (unsecured, 29 bytes with CSL IE and software FCS, 0-1 ms after RX ends),
  Enhanced Beacon answer to Beacon Requests (2.4-7.4 ms, no train).
- CSL: wake-up rendezvous trains; timed TX into each device's wake window.
- Crypto: AES-CCM* (MIC-32, L=2, B0 flags 0x49, nonce = MAC[0:13], aad =
  MAC[0:16]), on the hardware AES engine. Keys come from the ESP in `CONFIG`
  and are held in RAM.
- Autonomy: Enhanced-ACKs and the RA keepalive while the ESP is away (3.2);
  airtime limiter (3.6).
- Host link: the framed protocol (3.4) over UART.

### 4.2 ESP32 gateway — the brain (C, ESP-IDF)
- Host link client over UART1 at 460800 baud; resets the CC1312 through its
  `RESET_N` (wiring: [`WIRING.md`](WIRING.md)).
- 6LoWPAN, CoAP (CON/ACK, block-wise where the devices use it), CCM*
  **decrypt/validate only** (3.5). The portable C core of `firmware/src`
  (`crc`, `ccm`, `mac`) is shared, not rewritten.
- The tado resource model: `d/pair`, `auth/token`, `time`,
  `d/<serial>/config`, zone documents and zone reads, device reports and
  setpoint writes, and relaying zone traffic between devices (3.8).
- Coordinator logic: pair window, **network-key generation** (hardware RNG),
  device table and counter floor in NVS, per-device downlink queue,
  airtime-aware scheduling (3.6).
- SNTP for wall-clock time (`time` answers).
- MQTT client (ESP-IDF `esp-mqtt`) with Home Assistant discovery (3.7).
- Setup page and JSON API (3.9).
- OTA updates over WiFi. Updating the CC1312 from the ESP (the ESP speaking
  the ROM bootloader protocol itself) is optional and depends on the wiring
  check in [`WIRING.md`](WIRING.md); otherwise the CC1312 is reflashed by hand
  over USB.
- Why ESP-IDF and not ESPHome: devices join at runtime, while ESPHome defines
  its entities at compile time; the protocol code is C either way, and plain
  ESP-IDF keeps it testable on the Mac.

### 4.3 Java bench tool (`host/`)
- Runs M-1 on a Mac with the CC1312 on USB: pair window, `d/pair` with our
  key, `auth/token`, `time`, a host-link capture file and CC1312 stats.
- Its tested CoAP / 6LoWPAN / join code is the reference for the C port on the
  ESP. Not extended beyond M-1, and not deployed.

## 5. Milestones (each is a go/no-go gate)

M1 needs no radio and runs **in parallel** with M-1/M0 from day one.

### M-1 — Prove the thesis: a valve joins with *our* key  *(start first)*
Replicate freedo's on-air join on **one valve**, following the frame-by-frame
spec in [`JOIN.md`](JOIN.md) steps 1-7: button long-press (~2 min
commissioning window), answer its Enhanced Beacon Request (2.4-7.4 ms, no
train), answer its Router Solicitation with the doubled Router Advertisement,
send `d/pair` with our own tag-`0x12` network key behind a full 254-frame
wake-up train, and see the valve answer `2.04` under the new key. CC1312 on
USB, driven by the Java bench tool; this is a thesis test, not a stack.

Firmware needed: RX + TX on the PHY, CCM*, the on-chip beacon answer, and
full-length wake-up trains. Not needed: the 0-1 ms Enhanced-ACK (a missed ACK
only makes the valve retransmit its `2.04`) and anchored short trains.

Evidence so far: freedo reports this working on air for one valve (it can only
send `0x12`, having no cloud KEK). The genuine bridge has only ever been seen
sending `0x07`. Wall-thermostat pairing is **not** verified anywhere — repeat
M-1 for a wall thermostat before M4 depends on it.

**Gate:** if a valve will not adopt a `0x12` key, the project's premise fails;
stop and reassess.

### M0 — Tight CSL timing  *(firmware-only)*
**Works on air (2026-11-17)** with the wireless temperature sensor: Enhanced ACKs
taken (no MAC retries), anchored short trains 9/9. Not measured: the ACK's
on-air start (we know when it is posted, not when the RF core starts it), the
correctness of our CSL phase (a free-running counter, like the bridge's), and
the train jitter (delivery inside a +/-40 ms guard proves no +/-100 us figure).

The timing M-1 could skip:
1. Generate a valid (unsecured) Enhanced-ACK starting 0-1 ms after an RX ends,
   with a correct CSL IE; measure the real gap on our own captures.
2. Track each device's CSL phase from its Enhanced-ACKs and land a 21-frame
   (79 ms) short train + Data frame in its window, at < +/-100 us jitter.

**Gate:** all timing is on-chip by design (3.1). freedo's bridge firmware meets
these windows (ESP32 + CC1101), so this is expected to pass; if it does not,
reconsider an ESP32+CC1101 radio (freedo's path).

### M1 — Gateway protocol core  *(no radio; parallel)*
**Done (2026-11-18)**, in [`gateway/core`](../gateway/README.md): every datagram
and document byte for byte against freedo's and the Java host's builders;
freedo's 370 captured frames and all our host-link captures (1082 `RX`, 887
CoAP, 179 ICMPv6, fragments, 435 reports) parse with nothing rejected; the
host-link client tested against the CC1312 firmware itself. Deliberate
departures from the Java host: one always-on session that serves and pairs on
command (Java has a join run and a serve run); FNV-1a 64 for the ETag and the
session id (the Java host follows); after a failed pair window the Router
Advertisement goes once, under the network key.

The ESP gateway's protocol code in C (6LoWPAN, CoAP, tado resources, report
decoding), built and tested on the Mac like `firmware/`'s `make test`. Replay
freedo `testdata` + our own captures through it and match freedo's parsing.
freedo is an oracle, not ground truth: a mismatch is investigated against raw
captures, not auto-fixed to match.

### M2 — First join, end to end, on the ESP
CC1312 wired to the ESP32 (UART + reset). The full [`JOIN.md`](JOIN.md)
sequence, steps 1-12, driven by the gateway — `d/pair` with an ESP-generated
network key, then `auth/token`, RA, `time`, `d/<serial>/config` — until the
device reports temperature and the reading appears on MQTT and in Home
Assistant.

**Gate:** a valve joins the gateway and its temperature shows up in Home
Assistant.

**Passed on hardware (2026-12-01):** the sensor, factory-reset, paired to the
ESP's own key, took a room on the setup page, and its temperature, humidity
and battery show in Home Assistant. A valve (a VA02) did the same the
same day; it read its child lock (`d/<serial>/lock`) after its config and went
no further until the gateway served it (`0290=00`), then read its zone and
confirmed 18 C. It calibrated only once the gateway wrote it its
configuration (`PUT d/config`, the valve's document with interface module 112,
closed by `015a`), as the bridge does after pairing: its wrench went off and
`d/<serial>/mnt` reported `01fa=2`. The gateway now writes it when a valve is
put in a room. Its
`2.04` to `d/pair` never reached the gateway, while it went on under our key:
the gateway now counts any frame from the joiner under our key as the join
(`JOIN.md` step 7).

**Built (2026-11-18):** the gateway application in
[`gateway/app`](../gateway/README.md) and its ESP-IDF build for the ESP32-S3 in
`gateway/esp` (builds with ESP-IDF v6.1.1). On the Mac, against the CC1312
firmware itself: configuring the CC1312 and configuring it again after it
rebooted, frame counters in reserved blocks, the kept carrier, pairing a
device and then putting it in a room on the setup page (3.9), and a device
report out as Home Assistant MQTT messages. The first hardware test pairs the
sensor again, to the ESP's own key, and assigns it a room on the page.

### M3 — Control writes
One zone with one valve: a setpoint from Home Assistant over MQTT reaches the
valve in its CSL window and is confirmed by its next report. Then boost and
home/away.

**Setpoint built (2026-11-18), on hardware (2026-12-01):** the room keeps its
setpoint (in flash, the one copy; the session asks for it), and a new one, from
the climate entity or the setup page, goes to the room's device as `PUT
z/s?id=<n>` on its channel sample, repeated until it is ACKed (`2.04`, or
`2.05` as a VA01 answers, freedo `PROTOCOL.md`). That write also ends an
overlay set on the device. One write per zone waits on the CC1312 at a time:
a burst of changes (a slider, an automation) costs the device one wake-up,
with the newest value; the same value again wakes it only to end an overlay.
A setpoint is saved to flash 30 s after the last change. The device's echo of the zone state is what Home
Assistant shows. Tested on the Mac through the CC1312 firmware; the sensor
took the same write on air (`SENSOR.md`). **On the ESP (2026-12-01):** 18 to
19 C from Home Assistant, ACKed about 1.2 s later, echoed with `6200=1900`,
shown as confirmed.

**Off (2026-12-01), on hardware:** the room's own setting, kept in flash
(a flags byte after the room's name, so older saves still read): the device
gets `61e0=0` and no `6200`, home or away, the shape freedo writes for a
program block that is off (`tools/golden` `zone.home_off`). No capture holds
it at home; the sensor took it and echoed `61e0=0`, still listing its last
`6200`. Off ends a boost (the write carries `6440` as a cancel), refuses a
new one, and keeps a setpoint set meanwhile for when it is on again; on is a
plain program write, as a setpoint change is. Home Assistant's climate
entity has the modes `off` and `heat`.

**Boost and home/away built (2026-11-18), not yet on hardware**, in the
shapes freedo writes (`tools/golden` checks our blocks against freedo's
builders byte for byte):
- Home and away is one state of the whole home (`6160`), from the Away switch
  in Home Assistant (`tado/home/set`) or the page. In away each room follows
  its away temperature (`61e0=1 6200`), or is off (`61e0=0`, no `6200`) when
  it has none. The switch restates every room; a write that moves a room's
  target carries `6440=0001`, and an overlay running in a room is kept.
- Boost is the room's climate preset: a timer overlay (`6240=3`) at 25 C for
  30 minutes, kept by the gateway, then the return to the program without
  `6440`; a cancel carries `6440`. A setpoint change also ends an overlay, as
  a cancel.
- A setpoint set while away (Home Assistant or the page) is held over the
  away temperature as a manual overlay (`6240=2`) until changed, as the tado
  app does; the home setpoint stays (decided 2026-11-18, to revisit if it
  feels wrong in use).
- Not covered by any capture: an overlay set while away, and how a VA02
  answers a boost.

### M3.5 — Outages
Prove the failure domains of 3.2 on a joined valve: WiFi and broker drops, an
ESP OTA update and an ESP reset while the valve stays joined, and the ESP
resetting a hung CC1312. Settle remote CC1312 updates (wiring check in
[`WIRING.md`](WIRING.md)) or document the manual route.

- **Built (2026-12-04):** the gateway PINGs a CC1312 it has not heard for
  30 s, or at once after a request it left unanswered, and pulses its reset
  line after 5 s of silence, then after 10, 20 ... up to every 5 min (an
  unpowered XDS110 on its JTAG header held it in reset that morning). A
  task watchdog restarts the ESP when the gateway task is stuck for 60 s.
  An ESP restart of its own (update, crash, watchdog) no longer resets the
  CC1312: it takes CONFIG again while running.
- **Firmware over WiFi (2026-12-04), on the plant:** POST `/api/firmware`
  or the setup page, rollback in the bootloader (one USB flash for it). Two
  updates (1.1 MB, 5 s each): the ESP restarted on its own, the CC1312 kept
  running (configured 3 s after the restart), all three devices kept
  reporting and the rooms stayed confirmed; each build was kept after 30 s;
  an update while the new build was not kept yet got 409, a junk upload 400.
- **Still to do:** see a reset of the CC1312 on the plant (hold the radio
  board's RESET for 30 s: "radio not ready", then back on release); a
  build that fails rolling back; WiFi and broker drops; remote CC1312
  updates.

### M4 — Rooms, boiler, scale
The wall thermostat (after its M-1 check). One room with the thermostat and two
valves: the valves follow the thermostat's measure, and a zone's demand fires
the boiler through the thermostat (3.8). The setup page (3.9), and a check of
the ESP's flash, heap and CPU headroom. Then all rooms, hot water,
persistence across power loss (3.2), frame-counter floor across reboots (3.5),
airtime budget under realistic load (3.6).

**Rooms with several devices (2026-12-01), on hardware:** up to four devices
per room; the best measuring one owns it (wall thermostat, sensor, valve) with
role `0x0d`, the others follow with `0x05`; the zone document lists them all.
The gateway forwards the zone plane between them as the bridge does: a
datagram a device addresses to a peer (`aaaa::<peer>`, context-based IPHC) goes
to that peer unchanged on its sample (freedo's 64 relayed hops of
`frames_69ec` rebuilt byte for byte). Devices also send the copy meant for
the cloud to the bridge they knew (`f9e3…`, kept across a factory reset):
that stays the coordinator's. With the sensor as owner and the valve as member
of one room: the valve read the sensor's state and measure through the
gateway, took the setpoint from the sensor's relayed echo (once the sensor had
read the new zone document: hourly, or at a restart) and, at 19 C, showed the
sensor's 20.25 C as the room's and 0 % demand while its own reading was
18.15 C.

**Where a device sends its zone traffic (2026-12-01/02, sensor and valve).**
A device keeps a list of targets for its zone-plane pushes (`z/s?lid=N`,
`z/p?lid=N`):
- the peers of its zone document: replaced when the device reloads its zone
  peers, which it does on a write of its config (`PUT d/config`, valve and
  sensor both answer `2.04` and reread both documents) or on a changed
  `d/config` (`2.05`); an unchanged one (`2.03`) keeps the old peers, across a
  restart too. The bench capture of 2026-11-17 shows a tado valve dropping
  out right after a `2.05`; here a stale member was dropped at once after a
  config write. The gateway now writes the config to every valve and sensor
  of the rooms a device moves between.
- a heat source named in the zone document (circuit and heat source): tried
  for one night with the gateway as zone 1's heat source; the sensor then also
  sent its `z/s` to us, not its `z/p`. Reverted: not verified behaviour.
- **the commercial bridge** (`f9e3…`), for both `z/s` and `z/p`: in neither
  document, and kept across a restart, a factory reset (sensor by its menu,
  valve by its button), config writes and new zone documents. Its origin is
  not known. The copy reaches the gateway anyway (the frame is addressed to us
  at the MAC level), which answers it as the bridge did; so it stays the
  coordinator's and is never forwarded or dropped. Refusing it changes
  nothing (2026-12-01, sensor and valve, one build each, values still taken):
  answered `4.04` for 30 minutes, then a CoAP RST for 7 minutes and across a
  remote restart, both devices kept pushing `z/p` and `z/s` to it at their
  usual pace, with no retransmissions, and went on after the restart. So the
  gateway answers it `2.04`, as the bridge did. The room temperature does not
  depend on it: the owner also sends it in `d/<serial>/sen`.

The gateway also answers a device's Echo Request and its Neighbor Solicitation
for our address, as the bridge does (freedo `icmp.go`); after a restart the
sensor sent us an Echo Request. And it can restart a device (`d/reboot`).

**The wall thermostat's interface module id** (tag `015d`), from freedo issue
#37 and freedo `PROTOCOL.md` ("interface module", at `2f9b7fa`, from a static
reading of the RU02 firmware, not confirmed on air). The id selects the
boiler interface image the thermostat runs. It lives only in the
thermostat's memory, only `d/config` writes it, and the thermostat does not
detect the bus; the tado bridge never touches it, the cloud builds it into
the document. Every `d/config` `2.05` erases the config store before it
takes the body, so a body without `015d` deletes the id. A factory reset
writes 0, and the thermostat then never drives the boiler; 200 (no module),
202 (the stub), 112 (the valves' value) and `7fff` stop it as well. Our
plant is a **Vaillant ecoTEC plus on eBUS**, the same as the issue's, where
the id is **80 (`ebus_a`)** (83 is the other `ebus_a` image; 1, 5, 6, 7, 9
are relay modules).
- How a device leaves tado is not settled: the pairing reset (button or menu)
  did not make the sensor leave (it kept its old key, `SENSOR.md`); a factory
  reset on the device did, and on the thermostat a factory reset wipes the
  id. Use the pairing reset; a factory reset is recoverable by setting 80 on
  the setup page. Keep the tado bridge until the boiler runs from the
  gateway: re-running tado's installation assistant restored the id in the
  issue.
- The thermostat has an installer menu of its own (tado installer manual for
  the wired Smart Thermostat V3+, step 5: Config Menu ID, factory default
  Relay R01, Vaillant eBus D07 or D05). It does not open while the
  thermostat is offline and does with the tado bridge back (2026-12-02: ours
  reads D07): a cloud round trip, so no way to set or read the id here. Hot
  water control is not used on our plant: no hot water zone. How its ids map to `015d` is not known.
- The gateway (built 2026-12-02): a `d/config` GET with an ETag (block 0)
  from a thermostat whose id it does not hold gets `2.03` with that ETag and
  the request's Block2, as freedo's `validAnswer`: the store and id stay,
  and the report gate opens. A GET with no ETag gets the document without
  `015d` (it holds no store worth keeping). The id is learned from
  `hvac/codes` only while none is held, kept in flash and served; a report of
  another id is kept out and the thermostat asked to read its config again,
  at most every 10 min. Set by hand on the setup page or `POST
  /api/devices/<eui>` `module=<id>` (`current=<held>` to replace one); 0,
  200, 202, 112, `7fff` and unknown ids are refused.
- In Home Assistant the thermostat's Boiler interface shows the id held, or
  "not set"; 10 minutes after it became known with none, Boiler problem
  turns on and the log names the setup page.
- **Run on our plant (2026-12-02):** the RU02 joined after a battery reseat
  with the pair window open (the pairing reset menu alone did not), asked
  for `d/config` with the cloud's ETag and got `2.03`, then reported
  `015d`=80 itself in `hvac/codes` once back on its dock (D07 is 80); the
  gateway learned it, the thermostat read our document and the boiler ran
  on Living room's demand: flow setpoint 66 C, then 63.5 and 58 C as the
  demand fell, burner off and setpoint 0 when the room was switched off.
  Before our document it asked for the cloud home's `z/N/config` and pushed
  to a tado device not on our network (`37486a…`); after it, only a few
  `z/s` GETs to that device, thinning out.
- Answer a thermostat's `d/config` before it has a room: it holds back every
  report after `d/config`, `hvac/codes` included, until that is answered.
- Serve the thermostat's shape of the document: no `021a`, no `0149`, `0158`
  `0000`. Built and checked byte for byte against freedo's emulator
  (`tado_device_document`, `golden/vectors.txt` `thermostat.*`), with the
  valve's shape, freedo's table of valid ids (`tado_thermostat_module_ok`),
  and the zone document of a heating zone on the thermostat's circuit
  (`tado_zone_document`: `8200`, the heat source in `8000`, `6060`).
- **Built (2026-12-02), not yet run on a thermostat:** the heat source (the
  first `RU...` joined) in every zone document with circuit 1, its roles
  (`0x02`, `0x03`, owner bit) and document shape, its document even in no
  room, `015d` learned from `hvac/codes`, kept in flash and served only when
  it drives a boiler, the re-read trigger instead of a config write, `c/<N>/config`
  answered `2.05` (no flow limit) and a schedule `2.03`, its zone traffic
  forwarded, and the boiler values in Home Assistant (burner, heating,
  modulation, flow, return, outside, flow setpoint, hot water, flame current,
  demand, boiler code, module). Checked byte for byte against freedo's
  emulator (`golden/vectors.txt` `member.*`, `config.reread`). The move
  itself: `JOIN.md` "Moving the wall thermostat".
- Hot water is not needed for our plant and stays out of the gateway for
  now; the zone document already builds a hot-water zone (checked against
  freedo), so it is mostly gateway work for whoever wants it later. Open: in
  freedo's example the thermostat owns its hot-water zone (role `0d`); does
  it need that zone when hot water control is not used?

**The boiler in Home Assistant**, from freedo `PROTOCOL.md` ("Flow limit",
"Boiler link tags", "Boiler energy"). There is no boiler PID to tune: the
thermostat picks the control setpoint and fires the burner; the boiler's own
settings (heating curve, pump, anti-cycling) stay on its menu.
- Decode the thermostat's boiler reports and publish them as sensors (today
  the gateway drops every `hvac/*` report). `hvac/mon`: burner `0457` (0/1),
  modulation `0452` (%), flame current `0458` (0.1 uA), control setpoint
  `0450`, `044c` (a temperature, 39 to 46 C during a burn; freedo has not
  resolved it), hot water temperature `045a`, its setpoint `045b`.
  `hvac/config`: storage tank or instantaneous (`046c`/`046d`), the hot water
  setpoint maximum `0471`, the flow limit read back `046f`. `c/<N>/act`: the
  circuit's demand (`2090`).
- Reports carry only changed values: 4 to 48 s apart while the burner runs,
  none between burns, the modulation alone up to 120 s unreported. Keep the
  last value of each; an energy estimate (as freedo's) needs the boiler's
  output entered by hand (no tag carries the capacity) and cannot tell
  heating from hot water.
- On our Vaillant over eBUS (2026-12-02 burn): the diagnostic in `0460` is the
  boiler's status code, S.08 anti-cycling, S.02 pump pre-run, S.04 burner
  on, S.05 and S.07 after the burn (Home Assistant: Boiler status `S.xx`).
  `0458` reads 80 to 96 with the burner off and 18 to 24 during the burn:
  not a flame current as named, shown raw ("Flame signal (raw)") until
  known. No `0452` modulation or `2090` heat active came. `044c` rose 48 to
  54 C during the burn (flow, likely), `044d` return.
- Faults: `hvac/codes` tag `0460`, one TLV per code, a big-endian u32 of 1 to
  4 bytes. High half `ffff`: a diagnostic code in the low half; `ff00`: a
  fault with an unknown code; else a fault with its code in the high half; 0
  or more than 4 bytes: a fault, code unknown. A problem sensor in Home
  Assistant with the code, and the code in `tado/gateway/log`.
- Burner starts and hours (`hvac/maint` `0464`-`0468`) were unsupported on
  freedo's boiler; publish them only when reported.
- freedo's tag names come from OpenTherm (the thermostat reads OT ids). Our
  plant is eBUS: freedo #37 shows the values arrive (flow 55.5, return 49,
  control setpoint 68, outside 6.25 C on the same Vaillant), but which tag
  carries flow and which return is to be read from our own capture before
  naming the sensors.
- **Flow limit** on the setup page: tag `2040` in `h/<home>/c/<N>/config`,
  whole degrees, 30 to 75 C as freedo allows; the thermostat passes it to
  the boiler as its maximum flow temperature (OT MaxTSet), otherwise caps at
  what the boiler offers or 70 C. Check it against the `046f` read-back. A
  lower cap keeps the return low and the boiler condensing. **Built
  (2026-12-02), not yet on hardware:** Settings "Flow limit" (0: none, the
  bare `2.05` as before), kept in flash, served in `c/1/config` under its own
  ETag; it also moves the thermostat's `d/config` ETag (not its document), as
  freedo's `flowETagInput`, since the thermostat reads `c/1/config` only
  after a changed `d/config`, and a change asks the thermostat to read again.
  `046f` shows as Flow limit in Home Assistant: with none served our boiler
  reported 66 C, and the flow setpoint went to 66 C in the first burn. Not
  known: whether the eBUS driver applies a lower `2040` as OpenTherm does.
- **Room controller gains** (`6080` Kp, `60a0` Ki, `60c0` Kd in the zone
  document; today fixed at 1000, 500, 1500): per room under an advanced
  setting, with our own bounds, since the valve takes any value unclamped.
  A change is a new zone document (new ETag), which the devices read within
  the hour. The thermostat reads them only with zone control (`6400`) on.
  **Built (2026-12-04), not yet run on the plant:** Tuning on the setup page
  and `/api/rooms/<n>/options`, Kp 100-5000, Ki 0-2000, Kd 0-7500, with the
  open-window detection (`60e0`) and time (`62c0`, 5-60 min), kept in flash.
  To see: a valve's `GET z/<n>/config` 2.05 within the hour after a change.

### M5 — Home Assistant polish  *(optional / later)*
Pairing and device removal from Home Assistant, more device features (battery,
window state, child lock), hot water (a room type, its Home Assistant entity,
the thermostat's hot-water role), and
rooms that heat only while the boiler runs (3.8).
- **Device features (2026-12-04).** The child lock (a switch) and the
  battery voltage were there. Built, not yet run on the plant:
  - Battery level (%) and Battery low per device, as freedo rates them
    (`docs/API.md`, `low_battery_cell_mv`), with 3 cells for the sensor
    (ours reports 4.07 V).
  - The open window: until now a valve's `PUT z/<n>/ow` got its 2.05 and
    nothing else, so a detected window never stopped the room. The gateway
    now holds the zone (`62e0=1` to the owner, no `6440`, an overlay kept)
    for the window time plus 5 s, as the bridge did (freedo PROTOCOL.md
    "z/ow"), or until the member's `DELETE`. Home Assistant can open and
    close it too (`tado/zone/<n>/window/set`), for a window contact. Each
    room has a Window binary sensor and a Close window button. To see on the
    plant: cold air on the valve head (a drop of 0.3 C within a few
    reports), its `PUT ow`, the write, and the valve closing.
- **The week from Home Assistant: tried, then dropped (2026-12-04/05).** A
  blueprint turned a Schedule helper (temperatures as each block's
  Additional data) into the gateway's text form and sent it per room. It
  worked on the plant (Bedroom): the gateway took a 12-block week and echoed
  it 2 s after the send. Two things learned:
  - A helper edit fires `state_changed` only when it moves the helper's next
    event; another day's edit only reports the same state
    (`state_reported`), which an event trigger may not listen to. So such an
    edit waited for an hourly catch-up.
  - A device is given a room's week only in Auto; a room that is off or
    away gets one block all week, so its devices re-read nothing when the
    week changes.
  The helper's editor was not liked, so the setup page shows in Home
  Assistant instead (an app with ingress, below). Kept from it: 12 blocks a
  day, the echo of every `schedule/set` (also an unchanged week), and the
  week's source (`source/set`, now any name), which makes the page's editor
  read-only for whatever sends the week over MQTT.
  - Still to see on the plant: a device reading a week of several Block2
    blocks to the end (12 blocks on seven different days is about 870
    bytes; so far only a 128-byte week was seen). It needs a room in Auto.
- **The setup page in Home Assistant (2026-12-05).** `homeassistant/
  tado_gateway` is an app (`repository.yaml` makes this repository its
  store): nginx on the ingress port, so the page shows as a sidebar panel
  behind Home Assistant's login and remote access, the gateway itself not
  exposed. It adds the gateway's login, passes on only the headers the
  gateway reads (its server takes 1 KB of them), and the page calls its API
  by relative paths so it works under the ingress prefix. freedo moved to
  `.reference/`, since the app store lists every app in a repository's
  submodules but skips dot folders.
- **Schedules in the gateway: built (2026-12-02), run on hardware.** The
  gateway is the scheduler (Auto mode on the room's climate entity), so a
  room keeps its program without Home Assistant; the week editor is on the
  setup page; MQTT `schedule`/`schedule/set` and the HTTP API carry the same
  text form, for a Home Assistant integration later. On Living room a
  16 / 17 / 16 C week changed block at 16:24 and 16:27 local, each written
  and confirmed by the wall thermostat on the minute.
- **The devices' own week: built (2026-12-02); the thermostat reads it.**
  Every device's `d/config` carries `02b3`=1 and the home's offset from UTC
  (`02b2`, recomputed each minute, so DST moves it; the thermostat is asked
  to read it, the others take it at their hourly read). The gateway serves
  `h/<home>/z/<N>/sched` and `d/<serial>/sched` (freedo's nanopb week, one
  program per set of equal days, an off block 5 C and not on, checked
  against freedo's encoder), and asks a device to read it again (empty `POST
  d/sched`) 30 s after the week moves, and once after the first config read
  since the gateway started. The week is what the room does now: in Auto its
  schedule, else all week its setpoint, its away temperature while away, or
  off (the user's choice, 2026-12-02). After 25 minutes without answers a
  device should run it. On the plant (2026-12-02): after the flash the
  thermostat was asked to read its config (the new `02b2`), read its zone
  configs and then `GET h/<home>/z/3/sched` on its own, 16 s later, so a
  `02b3` taken at runtime turns the program on without a restart; our `POST
  d/sched` got its 2.05. Later that night both devices answered the trigger
  with a `GET .../sched` within a second: the thermostat at once, the valve
  right after its first hourly config read since the gateway started (the
  whole week in one 128-byte block). Still to see: the sensor's read, and
  the gateway off for 30+ minutes across a block change. Set up 2026-12-02
  for the night: Bedroom (the valve) in Auto, off with 21 C from 06:00 to
  09:00, the other rooms off so the thermostat's week keeps the boiler off.
  The gateway stayed up that night and ran the 06:00 block itself (valve
  open, boiler asked). Unplugged on 2026-12-03 at 06:40 with the valve at
  21 C; at 20:48, still unplugged, the valve showed "Home" and off: it left
  the gateway's last 21 C at its own 09:00 block. On 2026-12-04, the
  gateway still unplugged, it was at 21 C in the 06:00 block: the valve
  runs the room's week on its own. Still to see: the sensor's read, and
  the thermostat running its week (and the boiler) offline.
- **Virtual devices** (asked 2026-12-02; plan 2026-12-05): any Home
  Assistant temperature sensor as a room's measure, in place of a tado
  sensor. The gateway owns such a room itself, as freedo's "coordinator as
  zone owner" does (freedo `tado/zone_owner.go`, `internal/daemon/zone_owner.go`,
  `docs/PROTOCOL.md` "z<N>"; run on one freedo plant, six rooms for three
  days, a wall thermostat among the members).
  - **Phase A, gateway only (nothing on air):**
    - The valve's controller ported (freedo `tado/zone_pid.go`):
      `Kp*(SP-T)/2000 + Ki*integ/30000 - Kd*(T-Tref)/2000` in centi-degrees,
      clamped to 0-100 %, the integrator summing the error once a step
      within 0..3000000/Ki, Tref the temperature 10 minutes back, stepped
      once a minute (the step is part of the gain). It resets on a change of
      gains, of its temperature's source, and with no target (off, an open
      window, away off). It runs for every room, its demand shown beside the
      device's own, so the port can be compared with the valve on the plant.
    - The temperature in: `tado/zone/<n>/temperature/set` (degrees C, or
      `none`), fresh for 30 minutes; the sender sends it again every few
      minutes, as the gateway takes no retained command. A room measured by
      the gateway uses it while fresh, else its device's temperature, else
      none (demand 0).
    - The room's choice, "measured by the gateway", kept in flash, off by
      default; only zones 1-99 (the thermostat's path field holds `z<N>`
      with two digits at most).
  - **Phase B, on air, all at once for a room so measured:** the zone
    document names the gateway as owner (`63a0` `<gw>/z/s`) and measuring
    endpoint (`6040` `<gw>/z<N>`), no member elected (all `015e` 0x05); the
    thermostat's `d/config` ETag moves with every zone's measuring endpoint,
    and it gets the re-read trigger; the gateway serves `z<N>`, `z/p?lid=N`
    and `z/s?lid=N` (Content-Format 42, Max-Age 1800) with Observe and
    notifications (NON 2.05 under the observer's token, the sequence always
    rising, on a change and at least every 10 minutes), keeps the
    registrations across a restart, pushes `PUT z/p?lid=N` (`4060`, `40a0`,
    `0135`, empty token) to every member once a minute, and writes zone
    changes to every member. Partial is unsafe: the thermostat (the heat
    source) observes the measure of any room the gateway owns; freedo saw it
    hold 100 % for 25 minutes after an answer without Observe, and an
    elected valve fire the boiler at 100 %. Before the plant: freedo's wire
    details read first-hand, a log that does not reset the gateway, the way
    back (owner to device) tested on the host, and a room chosen with the
    user (a valve-only room first; a sensor in such a room is untried
    anywhere).
    **Built (2026-12-08), not yet on air:** a room's "Drive it" (room
    settings, `drive=1` on `/api/rooms/N/measure`; off by default, only for
    a room the gateway measures, kept in flash) makes the gateway its owner:
    the zone document as above, roles without the elected bit (the
    thermostat's ETag also moves with each owned zone), `z<N>`, `z/p?lid=N`
    and the legacy `z/p` served with Observe (ACK 2.05, Observe, Max-Age
    1800; nothing before a measure exists, never a plain 2.05 to a
    registration), NON notifications on a change and every 10 minutes, a
    `PUT z/p?lid=N` to each member every minute, the zone's state written to
    every member, the observers kept in NVS (`obs`) with a sequence mark 256
    ahead. The room's demand in Home Assistant is the controller's. In a
    driven room the zone temperature a member reports (4060) is never used:
    it is the gateway's own measure read back. The way back (Drive it off)
    restores freedo's documents byte for byte (host test). The user chose
    the Living room first, the one with the wall thermostat as a member: a
    thermostat as a plain member (0x03, no elected bit) of an owned zone is
    untried anywhere; whether its dial still sets the room is unknown. A
    build without phase B answers no `GET z<N>`: turn Drive it off before
    any downgrade.
- **Air conditioning as a room's heat** (asked 2026-12-02): a room heated by
  a Home Assistant climate entity (heat pump / AC) instead of valves and the
  boiler. The gateway would run the room's demand itself and drive the AC
  through Home Assistant (MQTT), so the room is left out of the boiler's
  demand. To settle: whether such a room stays a tado zone at all, and the
  control (AC on its own thermostat vs. our demand).

### To do (asked 2026-12-08)
- **The page on a phone:** a device's line (battery, signal, last seen) is
  cut off with "…" on a narrow screen; it should wrap instead.
- **The outdoor temperature.** The wall thermostat's Outside is the boiler's
  own outdoor sensor over eBUS (`044f`); with none fitted it reads 0, which
  should show as unknown. No known write gives the thermostat or the boiler
  an outdoor temperature. What can use one from Home Assistant (any sensor,
  as a room's temperature topic) is a weather curve for the flow limit, as
  freedo does (`tado/flow_limit.go`): colder outside, a higher flow limit.
  **Built (2026-12-08):** the thermostat's 0 shows as unknown until it ever
  reads another value; an outdoor sensor's topic (Advanced, any Zigbee2MQTT
  sensor, readings below zero too, fresh for an hour) shows on the gateway's
  device in Home Assistant; the weather curve (the user chose freedo's
  default, `DefaultFlowAt`) serves the flow limit set minus 3.2 + 0.33 x
  outdoor C (the cut 0-8 C, never below 30 C), moved by a whole degree and
  at most every 30 minutes (a return after the sensor dropped out waits its
  turn), the full limit without a reading; each move has the thermostat
  read its config again.
- **The heating response from the past.** The gateway runs each room's
  controller and sees its temperature, target and demand, so it can learn
  how a room behaves (its heating rate, how far it overshoots) and suggest
  Gentle, Standard or Strong, as freedo suggests gains; first as a
  suggestion on the page, applied only once it has proven itself. With the
  heating rate it could also start a block early (freedo's early start).
- **Debugging for others (built 2026-12-08):** the gateway keeps its log
  (64 KB in PSRAM, `app/logbook.c`; the last 3 KB in RTC memory survive a
  restart other than a power cut), `GET /api/log` pages through it, the page
  shows it and builds an anonymised diagnostics file; `docs/DEBUGGING.md` and
  an issue form.
- **Installing and updating for others (asked 2026-12-08).** First the light
  route: no credentials in the build (WiFi, MQTT and the page password in
  NVS, set on first start through Improv or a setup access point), so one
  build serves everyone and can be published as a release; flashing from the
  browser (ESP Web Tools); and an MQTT update entity in Home Assistant that
  installs a newer release over the existing OTA with rollback. Later, if
  asked for: the ESP side as an ESPHome external component (the portable
  `core/` and `app/` stay; WiFi, MQTT or the native API, the page, OTA,
  storage and the UART become ESPHome's; with the native API every entity
  moves, so it needs a migration). The CC1312 needs its first flash over
  JTAG either way.
  **Built (2026-12-08):** the network settings in NVS (`app/netcfg`), set on
  an open setup access point "Lokado-setup" (the user chose open) on a
  gateway without a WiFi name or after the BOOT button is held 5 s; a build
  with `sdkconfig.secrets` still works, NVS winning. Not yet: a first start
  on a bare board (spare ESP32-S3), publishing releases, the browser flasher
  and the update entity (publishing waits for the user).

## 6. Testing strategy
- **Golden fixtures** from freedo `testdata` + our captures; CCM* test vectors
  (`golden/vectors.txt`, shared by the C and Java tests).
- **Unit tests** for the C protocol core (CoAP / 6LoWPAN / MAC / CCM*) built
  natively on the Mac, against those fixtures.
- **Fake CC1312** host-link endpoint for gateway tests (resets, resync,
  timeouts).
- **Firmware timing** measured via RAT logs / logic analyser, not assumed.
- **HIL**: one spare valve on the bench from M-1 onward.

## 7. Legal & safety
- Interoperates with devices **you own**; tado trademark used descriptively only.
- freedo is **Apache-2.0** (`LICENSE` + `NOTICE`, "Copyright 2026 The freedo
  contributors"). Code may be reused with attribution; carry its NOTICE if we do.
  The footprint libraries under its `hardware/radio/lib` keep their own terms.
- A device joined here **leaves the tado cloud/app** (single coordinator —
  inherent). Joining requires a **physical button long-press** on the device
  (no remote commissioning). To go back: long-press reset, then pair again from
  the tado app.
- Keep a manual heating fallback and device offline behaviour active
  throughout; keep the CC1312 bootloader/debug unlocked; never enable
  fuse/read-out locks.

## 8. Defaults (change only with a reason)
- Gateway: ESP32-S3 (ESP32-S3-DevKitC-1, WROOM-1 N16R8: 16 MB flash, 8 MB
  octal PSRAM), ESP-IDF v6.1, C.
- MQTT: Mosquitto (the Home Assistant add-on), Home Assistant MQTT discovery,
  no TLS, broker username and password.
- Persistence: ESP NVS for the network key, counter floor and device table.
- Bench tool: Java 25, Maven (with wrapper).

## 9. Heritage / cross-references
- `CappyT/freedo` (Apache-2.0) — ESP32+CC1101 reimplementation; behavioural
  oracle. Key facts used: pairing key `"tado pairing key"` (TLV tag `0x12`
  plaintext vs `0x07` cloud-KEK-wrapped), CCM* parameters, CSL / Enhanced-ACK
  timing, commissioning via button, resource model.
