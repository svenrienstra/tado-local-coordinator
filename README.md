# Lokado

Lokado runs tado° V3+ heating devices locally: radiator valves, wall
thermostats and the wireless temperature sensor, without the tado bridge, app
or cloud. It is a small box of two chips, a **TI CC1312R1** radio and an
**ESP32-S3** gateway, that pairs the devices to its own network and hands them
to Home Assistant over MQTT. It is written from scratch: no tado firmware, no
HomeKit, no keys taken from a device.

![The setup page](docs/screenshots/page.png)

> The repository is called `tado-coordinator`; the project is Lokado. tado is a
> trademark of its owner, used here only to say which devices this works with.

## Features

### Devices and rooms
- **Pair** valves (`VA…`), wall thermostats (`RU…`) and wireless temperature
  sensors (`SU…`) from the setup page: open a pair window, long-press the
  device's button, put it in a room.
- **Rooms of up to four devices.** The device that measures a room best (the
  wall thermostat, else the sensor, else a valve) leads it; the others follow
  it, and the gateway carries the traffic between them.
- **Child lock** on valves, kept on the gateway and written to the valve.
- **Battery** voltage, level and a low warning, **signal** and **last seen**
  per device; a valve's **status**, **calibration** and **problem**.

### Heating control
- **Setpoint, Heat/Auto and Off** per room, from the setup page or Home
  Assistant; each change shows whether the device confirmed it.
- **Weekly schedules** per room: up to 12 changes a day, edited on the page
  (with Monday → weekdays, Monday → every day and Saturday → Sunday copies),
  or sent over MQTT. The gateway runs them, so they keep working without Home
  Assistant; a setpoint changed in Auto holds until the next block.
- **The devices keep their week.** Each device holds a copy of its room's
  week and runs it on its own when the gateway is gone, with summer time.
- **Boost:** 25 °C for 30 minutes.
- **Home/Away** for the whole home, with an away temperature (or off) per
  room. A Home Assistant presence automation can drive it.
- **Open window:** a valve that sees the air cool fast switches the room off
  for a set time (15 minutes by default); a door or window contact in Home
  Assistant can do the same. Each room has a Window sensor and a Close window
  button.
- **Heating response presets** per room (Gentle, Standard, Strong), with the
  valve's own controller gains (Kp, Ki, Kd) under Advanced for those who want
  to tune them.

### The boiler
- The wall thermostat drives the boiler from every room's demand (tested on a
  Vaillant over eBUS).
- Its values show in Home Assistant: burner, flow, return and hot water
  temperatures, flow setpoint, demand, the boiler's status code, problems and
  its interface module.
- **Flow limit:** cap the flow temperature the thermostat asks for (30–75 °C),
  to keep the return cool and the boiler condensing.

### Home Assistant
- **MQTT discovery,** through any broker: a climate entity per room, sensors
  and switches per device, an Away switch, window sensors and buttons.
- **A sidebar panel:** the Lokado app (in this repository) shows the setup page
  in Home Assistant, behind its own login and remote access, so the gateway is
  never exposed to the internet.
- **Room temperature from any sensor (preview):** a room can take its
  temperature from a Zigbee2MQTT sensor, whose topic the page offers, or from
  any MQTT topic. For now the gateway runs the valve's controller beside the
  room's own devices, to compare; making the gateway the room's controller is
  next.

### The gateway
- **Setup page** with dark mode, in your own time zone, picked by name.
- **Updates over WiFi** from the page, with automatic rollback when a new
  build does not come up.
- **Restarts without losing the devices:** all radio timing lives on the
  CC1312, which keeps the devices served while the ESP32 restarts or updates.
- Everything (rooms, devices, schedules, settings) is kept in flash.

## Screenshots

| | |
|---|---|
| ![A room's week](docs/screenshots/schedule.png) | ![Room settings](docs/screenshots/room-settings.png) |
| A room's week | Room settings: heating response, open window, its temperature |
| ![Time zone](docs/screenshots/time-zone.png) | ![Dark mode](docs/screenshots/page-dark.png) |
| The time zone, picked by name | Dark mode |

The screenshots use made-up devices and ids.

## How it works

```
[valves / wall thermostat / sensor]
   |  868 MHz CSL  (hard real-time)
[CC1312]   PHY + MAC + CSL + CCM* + keepalive autonomy   <- all timing lives here
   |  UART (host link)
[ESP32-S3] gateway: 6LoWPAN + CoAP + tado resources + rooms + schedules + MQTT + setup page
   |  WiFi, MQTT
[MQTT broker] -> [Home Assistant]
```

**No key recovery needed.** A coordinator does not *read* a device's key, it
*mints* one. When a factory-reset device joins Lokado, it is handed a network
key of Lokado's own choosing in the `d/pair` write (plaintext TLV tag `0x12`,
secured under the well-known pairing key `"tado pairing key"`), and from then
on talks under it. The cloud-only per-device key (TLV tag `0x07`) that blocks
passive key recovery is never involved. The trade-off: a device joined to
Lokado **leaves the tado bridge, app and cloud** (a device has one
coordinator), and joining needs a long press of its button. To go back,
reset the device and pair it again in the tado app.

## Hardware

- A **CC1312R1** board (a third-party "CC1310 DK V1.3" board carries one; any
  CC1312R1 with UART0 on DIO2/DIO3 will do) and an antenna for 868 MHz.
- An **ESP32-S3** board with 16 MB flash and PSRAM (ESP32-S3-DevKitC-1,
  WROOM-1 N16R8).
- Five wires between them: the UART's two, the CC1312's reset, its bootloader
  pin and ground; each board on its own USB power. See
  [`docs/WIRING.md`](docs/WIRING.md).

## Getting started

1. **The radio firmware.** Build with the Arm GNU Toolchain and flash the
   CC1312 over its JTAG header ([`firmware/README.md`](firmware/README.md)).
   The wiring leaves room to update it through the ESP32 later; the gateway
   does not do that yet.
2. **The gateway.** With ESP-IDF 6.1, put your WiFi, MQTT and page password in
   `gateway/esp/sdkconfig.secrets`, then build and flash once over USB
   ([`gateway/README.md`](gateway/README.md)). Later builds go in over WiFi.
3. **Home Assistant.** With the MQTT integration set up, the rooms and devices
   appear by themselves. For the sidebar panel, add this repository under
   Settings → Apps → App store → ⋮ → Repositories, install **Lokado**, set the
   gateway's address and login, and switch on *Show in sidebar*.
4. **Pair.** On the page, **Add device**, long-press the device's button, then
   put it in a room. Before moving a wall thermostat, read
   [`docs/JOIN.md`](docs/JOIN.md) "Moving the wall thermostat".

Keep a way to control the heating by hand: this is a young project.

## Status

Lokado runs a real home: a wireless sensor, radiator valves and a wall
thermostat driving a Vaillant boiler, with schedules, home/away and Home
Assistant presence. Not there yet: hot water, the gateway as a room's own
controller (on a Home Assistant sensor), and longer outage tests. The plan and
the notes from the plant are in [`docs/PLAN.md`](docs/PLAN.md).

## Thanks to freedo

This project stands on [`CappyT/freedo`](https://github.com/CappyT/freedo)
(Apache-2.0), an open local coordinator for these devices. Without its work,
and the captures and firmware reading behind it, this would have taken far
longer or not happened at all. What we took from it:

- **The protocol.** freedo's `docs/PROTOCOL.md` is our reference for nearly
  everything on the air: the PHY settings, the CCM* sealing, CSL wake-up
  trains, the join (`d/pair` with our own key, `auth/token`, `time`, the Router
  Advertisement), the device and zone documents, the tag tables, and the
  shapes of setpoint, boost, overlay and home/away writes; and the valve's
  controller, which Lokado runs for rooms measured by another sensor.
- **A test oracle.** `tools/golden` runs freedo's own builders to produce
  `golden/vectors.txt`, and our C code must match them byte for byte. freedo's
  captured frames (`tado/testdata`) are replayed through our parsers.
- **Design.** The setup page's room tiles take their cue from freedo's
  dashboard, and Lokado's name from freedo's.

freedo is a behavioural oracle, not ground truth: where our own captures
disagree, the device wins (see `docs/SENSOR.md`). We reuse no freedo code in
what we ship; if we ever do, its licence and NOTICE come along.

## How Lokado differs from freedo

| | freedo | Lokado |
|---|---|---|
| Radio | CC1101 on an ESP32, running freedo's bridge firmware | TI CC1312R1, with our own firmware |
| Where the timing lives | the ESP32 bridge | the CC1312: Enhanced ACKs, CSL trains and autonomy keep running while the ESP32 restarts |
| Coordinator | a Go daemon, as a Home Assistant add-on or a container | C on the ESP32-S3 itself: one box, no server, no container |
| Home Assistant | its own integration over the daemon's HTTP API | MQTT discovery through any broker, and an app for the setup page |
| Setup and daily control | freedo's dashboard, or Home Assistant | the gateway's page (also in Home Assistant's sidebar), or Home Assistant |
| Scope | a whole house: schedules, hot water, the boiler, windows, child lock, rooms of several devices, the coordinator as a room's controller and more | rooms, schedules, home/away, windows, child lock and the boiler through the wall thermostat; no hot water yet |

If you want the most complete option today, use freedo. Lokado explores a
self-contained, MQTT-first design with all real-time work on a radio chip
built for it.

## Repository layout

| Path          | What                | Language | Notes |
|---------------|---------------------|----------|-------|
| `firmware/`   | CC1312 radio firmware | C      | PHY/MAC/CSL/CCM*, real-time, autonomous |
| `gateway/`    | ESP32-S3 gateway    | C        | tado protocol, rooms, schedules, MQTT, setup page; ESP-IDF build in `gateway/esp` |
| `homeassistant/` | Home Assistant app | -     | the setup page as a sidebar panel (ingress); `repository.yaml` at the root |
| `host/`       | Java bench tool     | Java     | the first coordinator, run from a Mac; a reference for the gateway |
| `tools/`      | test vectors, sniffing, traces | Go, Python | `tools/golden` builds the vectors from freedo; `tools/trace` turns host-link captures into redacted text traces |
| `probe/`      | join probe          | C        | a device-role build to read a coordinator's `d/pair`; `docs/PROBE.md` |
| `.reference/` | specs & oracles     | -        | freedo, as a git submodule |
| `docs/`       | plan & design       | -        | start at `docs/PLAN.md`; join `docs/JOIN.md`, wiring `docs/WIRING.md`, host link `docs/HOSTLINK.md` |

## Legal

MIT licensed, code and documentation alike (`LICENSE`); the facts in `docs/`
may be cited with a link back. Third-party components it builds against or
tests with are listed in `NOTICE`.

tado is a trademark of its owner, used here only to describe the devices this
interoperates with. Not affiliated with tado. For use with devices you own.
