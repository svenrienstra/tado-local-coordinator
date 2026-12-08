/* The gateway application against the real CC1312 firmware (fw_peer.c): the
 * blocking host link over a byte stream, configuring the CC1312 and doing it
 * again after it rebooted, frame counter blocks, a pair command that ends with
 * a zone owner, and device reports out as Home Assistant MQTT messages. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "coap.h"
#include "coordinator.h"
#include "fw_peer.h"
#include "gateway.h"
#include "harness.h"
#include "hexstr.h"
#include "hlframe.h"
#include "lowpan.h"
#include "mac.h"
#include "web.h"

static struct coordinator fw;
static struct gateway gw;
static uint32_t clock_ms;
static bool verbose, clock_set;
static bool radio_stalled; /* the firmware's main loop does not run: its queue never drains */
static bool radio_dead;    /* the CC1312 runs nothing: hung, or held in reset */
static bool radio_held;    /* a reset pulse does not bring it back (a probe holds nRST low) */
static bool radio_deaf_to_config; /* its PING answers, its CONFIG never does */
static uint32_t radio_resets[16]; /* when the gateway pulsed its reset line */
static int n_radio_resets;

/* --- the byte stream to the firmware ---------------------------------------- */

static void link_write(void *ctx, const uint8_t *b, size_t n)
{
    (void)ctx;
    if (radio_deaf_to_config && n > 5 && b[5] == HL_CONFIG) /* 7E A5 len seq type */
        return;
    if (!radio_dead)
        coord_on_host_bytes(&fw, b, n);
}

/* What the firmware wrote; when nothing, the wait passes and the firmware
 * runs its timers, as on the bench. */
static size_t link_read(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms)
{
    (void)ctx;
    if (fw_out_len == 0) {
        clock_ms += timeout_ms ? timeout_ms : 1;
        fw_ms = clock_ms;
        if (!radio_stalled && !radio_dead)
            coord_poll(&fw);
    }
    size_t n = fw_out_len < cap ? fw_out_len : cap;
    memcpy(buf, fw_out, n);
    memmove(fw_out, &fw_out[n], fw_out_len - n);
    fw_out_len -= n;
    return n;
}

static uint32_t link_now(void *ctx)
{
    (void)ctx;
    return clock_ms;
}

static const struct gwlink_ops LINK = {.write = link_write, .read = link_read, .now_ms = link_now};

/* --- what the gateway persists and publishes -------------------------------- */

static struct {
    char topic[96];
    char payload[1536];
    bool retain;
} published[64];
static size_t n_published;
static uint32_t saved_floor, saved_channel;
static bool refuse_save;
static struct install saved; /* the installation as last saved, decoded */
static int install_saves;
static uint64_t rng_state;

static void gw_log(void *ctx, const char *line)
{
    (void)ctx;
    if (verbose)
        printf("  [gateway] %s\n", line);
}

static void gw_rng(void *ctx, uint8_t *out, size_t n)
{
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        rng_state = rng_state * 6364136223846793005u + 1442695040888963407u;
        out[i] = (uint8_t)(rng_state >> 56);
    }
}

static uint32_t unix_base = 1793966400u; /* Friday 2026-11-06 12:00 UTC */

static uint32_t gw_unix(void *ctx)
{
    (void)ctx;
    return clock_set ? unix_base + clock_ms / 1000u : 0;
}

static void gw_publish(void *ctx, const char *topic, const char *payload, bool retain)
{
    (void)ctx;
    if (n_published == sizeof published / sizeof published[0])
        return;
    snprintf(published[n_published].topic, sizeof published[n_published].topic, "%s", topic);
    snprintf(published[n_published].payload, sizeof published[n_published].payload, "%s", payload);
    published[n_published].retain = retain;
    n_published++;
}

static bool gw_save_floor(void *ctx, uint32_t floor)
{
    (void)ctx;
    if (refuse_save)
        return false;
    saved_floor = floor;
    return true;
}

static void gw_save_channel(void *ctx, uint32_t khz)
{
    (void)ctx;
    saved_channel = khz;
}

static void gw_save_install(void *ctx, const uint8_t *blob, size_t len)
{
    (void)ctx;
    CHECK(install_decode(blob, len, &saved));
    install_saves++;
}

/* The schedules' blob as flash keeps it, read back at a restart. */
static uint8_t saved_schedules[INSTALL_MAX_SCHEDULES_BLOB];
static size_t saved_schedules_len;
static int schedule_saves;

static void gw_save_schedules(void *ctx, const uint8_t *blob, size_t len)
{
    (void)ctx;
    memcpy(saved_schedules, blob, len);
    saved_schedules_len = len;
    schedule_saves++;
}

/* A CC1312 that boots fresh: the firmware as after its reset line. */
static void radio_boots(void)
{
    radio_dead = radio_deaf_to_config = false;
    fw_out_len = 0;
    coord_init(&fw);
    coord_boot(&fw, "pin");
}

static void gw_reset_radio(void *ctx)
{
    (void)ctx;
    if (n_radio_resets < (int)(sizeof radio_resets / sizeof radio_resets[0]))
        radio_resets[n_radio_resets] = clock_ms;
    n_radio_resets++;
    if (!radio_held)
        radio_boots();
}

/* It stops: what it had written and not delivered is lost with it. */
static void radio_dies(void)
{
    radio_dead = true;
    fw_out_len = 0;
}

static const struct gateway_ops OPS = {.log = gw_log,
                                       .rng = gw_rng,
                                       .unix_time = gw_unix,
                                       .publish = gw_publish,
                                       .save_counter_floor = gw_save_floor,
                                       .save_channel = gw_save_channel,
                                       .save_install = gw_save_install,
                                       .save_schedules = gw_save_schedules,
                                       .reset_radio = gw_reset_radio};

/* The last message on topic, or NULL. */
static const char *last_on(const char *topic)
{
    for (size_t i = n_published; i-- > 0;)
        if (strcmp(published[i].topic, topic) == 0)
            return published[i].payload;
    return NULL;
}

/* How many tado/gateway/log lines hold text. */
static int times_logged(const char *text)
{
    int n = 0;
    for (size_t i = 0; i < n_published; i++)
        n += strcmp(published[i].topic, HA_LOG_TOPIC) == 0 && strstr(published[i].payload, text);
    return n;
}

/* Whether a tado/gateway/log line holds text. */
static bool logged(const char *text) { return times_logged(text) > 0; }

static const uint8_t *coordinator(void) { return V("in.coord_eui")->data; }
static const uint8_t *device(void) { return V("in.joiner_eui")->data; }
static const uint8_t *network_key(void) { return V("in.network_key")->data; }

/* The rooms and devices the next start() loads, as if from flash. */
static struct install inst;

/* Our identity, and no rooms or devices. */
static struct gateway_identity identity(uint32_t floor)
{
    install_empty(&inst);
    struct gateway_identity id = {.counter_floor = floor, .channel_khz = GATEWAY_CHANNEL_KHZ, .home_id = 4242};
    memcpy(id.coordinator, coordinator(), 8);
    memcpy(id.network_key, network_key(), 16);
    return id;
}

/* The sensor in room Living (zone 11), as a previous run saved it. */
static struct gateway_identity identity_with_room(uint32_t floor)
{
    struct gateway_identity id = identity(floor);
    inst.n_rooms = 1;
    inst.rooms[0] = (struct install_room){.zone = 11, .setpoint = 1800, .name = "Living"};
    inst.n_devices = 1;
    inst.devices[0] = (struct install_device){.zone = 11, .serial = "SU9876543210"};
    memcpy(inst.devices[0].eui, device(), 8);
    return id;
}

/* A fresh CC1312 that just booted, and a gateway started next to it. */
static void start(const struct gateway_identity *id)
{
    coord_init(&fw);
    fw_ms = fw_rat = clock_ms = 0;
    fw_out_len = 0;
    jobs = 0;
    n_published = 0;
    saved_floor = saved_channel = 0;
    refuse_save = false;
    memset(&saved, 0, sizeof saved);
    install_saves = 0;
    saved_schedules_len = 0;
    schedule_saves = 0;
    rng_state = 7;
    fw_unsupported = false;
    clock_set = true;
    unix_base = 1793966400u;
    radio_stalled = radio_dead = radio_held = radio_deaf_to_config = false;
    n_radio_resets = 0;
    coord_boot(&fw, "pin");
    gateway_init(&gw, id, &inst, &OPS, &LINK);
}

/* Runs until the radio sends the room write the gateway restates after its
 * start, and the device ACKs it: the tests that start from flash and then
 * count jobs begin after it. */
static void device_takes_restate(uint8_t seq, uint32_t counter);

static bool pair_open_now(void) { return gw.pair == GATEWAY_PAIR_OPEN || gw.pair == GATEWAY_PAIR_JOINING; }

static void run(int times)
{
    for (int i = 0; i < times; i++)
        gateway_run(&gw, 10);
}

/* A restart: the gateway comes back from what it saved. */
static void restart_from_flash(void)
{
    struct gateway_identity id = identity(saved_floor);
    inst = saved;
    if (saved_schedules_len)
        CHECK(install_decode_schedules(saved_schedules, saved_schedules_len, &inst));
    start(&id);
    run(3);
}

/* Runs until the gateway hands the radio a job after `before` jobs: an
 * anchored one waits for the device's channel sample, up to 2 s. */
static bool a_job_within(int before)
{
    for (int i = 0; i < 200 && jobs == before; i++)
        run(1);
    return jobs > before;
}

/* Runs until a setpoint change is saved (GATEWAY_SAVE_DELAY_MS). */
static void run_past_save(void)
{
    for (uint32_t i = 0; i <= GATEWAY_SAVE_DELAY_MS / 10 + 1; i++)
        run(1);
}

/* The radio sends the job the firmware gave it. */
static bool radio_sends(void)
{
    int before = jobs;
    coord_poll(&fw);
    if (jobs == before)
        return false;
    coord_on_job_sent(&fw, job_token, true);
    return true;
}

/* A broadcast, as the session sends one through the gateway. */
static const struct link_tx BROADCAST = {.flags = LINK_TX_TRAIN_FULL, .packet = (const uint8_t *)"\x7b", .len = 1};

static int session_sends(void) { return gw.session.ops.tx(gw.session.ops.ctx, &BROADCAST); }

/* A device's datagram as it seals it to us. */
static void sends_from(const uint8_t *src, const uint8_t *key, bool broadcast, uint8_t seq, uint32_t counter,
                       const uint8_t *packet, size_t len)
{
    uint8_t frame[MAC_MAX_FRAME];
    size_t n = broadcast ? mac_seal_broadcast(frame, key, false, seq, src, counter, packet, len)
                         : mac_seal_unicast(frame, key, false, seq, coordinator(), src, counter, packet, len);
    CHECK(n > 0);
    coord_on_rx(&fw, frame, n, -61, fw_rat += 4000, 0);
}

static void device_sends(const uint8_t *key, bool broadcast, uint8_t seq, uint32_t counter, const uint8_t *packet,
                         size_t len)
{
    sends_from(device(), key, broadcast, seq, counter, packet, len);
}

static void coap_from(const uint8_t *src, const struct coap_msg *m, uint8_t seq, uint32_t counter)
{
    uint8_t coap[160], packet[200];
    size_t cn = coap_encode(m, coap, sizeof coap);
    size_t pn = lowpan_udp(packet, sizeof packet, src, coordinator(), 5683, 5683, coap, cn);
    sends_from(src, network_key(), false, seq, counter, packet, pn);
}

static void device_sends_coap(const struct coap_msg *m, uint8_t seq, uint32_t counter)
{
    coap_from(device(), m, seq, counter);
}

/* The CoAP message in the radio's last job, opened under key as the device
 * would; its options point into a static scratch. */
static bool radio_job_coap_to(const uint8_t *key, const uint8_t *dst, struct coap_msg *m)
{
    static uint8_t scratch[MAC_MAX_FRAME];
    struct mac_data md;
    struct lowpan_datagram d;
    *m = (struct coap_msg){0};
    return mac_open_data(job_frame, job_len, key, scratch, &md) &&
           lowpan_parse(md.packet, md.packet_len, coordinator(), dst, &d) &&
           coap_decode(d.payload, d.payload_len, m);
}

static bool radio_job_coap(const uint8_t *key, struct coap_msg *m) { return radio_job_coap_to(key, device(), m); }

/* --- tests ------------------------------------------------------------------ */

/* At boot it reserves a block of counters in flash first, then configures the
 * CC1312 from the start of that block, once: the boot line the CC1312 sent
 * before our CONFIG is not a reboot. */
static void configures_the_cc1312_from_a_reserved_block(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    CHECK(gw.configured && fw.configured);
    CHECK(memcmp(fw.network_key, network_key(), 16) == 0 && memcmp(fw.eui, coordinator(), 8) == 0);
    CHECK(fw.counter == 5000 && saved_floor == 5000 + GATEWAY_COUNTER_BLOCK);
    CHECK(fw.channel_khz == GATEWAY_CHANNEL_KHZ);
    CHECK(logged("configured"));
}

/* The CC1312 keeps nothing across a reset: after a reboot it gets CONFIG
 * again, from a new block, so no counter is used twice. */
static void configures_the_cc1312_again_after_it_rebooted(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    fw.counter = 5100; /* it sent a hundred frames */
    coord_init(&fw);
    coord_boot(&fw, "watchdog");
    run(3);
    CHECK(fw.configured && fw.counter == 5000 + GATEWAY_COUNTER_BLOCK);
    CHECK(saved_floor == 5000 + 2 * GATEWAY_COUNTER_BLOCK);
}

/* A CC1312 that reset without its boot line reaching us refuses the next TX
 * as not configured; that also leads to a new CONFIG. */
static void a_tx_refused_as_not_configured_leads_to_a_new_config(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    coord_init(&fw); /* reset, its boot line lost */
    CHECK(session_sends() < 0);
    CHECK(!gw.configured);
    run(3);
    CHECK(fw.configured && gw.configured);
}

/* The floor in flash moves on before the CC1312 reaches it. */
static void reserves_the_next_block_before_the_counters_run_out(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    fw.counter = 5000 + GATEWAY_COUNTER_BLOCK / 2 - 1;
    CHECK(session_sends() >= 0);
    CHECK(saved_floor == 5000 + GATEWAY_COUNTER_BLOCK); /* not yet */
    radio_sends();
    CHECK(session_sends() >= 0);
    CHECK(saved_floor == 5000 + 2 * GATEWAY_COUNTER_BLOCK);
}

/* No counters left, or none saved: the CC1312 is not configured with
 * counters the devices may already have seen. */
static void refuses_to_configure_without_a_saved_block(void)
{
    struct gateway_identity id = identity(UINT32_MAX - GATEWAY_COUNTER_BLOCK + 1);
    start(&id);
    run(3);
    CHECK(!fw.configured && logged("used up"));

    id = identity(5000);
    start(&id);
    refuse_save = true;
    run(3);
    CHECK(!fw.configured && !gw.configured);
    refuse_save = false;
    run(150); /* tried again after a second */
    CHECK(fw.configured && fw.counter == 5000);
}

/* A CONFIG the CC1312 refuses goes again from the same reserved floor: no
 * block, and no flash write, per attempt. */
static void a_refused_config_does_not_use_up_a_block_per_attempt(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    fw_unsupported = true;
    run(1000); /* ten seconds of attempts */
    CHECK(!gw.configured && saved_floor == 5000 + GATEWAY_COUNTER_BLOCK);
    fw_unsupported = false;
    run(150);
    CHECK(fw.configured && fw.counter == 5000 && saved_floor == 5000 + GATEWAY_COUNTER_BLOCK);
}

/* With the floor not saved, nothing goes out that a restart could repeat. */
static void sends_nothing_past_a_floor_it_could_not_save(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    refuse_save = true;
    fw.counter = 5000 + GATEWAY_COUNTER_BLOCK - GATEWAY_COUNTER_MARGIN - 1;
    CHECK(session_sends() >= 0); /* the counter the gateway learns */
    radio_sends();
    CHECK(session_sends() < 0);
    CHECK(logged("not sending"));
    refuse_save = false;
    CHECK(session_sends() >= 0);
    CHECK(saved_floor == 5000 + 2 * GATEWAY_COUNTER_BLOCK);
}

/* The carrier the CC1312 retunes to is kept, within its limits, for the next
 * CONFIG. */
static void keeps_the_carrier_the_cc1312_retunes_to(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    static const char line[] = "retuned to 868351 kHz (16 from CONFIG)";
    fw_out_len += hl_frame_encode(&fw_out[fw_out_len], 0x77, HL_EV_LOG, (const uint8_t *)line, sizeof line - 1);
    run(1);
    CHECK(saved_channel == 868351 && gw.id.channel_khz == 868351);

    static const char far[] = "retuned to 869000 kHz (665 from CONFIG)";
    fw_out_len += hl_frame_encode(&fw_out[fw_out_len], 0x78, HL_EV_LOG, (const uint8_t *)far, sizeof far - 1);
    run(1);
    CHECK(saved_channel == GATEWAY_CHANNEL_KHZ + GATEWAY_TUNE_MAX_KHZ);

    coord_init(&fw);
    coord_boot(&fw, "pin");
    run(3);
    CHECK(fw.channel_khz == GATEWAY_CHANNEL_KHZ + GATEWAY_TUNE_MAX_KHZ);
}

/* The sensor's report (docs/SENSOR.md) from zone 11's owner: discovery for each
 * sensor that has a value, then the retained state of device and zone. */
static void publishes_a_report_for_home_assistant(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    n_published = 0;

    static const uint8_t sen[] = {0x01, 0x62, 0x02, 0x10, 0x4f, 0x01, 0x2d, 0x02, 0x07, 0x4a, 0x01, 0x2e, 0x02,
                                  0x07, 0x4b, 0x01, 0x35, 0x02, 0x02, 0x35, 0x01, 0x36, 0x01, 0x04};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x2201, .payload = sen,
                           .payload_len = sizeof sen};
    coap_add_path(&put, "d/SU9876543210/sen");
    device_sends_coap(&put, 0x30, 0x900);
    run(1);

    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/temperature/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/humidity/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/battery/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/rssi/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/last_seen/config") != NULL);
    const char *state = last_on("tado/device/SU9876543210/state");
    CHECK(state && strcmp(state, "{\"temperature\":18.66,\"humidity\":56.5,\"battery\":4.175,\"battery_level\":72,\"battery_low\":false,\"rssi\":-61,"
                                 "\"last_seen\":\"2026-11-06T12:00:00Z\"}") == 0);
    const char *zone_config = last_on("homeassistant/sensor/tado_zone_11/temperature/config");
    CHECK(zone_config && strstr(zone_config, "\"name\":\"Living\"")); /* the room's name */
    CHECK(last_on("homeassistant/sensor/tado_zone_11/demand/config") == NULL); /* no demand yet */
    const char *zone = last_on("tado/zone/11/state");
    CHECK(zone && strcmp(zone, "{\"temperature\":18.66,\"humidity\":56.5,\"mode\":\"heat\",\"target\":18.00,\"confirmed\":false}") == 0);
    CHECK(last_on("homeassistant/sensor/tado_zone_11/humidity/config") != NULL); /* the room's humidity: its sensor's */
    CHECK(fw.queue_len == 2); /* its 2.04, and the room restated after the start */

    /* The demand follows; discovery goes once per sensor, state every time. */
    size_t before = n_published;
    static const uint8_t act[] = {0x40, 0xa0, 0x01, 0x23};
    put = (struct coap_msg){.type = COAP_CON, .code = COAP_PUT, .mid = 0x2202, .payload = act,
                            .payload_len = sizeof act};
    coap_add_path(&put, "h/4242/z/11/act");
    device_sends_coap(&put, 0x31, 0x901);
    run(1);
    CHECK(strcmp(last_on("tado/zone/11/state"),
                 "{\"temperature\":18.66,\"humidity\":56.5,\"demand\":35,\"mode\":\"heat\",\"target\":18.00,\"confirmed\":false}") == 0);
    CHECK(last_on("homeassistant/sensor/tado_zone_11/demand/config") != NULL);
    size_t discovery = 0;
    for (size_t i = before; i < n_published; i++)
        discovery += strncmp(published[i].topic, "homeassistant/", 14) == 0;
    CHECK(discovery == 1);

    /* After MQTT reconnects everything goes again. */
    n_published = 0;
    gateway_announce(&gw);
    CHECK(last_on(HA_STATUS_TOPIC) && strcmp(last_on(HA_STATUS_TOPIC), HA_ONLINE) == 0);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/temperature/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_zone_11/demand/config") != NULL);
    CHECK(last_on("tado/zone/11/state") != NULL);
}

/* The device's side of a join up to d/pair: its beacon request (answered on
 * the CC1312), its RS under the pairing key, the RA twice, then d/pair. */
static struct coap_msg joiner_gets_d_pair(void)
{
    /* Beacon request, answered on the CC1312; the RS under the pairing key. */
    const struct vec *req = V("beacon_request.frame");
    coord_on_rx(&fw, req->data, req->len, -40, fw_rat += 4000, 0);
    run(1);
    static const uint8_t rs[] = {0x7b, 0x3b, 58, 0x02, 133, 0, 0, 0, 0, 0, 0, 0};
    device_sends(PAIRING_KEY, true, 0x40, 17, rs, sizeof rs);
    run(1);
    CHECK(fw.queue_len == 2); /* the RA twice */
    CHECK(radio_sends());
    run(1);
    CHECK(radio_sends());
    run(1);

    /* d/pair under the pairing key, with the network key in it. */
    CHECK(fw.queue_len == 1 && radio_sends());
    struct coap_msg pair;
    CHECK(radio_job_coap(PAIRING_KEY, &pair) && coap_path_is(&pair, "d/pair"));

    return pair;
}

static void device_answers_d_pair(const struct coap_msg *pair)
{
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = pair->mid};
    device_sends_coap(&ack, 0x41, 18);
    run(1);
}

/* The device asks for its config, as the sensor does about once a minute. */
static void device_asks_config(uint16_t mid, uint8_t seq)
{
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = mid};
    coap_add_path(&get, "d/SU9876543210/config");
    device_sends_coap(&get, seq, 0x1000u + mid);
    run(1);
}

static int web(const char *method, const char *path, const char *body, char *out, size_t cap)
{
    return web_handle(&gw, method, path, body, strlen(body), out, cap);
}

/* As in the tado app: pair first, then put the device in a room. Until then
 * its config request goes unanswered and it is listed as waiting; once in a
 * room it gets the room's zone at its next request, and it stays there after
 * a restart. */
static void a_paired_device_waits_for_a_room_then_takes_it(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    gateway_command(&gw, HA_PAIR_TOPIC, "", 0, false); /* clears a retained message */
    gateway_command(&gw, HA_PAIR_TOPIC, "1", 1, true);  /* an old one, again at reconnect */
    CHECK(!fw.pair_open && gw.pair == GATEWAY_PAIR_IDLE);
    gateway_command(&gw, HA_PAIR_TOPIC, "1", 1, false);
    CHECK(fw.pair_open && gw.pair == GATEWAY_PAIR_OPEN);
    struct coap_msg pair = joiner_gets_d_pair();
    device_answers_d_pair(&pair);
    CHECK(!pair_open_now() && !fw.pair_open && gw.pair == GATEWAY_PAIR_JOINED);
    CHECK(saved.n_devices == 1 && memcmp(saved.devices[0].eui, device(), 8) == 0 && saved.devices[0].zone == 0);
    CHECK(logged("joined: put it in a room"));
    CHECK(logged("cc1312 while pairing: rx ") && logged(", beacons 1, ")); /* the joiner's beacon, counted */

    size_t queued = fw.queue_len;
    device_asks_config(0x3101, 0x60);
    CHECK(fw.queue_len == queued); /* unanswered */
    struct gateway_device *d = gateway_device(&gw, device());
    CHECK(d && d->waiting && strcmp(d->d.serial, "SU9876543210") == 0);
    CHECK(strcmp(saved.devices[0].serial, "SU9876543210") == 0);
    CHECK(logged("waits for a room"));

    static char out[4096];
    CHECK(web("POST", "/api/rooms", "name=Living+room", out, sizeof out) == 200 && strcmp(out, "{\"zone\":1}") == 0);
    int before_assign = jobs;
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "zone=1", out, sizeof out) == 200);
    CHECK(saved.n_rooms == 1 && strcmp(saved.rooms[0].name, "Living room") == 0 && saved.devices[0].zone == 1);
    CHECK(logged("put in room Living room, which it measures") && logged("SU9876543210: its config written to it"));
    struct coap_msg cw;
    CHECK(a_job_within(before_assign) && radio_job_coap(network_key(), &cw) && coap_path_is(&cw, "d/config"));
    struct coap_msg cw_ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = cw.mid};
    device_sends_coap(&cw_ack, 0x5f, 0x0fff);
    run(1);

    int jobs_before = jobs;
    device_asks_config(0x3102, 0x61);
    CHECK(!d->waiting);
    CHECK(a_job_within(jobs_before) && jobs == jobs_before + 1);
    struct coap_msg answer;
    CHECK(radio_job_coap(network_key(), &answer));
    /* The gateway's own week on (02b3), on the home's clock: UTC here. */
    static const struct tado_zone_role owner1 = {TADO_ROLE_OWNER, 1};
    struct tado_device_doc sd = {.shape = TADO_DOC_SENSOR, .home_id = 4242, .offline_schedule = 1,
                                 .has_utc_offset = true, .roles = &owner1, .n_roles = 1};
    uint8_t want[64];
    size_t wn = tado_device_document(want, sizeof want, &sd);
    CHECK(answer.code == COAP_CODE(2, 5) && answer.mid == 0x3102);
    CHECK_BYTES(answer.payload, answer.payload_len, want, wn);

    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200);
    CHECK(strstr(out, "\"rooms\":[{\"zone\":1,\"name\":\"Living room\",\"setpoint\":1800,\"away_setpoint\":0,"
                     "\"off\":false,\"auto\":false,\"boost_left\":0,\"owner\":\"0bb1cefa07c51b00\","
                     "\"state\":{\"mode\":\"heat\",\"target\":18.00,\"confirmed\":false}}]"));
    CHECK(strstr(out, "{\"eui\":\"0bb1cefa07c51b00\",\"serial\":\"SU9876543210\",\"zone\":1,\"waiting\":false,"));
    CHECK(strstr(out, "\"pair\":{\"state\":\"joined\",\"left\":0,\"joined\":\"0bb1cefa07c51b00\"}"));

    /* After a restart the room is served from flash. */
    restart_from_flash();
    CHECK(gw.session.zones[0].used && gw.session.zones[0].zone == 1 &&
          memcmp(session_zone_owner(&gw.session.zones[0]), device(), 8) == 0);
}

/* One device per room until zones get members; a device leaves a room for
 * none, and a deleted room leaves its devices in none and Home Assistant. */
static void rooms_and_devices_on_the_setup_page(void)
{
    struct gateway_identity id = identity_with_room(5000);
    uint8_t other[8];
    memcpy(other, device(), 8);
    other[0] ^= 0x10;
    inst.n_devices = 2;
    inst.devices[1] = (struct install_device){.zone = 0};
    memcpy(inst.devices[1].eui, other, 8);
    start(&id);
    run(3);
    static char out[4096];

    /* A second device joins the sensor's room and follows it; the sensor
     * stays its owner. Then out again. */
    CHECK(web("POST", "/api/devices/1bb1cefa07c51b00", "zone=11", out, sizeof out) == 200);
    CHECK(gw.session.zones[0].n_members == 2 && memcmp(session_zone_owner(&gw.session.zones[0]), device(), 8) == 0);
    CHECK(gateway_assign(&gw, other, 0) && gw.session.zones[0].n_members == 1);
    CHECK(web("POST", "/api/devices/1bb1cefa07c51b00", "zone=7", out, sizeof out) == 409); /* no room 7 */
    CHECK(web("POST", "/api/devices/ffb1cefa07c51b00", "zone=0", out, sizeof out) == 404);
    CHECK(web("POST", "/api/devices/1bb1cefa07c51b00", "zone=x", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms", "name=Bad%22name", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/12", "name=Kitchen", out, sizeof out) == 404);
    CHECK(web("GET", "/api/rooms", "", out, sizeof out) == 404);
    CHECK(web("PUT", "/api/state", "", out, sizeof out) == 405);

    /* The sensor out of its room: zone 11 is no longer served, and Home
     * Assistant no longer shows its last measure for the room. */
    static const uint8_t sen[] = {0x01, 0x2d, 0x02, 0x07, 0x4a};
    struct coap_msg report = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3300, .payload = sen,
                              .payload_len = sizeof sen};
    coap_add_path(&report, "d/SU9876543210/sen");
    device_sends_coap(&report, 0x6f, 0x1fff);
    run(1);
    CHECK(strcmp(last_on("tado/zone/11/state"), "{\"temperature\":18.66,\"mode\":\"heat\",\"target\":18.00,\"confirmed\":false}") == 0);
    CHECK(gateway_assign(&gw, device(), 0));
    CHECK(!gw.session.zones[0].used);
    run(1);
    CHECK(strcmp(last_on("tado/zone/11/state"), "{\"mode\":\"heat\",\"target\":18.00,\"confirmed\":false}") == 0);
    CHECK(gateway_assign(&gw, other, 11) && gw.session.zones[0].used &&
          memcmp(session_zone_owner(&gw.session.zones[0]), other, 8) == 0);

    /* Rename: discovery again under the new name. A report gives the room a
     * state first, from its owner. */
    static const uint8_t act[] = {0x40, 0xa0, 0x01, 0x23};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3301, .payload = act,
                           .payload_len = sizeof act};
    coap_add_path(&put, "h/4242/z/11/act");
    coap_from(other, &put, 0x70, 0x2000);
    run(1);
    CHECK(last_on("homeassistant/sensor/tado_zone_11/demand/config") != NULL);
    n_published = 0;
    CHECK(web("POST", "/api/rooms/11", "name=Study", out, sizeof out) == 200);
    run(1);
    CHECK(strstr(last_on("homeassistant/sensor/tado_zone_11/demand/config"), "\"name\":\"Study\""));

    /* Delete, after a restart (nothing says which entities went out): its
     * device goes to no room, all its entities and its state leave Home
     * Assistant. */
    restart_from_flash();
    CHECK(web("POST", "/api/rooms/11/delete", "", out, sizeof out) == 200);
    CHECK(gateway_device(&gw, other)->zone == 0 && !gw.session.zones[0].used && !gateway_room(&gw, 11));
    CHECK(strcmp(last_on("homeassistant/sensor/tado_zone_11/temperature/config"), "") == 0);
    CHECK(strcmp(last_on("homeassistant/sensor/tado_zone_11/setpoint/config"), "") == 0);
    CHECK(strcmp(last_on("homeassistant/sensor/tado_zone_11/demand/config"), "") == 0);
    CHECK(strcmp(last_on("homeassistant/binary_sensor/tado_zone_11/window/config"), "") == 0);
    CHECK(strcmp(last_on("homeassistant/button/tado_zone_11/window_reset/config"), "") == 0);
    CHECK(strcmp(last_on("tado/zone/11/state"), "") == 0);
    CHECK(saved.n_rooms == 0 && saved.devices[1].zone == 0);

    /* A new room does not take the deleted one's number, which its device may
     * still hold, not even after a restart. */
    restart_from_flash();
    uint8_t zone = gateway_add_room(&gw, "Kitchen");
    CHECK(zone != 0 && zone != 11 && saved.next_zone == zone + 1);
    CHECK(gateway_add_room(&gw, "Hall") == zone + 1);
}

/* Room numbers go round after 255, past the ones in use. */
static void room_numbers_come_round_after_255(void)
{
    struct gateway_identity id = identity_with_room(5000); /* zone 11 */
    inst.next_zone = 255;
    start(&id);
    run(3);
    CHECK(gateway_add_room(&gw, "Last") == 255);
    for (uint8_t z = 1; z <= 10; z++)
        gateway_delete_room(&gw, z); /* nothing there */
    CHECK(gateway_add_room(&gw, "First") == 1);
    gw.next_zone = 11;
    CHECK(gateway_add_room(&gw, "Skips") == 12); /* 11 is the sensor's */
}

/* With the device table full no window opens: a device that joined would
 * hold our key without the gateway keeping it. */
static void no_pair_window_with_the_device_table_full(void)
{
    struct gateway_identity id = identity(5000);
    inst.n_devices = INSTALL_MAX_DEVICES;
    for (size_t i = 0; i < INSTALL_MAX_DEVICES; i++)
        memset(inst.devices[i].eui, (int)(0x80 + i), 8);
    start(&id);
    run(3);
    static char out[512];
    CHECK(!gateway_pair(&gw, 120) && !fw.pair_open && logged("device table is full"));
    CHECK(web("POST", "/api/pair", "", out, sizeof out) == 409 && strstr(out, "table is full"));
}

/* M3: a setpoint from Home Assistant, as its climate entity sends it, goes to
 * the room's device in its window and is kept in flash; the device's echo is
 * what Home Assistant then shows. */
static void a_setpoint_from_home_assistant_reaches_the_device(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    CHECK(last_on("homeassistant/climate/tado_zone_11/config") != NULL);

    /* Refused: out of range, not a number, a room that does not exist, and an
     * old retained command again at reconnect. */
    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "30", 2, false);
    gateway_command(&gw, "tado/zone/11/setpoint/set", "warm", 4, false);
    gateway_command(&gw, "tado/zone/12/setpoint/set", "21", 2, false);
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, true);
    gateway_command(&gw, "tado/zone/11/setpoint/set/x", "21", 2, false);
    run(50);
    CHECK(jobs == jobs_before && gateway_room(&gw, 11)->setpoint == 1800 && logged("refused"));

    int saves = install_saves;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21.5", 4, false);
    CHECK(gateway_room(&gw, 11)->setpoint == 2150);
    CHECK(a_job_within(jobs_before)); /* on the device's channel sample */
    /* Home Assistant shows the new target at once, not yet confirmed. */
    CHECK(strstr(last_on("tado/zone/11/state"), "\"target\":21.50,\"confirmed\":false"));
    struct coap_msg write;
    CHECK(radio_job_coap(network_key(), &write) && write.code == COAP_PUT && coap_path_is(&write, "z/s"));
    uint8_t want[64];
    size_t wn = home_state(want, sizeof want, 2150, -1);
    CHECK_BYTES(write.payload, write.payload_len, want, wn);

    /* The device ACKs, then echoes the zone state, as the sensor does. */
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, 0x71, 0x2fff);
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3401, .payload = want, .payload_len = wn};
    coap_add_path(&put, "z/s");
    device_sends_coap(&put, 0x72, 0x3000);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"setpoint\":21.50"));
    CHECK(strstr(last_on("tado/zone/11/state"), "\"target\":21.50,\"confirmed\":true")); /* ACKed and echoed */

    /* Saved once the changes stop, not per change. */
    CHECK(install_saves == saves);
    run_past_save();
    CHECK(install_saves == saves + 1 && saved.rooms[0].setpoint == 2150);

    /* The page sets it the same way. */
    static char out[256];
    CHECK(web("POST", "/api/rooms/11", "setpoint=19", out, sizeof out) == 200);
    CHECK(gateway_room(&gw, 11)->setpoint == 1900);
    CHECK(web("POST", "/api/rooms/11", "setpoint=26", out, sizeof out) == 400 && strstr(out, "5-25"));
    /* Nothing changes when one of two fails, not the name either. */
    CHECK(web("POST", "/api/rooms/11", "name=Kitchen&setpoint=30", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11", "name=Kitchen&setpoint=21.000000000000000000000000000001", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11", "name=Bad%22&setpoint=20", out, sizeof out) == 400);
    CHECK(strcmp(gateway_room(&gw, 11)->name, "Living") == 0 && gateway_room(&gw, 11)->setpoint == 1900);
    /* A restart (a firmware update) does not wait for the save: it flushes. */
    saves = install_saves;
    gateway_flush(&gw);
    CHECK(install_saves == saves + 1 && saved.rooms[0].setpoint == 1900);
    gateway_flush(&gw); /* nothing left to save */
    CHECK(install_saves == saves + 1);
    run_past_save();
    restart_from_flash();
    CHECK(gateway_room(&gw, 11)->setpoint == 1900);
}

/* The same setpoint again wakes the device only when there is something to
 * end: an overlay set on it. */
static void the_same_setpoint_again_only_ends_an_overlay(void)
{
    struct gateway_identity id = identity_with_room(5000); /* 18 C */
    start(&id);
    run(3);
    device_takes_restate(0x70, 0x3050);
    int jobs_before = jobs, saves = install_saves;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "18", 2, false);
    CHECK(!a_job_within(jobs_before));

    static const uint8_t overlay[] = {0x62, 0x80, 0x02, 0x08, 0x34, 0x62, 0x40, 0x01, 0x02, 0x62, 0x60, 0x01, 0x01};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3501, .payload = overlay,
                           .payload_len = sizeof overlay};
    coap_add_path(&put, "h/4242/z/11/overlay");
    device_sends_coap(&put, 0x73, 0x3100);
    CHECK(a_job_within(jobs)); /* its 2.04 */
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "18", 2, false);
    CHECK(a_job_within(jobs_before));
    struct coap_msg write;
    uint8_t want[64]; /* the overlay's end, a cancel: with 6440 */
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){.on = true, .setpoint = 1800, .marker = true});
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    CHECK_BYTES(write.payload, write.payload_len, want, wn);
    run_past_save();
    CHECK(install_saves == saves); /* unchanged: nothing to save */
}

/* Away from Home Assistant: each room is written with its away temperature
 * (or off), the state goes to Home Assistant, and it is kept in flash. */
static void the_home_goes_away_and_comes_back(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    n_published = 0;
    gateway_announce(&gw);
    CHECK(last_on("homeassistant/switch/tado_gateway/away/config") != NULL);
    CHECK(strcmp(last_on(HA_HOME_STATE_TOPIC), "home") == 0);

    static char out[4096];
    CHECK(web("POST", "/api/rooms/11", "away_setpoint=15", out, sizeof out) == 200);
    CHECK(web("POST", "/api/rooms/11", "away_setpoint=30", out, sizeof out) == 400);
    CHECK(gateway_room(&gw, 11)->away_setpoint == 1500);
    int jobs_before = jobs;
    gateway_command(&gw, HA_HOME_SET_TOPIC, "elsewhere", 9, false);
    gateway_command(&gw, HA_HOME_SET_TOPIC, "away", 4, true); /* retained: old */
    CHECK(!gw.away && logged("tado/home/set refused"));
    gateway_command(&gw, HA_HOME_SET_TOPIC, "away", 4, false);
    CHECK(gw.away && strcmp(last_on(HA_HOME_STATE_TOPIC), "away") == 0);
    CHECK(a_job_within(jobs_before));
    struct coap_msg write;
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){.away = true, .on = true,
                                                                             .setpoint = 1500, .marker = true});
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    CHECK_BYTES(write.payload, write.payload_len, want, wn);
    run_past_save();
    CHECK(saved.away && saved.rooms[0].away_setpoint == 1500);

    CHECK(web("POST", "/api/home", "away=0", out, sizeof out) == 200 && !gw.away);
    CHECK(web("POST", "/api/home", "away=maybe", out, sizeof out) == 400);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"away\":false"));
}

static void device_takes_restate(uint8_t seq, uint32_t counter)
{
    CHECK(a_job_within(0)); /* start() counts jobs from 0 */
    struct coap_msg write;
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, seq, counter);
    run(1);
}

/* The zone write the radio sent last, compared with want; the device ACKs it. */
static void device_takes_write(const struct tado_zone_block *want, uint8_t seq, uint32_t counter)
{
    struct coap_msg write;
    uint8_t block[64];
    size_t n = tado_zone_block(block, sizeof block, want);
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    CHECK_BYTES(write.payload, write.payload_len, block, n);
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, seq, counter);
    run(1);
}

/* Off from Home Assistant's climate mode: 61e0=0 and no 6200, as freedo
 * writes a program block that is off. It ends a boost, refuses a new one,
 * keeps a setpoint for later, stays off through away and a restart, and heat
 * brings the setpoint back. */
static void a_room_switched_off_and_on(void)
{
    struct gateway_identity id = identity_with_room(5000); /* 18 C */
    start(&id);
    run(3);
    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/preset/set", "boost", 5, false);
    CHECK(a_job_within(jobs_before) && gateway_boost_left(&gw, 11) > 0);
    device_takes_write(&(struct tado_zone_block){.on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_TIMER,
                                                 .overlay_on = true, .overlay_setpoint = 2500, .marker = true},
                       0x80, 0x4000);

    gateway_command(&gw, "tado/zone/11/mode/set", "cool", 4, false);
    CHECK(!gateway_room(&gw, 11)->off && logged("tado/zone/11/mode/set refused"));
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/mode/set", "off", 3, false);
    CHECK(gateway_room(&gw, 11)->off && gateway_boost_left(&gw, 11) == 0);
    CHECK(a_job_within(jobs_before));
    CHECK(strstr(last_on("tado/zone/11/state"), "\"mode\":\"off\",\"target\":18.00,\"confirmed\":false"));
    device_takes_write(&(struct tado_zone_block){.marker = true}, 0x81, 0x4001);
    /* Its echo says off: confirmed. */
    static const uint8_t off_echo[] = {0x61, 0x60, 0x01, 0x01, 0x61, 0xe0, 0x01, 0x00, 0x62, 0x40, 0x01, 0x00};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3601, .payload = off_echo,
                           .payload_len = sizeof off_echo};
    coap_add_path(&put, "z/s");
    device_sends_coap(&put, 0x82, 0x4002);
    CHECK(a_job_within(jobs)); /* its 2.04 */
    CHECK(strstr(last_on("tado/zone/11/state"), "\"mode\":\"off\",\"target\":18.00,\"confirmed\":true"));

    /* Off: a boost is refused, a setpoint kept for later without a write. */
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/preset/set", "boost", 5, false);
    static char out[4096];
    CHECK(web("POST", "/api/rooms/11", "boost=1", out, sizeof out) == 409 && strstr(out, "off"));
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, false);
    CHECK(!a_job_within(jobs_before) && gateway_boost_left(&gw, 11) == 0);
    CHECK(gateway_room(&gw, 11)->setpoint == 2100);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"mode\":\"off\",\"target\":21.00"));

    /* Away and back keep it off; the target does not move, so no 6440. */
    gateway_set_away(&gw, true);
    CHECK(a_job_within(jobs_before));
    device_takes_write(&(struct tado_zone_block){.away = true}, 0x83, 0x4003);
    jobs_before = jobs;
    gateway_set_away(&gw, false);
    CHECK(a_job_within(jobs_before));
    device_takes_write(&(struct tado_zone_block){0}, 0x84, 0x4004);

    run_past_save();
    CHECK(saved.rooms[0].off);
    restart_from_flash();
    CHECK(gateway_room(&gw, 11)->off);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"off\":true"));

    /* The page switches it on: the kept setpoint. A program change with no
     * overlay to end, like a setpoint change: no 6440 (the off above ended
     * the boost, a cancel, so it carried one). */
    CHECK(web("POST", "/api/rooms/11", "off=2", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11", "off=1&boost=1", out, sizeof out) == 400);
    jobs_before = jobs;
    CHECK(web("POST", "/api/rooms/11", "off=0", out, sizeof out) == 200 && !gateway_room(&gw, 11)->off);
    CHECK(a_job_within(jobs_before));
    device_takes_write(&(struct tado_zone_block){.on = true, .setpoint = 2100}, 0x85, 0x4005);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"mode\":\"heat\",\"target\":21.00"));
}

/* A valve's child lock from Home Assistant's switch and the page: written to
 * the valve, served when it reads it, kept in flash; refused for a device
 * that is not a valve. */
static void a_valves_child_lock(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3701};
    coap_add_path(&get, "d/VA9876543210/config"); /* how the gateway learns its serial */
    device_sends_coap(&get, 0x90, 0x5000);
    run(1);
    struct gateway_device *d = gateway_device(&gw, device());
    CHECK(d && d->d.kind == HA_KIND_VALVE && !d->d.locked);
    CHECK(last_on("homeassistant/switch/tado_VA9876543210/child_lock/config") != NULL);
    CHECK(strstr(last_on("tado/device/VA9876543210/state"), "\"child_lock\":false"));

    /* Its fault word: off its radiator, as a valve reports after a reset. */
    static const uint8_t err[] = {0x01, 0xa3, 0x04, 0x00, 0x00, 0x40, 0x00};
    struct coap_msg report = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3703, .payload = err,
                              .payload_len = sizeof err};
    coap_add_path(&report, "d/VA9876543210/err");
    device_sends_coap(&report, 0x8f, 0x4fff);
    CHECK(a_job_within(jobs)); /* its 2.04 */
    CHECK(strstr(last_on("tado/device/VA9876543210/state"), "\"status\":\"notMounted\",\"problem\":true"));
    CHECK(last_on("homeassistant/binary_sensor/tado_VA9876543210/problem/config") != NULL);
    CHECK(last_on("homeassistant/sensor/tado_VA9876543210/status/config") != NULL);

    gateway_command(&gw, "tado/device/VA9876543210/lock/set", "MAYBE", 5, false);
    gateway_command(&gw, "tado/device/VA9999999999/lock/set", "ON", 2, false);
    CHECK(!d->d.locked && logged("tado/device/VA9999999999/lock/set refused"));
    int jobs_before = jobs;
    gateway_command(&gw, "tado/device/VA9876543210/lock/set", "ON", 2, false);
    CHECK(d->d.locked && a_job_within(jobs_before));
    struct coap_msg write;
    static const uint8_t on[] = {0x02, 0x90, 0x01, 0x01};
    CHECK(radio_job_coap(network_key(), &write) && write.code == COAP_PUT && coap_path_is(&write, "d/lock"));
    CHECK_BYTES(write.payload, write.payload_len, on, sizeof on);
    CHECK(strstr(last_on("tado/device/VA9876543210/state"), "\"child_lock\":true"));
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, 0x91, 0x5001);
    jobs_before = jobs;
    run(SESSION_WRITE_TIMEOUT_MS / 10 + 10);
    CHECK(jobs == jobs_before); /* taken: not written again */
    run_past_save();
    CHECK(saved.n_devices == 1 && saved.devices[0].locked); /* saved with the next batch of changes */

    restart_from_flash();
    d = gateway_device(&gw, device());
    CHECK(d && d->d.locked);
    struct coap_msg lock = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3702};
    coap_add_path(&lock, "d/VA9876543210/lock");
    jobs_before = jobs;
    device_sends_coap(&lock, 0x92, 0x5002);
    CHECK(a_job_within(jobs_before));
    struct coap_msg served;
    CHECK(radio_job_coap(network_key(), &served) && served.code == COAP_CODE(2, 5));
    CHECK_BYTES(served.payload, served.payload_len, on, sizeof on);

    static char out[4096];
    /* Its config, by hand: in no room it has no document to write. */
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "config=1", out, sizeof out) == 409);
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "lock=2", out, sizeof out) == 400);
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "lock=0", out, sizeof out) == 200 && !d->d.locked);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"child_lock\":false"));
}

/* A valve put in a room gets its config written: PUT d/config with the
 * valve's document (interface module 112) and 015a, on its sample; and again
 * by hand. A sensor put in a room gets none. */
static void a_valves_config_written_when_it_gets_a_room(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3711};
    coap_add_path(&get, "d/VA9876543210/config");
    device_sends_coap(&get, 0x93, 0x5100);
    run(1);
    static char out[256];
    CHECK(web("POST", "/api/rooms", "name=Bedroom", out, sizeof out) == 200);
    int jobs_before = jobs;
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "zone=1", out, sizeof out) == 200);
    CHECK(logged("its config written to it") && a_job_within(jobs_before));
    struct coap_msg w;
    CHECK(radio_job_coap(network_key(), &w) && w.code == COAP_PUT && coap_path_is(&w, "d/config"));
    static const struct tado_zone_role owner1 = {TADO_ROLE_OWNER, 1};
    struct tado_device_doc v = {.shape = TADO_DOC_VALVE, .home_id = 4242, .module = TADO_VALVE_MODULE,
                                .offline_schedule = 1, .has_utc_offset = true, .roles = &owner1, .n_roles = 1};
    uint8_t doc[64];
    size_t dn = tado_device_document(doc, sizeof doc, &v);
    CHECK(w.payload_len == dn + 11 && memcmp(w.payload, doc, dn) == 0);
    CHECK(w.payload[dn] == 0x01 && w.payload[dn + 1] == 0x5a && w.payload[dn + 2] == 8);
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = w.mid};
    device_sends_coap(&ack, 0x94, 0x5101);
    run(1);

    jobs_before = jobs;
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "config=1", out, sizeof out) == 200);
    CHECK(a_job_within(jobs_before));
    CHECK(radio_job_coap(network_key(), &w) && coap_path_is(&w, "d/config"));
    CHECK(logged("config written to it (it homes its motor)"));
}

/* A wall thermostat that joins becomes the heat source: it gets a document
 * even in no room (it reports nothing until it has one), the sensor's room
 * now names it, so the sensor gets its config written and the thermostat is
 * asked to read its own. The boiler interface module it reports is kept
 * across a restart and served; one that drives no boiler is not taken. */
static void a_wall_thermostat_becomes_the_heat_source(void)
{
    struct gateway_identity id = identity_with_room(5000); /* the sensor in zone 11 */
    start(&id);
    run(3);
    device_takes_restate(0x50, 0x7000);
    uint8_t ru[8];
    memcpy(ru, device(), 8);
    ru[0] ^= 0x30;
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3a01};
    coap_add_path(&get, "d/RU1234567890/config");
    int jobs_before = jobs;
    coap_from(ru, &get, 0x10, 0x100);
    run(1);
    CHECK(a_job_within(jobs_before)); /* answered, in no room */
    run(2);
    CHECK(gw.session.has_heat_source && memcmp(gw.session.heat_source, ru, 8) == 0);
    CHECK(logged("SU9876543210: its config written to it"));
    CHECK(logged("RU1234567890: asked to read its config again"));

    /* hvac/codes with its module: 80, ebus_a, as a Vaillant on eBUS. */
    static const uint8_t codes80[] = {0x01, 0x5d, 0x02, 0x00, 0x50};
    struct coap_msg report = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3a02, .payload = codes80,
                              .payload_len = sizeof codes80};
    coap_add_path(&report, "h/4242/hvac/codes");
    coap_from(ru, &report, 0x11, 0x101);
    run(2);
    CHECK(logged("boiler interface module 80 (ebus_a), kept and served"));
    CHECK(gateway_device(&gw, ru)->d.module == 80);

    /* A report only echoes its memory: another id never replaces the one
     * held. It is asked to read its config again, at most every 10 min. */
    const char *reread = "RU1234567890: asked to read its config again";
    int rereads = times_logged(reread);
    static const uint8_t codes112[] = {0x01, 0x5d, 0x01, 0x70};
    report.mid = 0x3a03, report.payload = codes112, report.payload_len = sizeof codes112;
    coap_from(ru, &report, 0x12, 0x102);
    run(2);
    CHECK(logged("reports boiler interface module 112 (unknown), not the 80 held: kept 80"));
    CHECK(gateway_device(&gw, ru)->d.module == 80 && times_logged(reread) == rereads + 1);
    static const uint8_t codes83[] = {0x01, 0x5d, 0x01, 0x53};
    report.mid = 0x3a04, report.payload = codes83, report.payload_len = sizeof codes83;
    coap_from(ru, &report, 0x13, 0x103);
    run(2);
    CHECK(logged("reports boiler interface module 83 (ebus_a), not the 80 held: kept 80"));
    CHECK(gateway_device(&gw, ru)->d.module == 80 && times_logged(reread) == rereads + 1);

    /* Set by hand, naming the id held; never one that drives no boiler. */
    char out[256], path[40], e[17];
    snprintf(path, sizeof path, "/api/devices/%s", eui_str(ru, e));
    CHECK(web("POST", path, "module=83", out, sizeof out) == 409 && strstr(out, "the id held, 80"));
    CHECK(web("POST", path, "module=83&current=71", out, sizeof out) == 409);
    static const char *const refused[] = {"module=0&current=80", "module=112&current=80", "module=200&current=80",
                                          "module=202&current=80", "module=32767&current=80",
                                          "module=999&current=80", "module=x&current=80", "module=80&current=y"};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CHECK(web("POST", path, refused[i], out, sizeof out) == 400);
    CHECK(gateway_device(&gw, ru)->d.module == 80);
    snprintf(path, sizeof path, "/api/devices/%s", eui_str(device(), e)); /* the sensor */
    CHECK(web("POST", path, "module=80", out, sizeof out) == 409 && strstr(out, "not a wall thermostat"));
    snprintf(path, sizeof path, "/api/devices/%s", eui_str(ru, e));
    rereads = times_logged(reread);
    CHECK(web("POST", path, "module=83&current=80", out, sizeof out) == 200);
    run(2);
    CHECK(gateway_device(&gw, ru)->d.module == 83 && times_logged(reread) == rereads + 1);
    CHECK(logged("boiler interface module set to 83 (ebus_a), was 80"));
    CHECK(gateway_device(&gw, ru)->d.module == 83);
    CHECK(web("POST", path, "module=80&current=83", out, sizeof out) == 200);

    restart_from_flash();
    CHECK(gateway_device(&gw, ru) && gateway_device(&gw, ru)->d.module == 80);
    CHECK(gw.session.ops.module(gw.session.ops.ctx, ru) == 80); /* what its document is served with */
    CHECK(gw.session.has_heat_source && memcmp(gw.session.heat_source, ru, 8) == 0);
}

/* The move as it will run: the thermostat joins holding the tado cloud's
 * config, which carries its interface module id. Its d/config GET with that
 * ETag gets 2.03 (a 2.05 would erase the id), it is still known by its serial
 * and not left waiting; a report of 0 asks for the id by hand; its report of
 * 80 is learned, it is asked to read its config again, and the same GET now
 * gets the document with 015d = 80. */
/* Whether the answer's payload holds these bytes (a TLV). */
#define holds(a, tlv, n) (memmem((a)->payload, (a)->payload_len, (tlv), (n)) != NULL)

/* The device's GET under mid, answered: the answer with that mid, past a
 * re-read trigger that may go out first. */
static bool answered_get(const uint8_t *eui, const struct coap_msg *get, uint8_t seq, uint32_t counter,
                         struct coap_msg *a)
{
    int before = jobs;
    coap_from(eui, get, seq, counter);
    for (int i = 0; i < 4 && a_job_within(before); i++) {
        before = jobs;
        if (radio_job_coap_to(network_key(), eui, a) && a->type == COAP_ACK && a->mid == get->mid)
            return true;
    }
    return false;
}

/* The ETag of block 0 of the room's zone document, as a member gets it. */
static bool zone_doc_etag(uint16_t mid, uint8_t seq, uint8_t tag[TADO_ETAG_LEN])
{
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = mid}, a;
    coap_add_path(&get, "h/4242/z/11/config");
    if (!answered_get(device(), &get, seq, 0x2000u + mid, &a) || a.code != COAP_CODE(2, 5))
        return false;
    const struct coap_option *e = coap_find(&a, COAP_OPT_ETAG);
    if (!e || e->len != TADO_ETAG_LEN)
        return false;
    memcpy(tag, e->value, TADO_ETAG_LEN);
    return true;
}

/* A room's controller gains and open-window options: within our bounds,
 * served in its zone document under a new ETag with no write to its
 * devices (a written config homes a valve), kept in flash. */
static void a_rooms_controller_options_reach_its_zone_document(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    device_takes_restate(0x50, 0x7000);
    char out[1024];
    CHECK(web("GET", "/api/rooms/11/options", "", out, sizeof out) == 200);
    CHECK(strstr(out, "\"kp\":1000,\"ki\":500,\"kd\":1500,\"window\":true,\"window_minutes\":15,"
                      "\"default_gains\":true"));
    uint8_t before[TADO_ETAG_LEN], after[TADO_ETAG_LEN];
    CHECK(zone_doc_etag(0x3c01, 0x51, before));

    static const char *const bad[] = {"kp=0&ki=0&kd=0", "kp=99&ki=500&kd=1500", "kp=5001&ki=500&kd=1500",
                                      "kp=1000&ki=2001&kd=0", "kp=1000&ki=500&kd=7501", "kp=1000&ki=500",
                                      "kp=x&ki=1&kd=1", "window_minutes=4", "window_minutes=61",
                                      "window_minutes=0", "window=2", "defaults=1&kp=1000&ki=500&kd=1500",
                                      "defaults=0", ""};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(web("POST", "/api/rooms/11/options", bad[i], out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/12/options", "window=0", out, sizeof out) == 404);
    CHECK(memcmp(&gw.rooms[0].options, &(struct tado_zone_options){0}, sizeof gw.rooms[0].options) == 0);

    int jobs_before = jobs;
    CHECK(web("POST", "/api/rooms/11/options", "kp=1500&ki=250&kd=3000&window=0&window_minutes=20", out,
              sizeof out) == 200);
    run(3);
    CHECK(jobs == jobs_before); /* nothing written to the device */
    CHECK(logged("room Living: controller 1500/250/3000, window detection off for 20 min"));
    CHECK(zone_doc_etag(0x3c02, 0x52, after) && memcmp(before, after, sizeof before) != 0);
    struct tado_zone_options t;
    gw.session.ops.zone_options(gw.session.ops.ctx, 11, &t);
    CHECK(t.kp == 1500 && t.ki == 250 && t.kd == 3000 && t.window_off && t.window_s == 1200);

    /* Kept in flash; the defaults given back are stored as the defaults. */
    run_past_save();
    restart_from_flash();
    CHECK(gw.rooms[0].options.kp == 1500 && gw.rooms[0].options.window_s == 1200);
    CHECK(web("POST", "/api/rooms/11/options", "kp=1000&ki=500&kd=1500&window_minutes=15", out, sizeof out) == 200);
    CHECK(gw.rooms[0].options.kp == 0 && gw.rooms[0].options.window_s == 0 && gw.rooms[0].options.window_off);
    CHECK(web("POST", "/api/rooms/11/options", "defaults=1", out, sizeof out) == 200);
    CHECK(memcmp(&gw.rooms[0].options, &(struct tado_zone_options){0}, sizeof gw.rooms[0].options) == 0);
    run(3);
    CHECK(zone_doc_etag(0x3c03, 0x53, after) && memcmp(before, after, sizeof before) == 0);
}

/* The last frame to the radio is a z/s write whose 62e0 is open; the device
 * ACKs it. */
static bool window_write_taken(bool open, uint8_t seq, uint32_t counter)
{
    struct coap_msg write;
    if (!radio_job_coap(network_key(), &write) || !coap_path_is(&write, "z/s"))
        return false;
    const uint8_t want[] = {0x62, 0xe0, 0x01, open};
    bool found = false;
    for (size_t i = 0; i + sizeof want <= write.payload_len && !found; i++)
        found = memcmp(&write.payload[i], want, sizeof want) == 0;
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, seq, counter);
    run(1);
    return found;
}

/* A window: from the device (z/<n>/ow) or told from Home Assistant or the
 * page; the room holds off, its state says so, and it closes again. */
static void an_open_window_holds_the_room_and_shows_in_home_assistant(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    device_takes_restate(0x50, 0x7000);
    int before = jobs;
    gateway_command(&gw, "tado/zone/11/window/set", "open", 4, false);
    CHECK(logged("room Living: window open"));
    CHECK(a_job_within(before) && window_write_taken(true, 0x51, 0x7001));
    run(3);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"window\":true"));
    CHECK(last_on("homeassistant/binary_sensor/tado_zone_11/window/config") != NULL);
    CHECK(last_on("homeassistant/button/tado_zone_11/window_reset/config") != NULL);
    char out[4096];
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"window\":true"));

    before = jobs;
    gateway_command(&gw, "tado/zone/11/window/set", "reset", 5, false);
    CHECK(a_job_within(before) && window_write_taken(false, 0x52, 0x7002));
    run(3);
    CHECK(!strstr(last_on("tado/zone/11/state"), "\"window\""));
    gateway_command(&gw, "tado/zone/11/window/set", "ajar", 4, false);
    CHECK(logged("tado/zone/11/window/set refused: ajar"));

    /* The page: the same words; another room is refused. */
    CHECK(web("POST", "/api/rooms/11/window", "state=ajar", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/12/window", "state=open", out, sizeof out) == 404);
    before = jobs;
    CHECK(web("POST", "/api/rooms/11/window", "state=open", out, sizeof out) == 200);
    CHECK(a_job_within(before) && window_write_taken(true, 0x53, 0x7003));
    before = jobs;
    CHECK(web("POST", "/api/rooms/11/window", "state=closed", out, sizeof out) == 200);
    CHECK(a_job_within(before) && window_write_taken(false, 0x54, 0x7004));
}

static void a_moved_thermostat_keeps_its_id_and_gets_it_served(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    device_takes_restate(0x50, 0x7000);
    uint8_t ru[8];
    memcpy(ru, device(), 8);
    ru[0] ^= 0x30;
    static const uint8_t cloud_tag[] = {0xc1, 0x0d, 0x5e, 0x7a}, block0 = 0x02;
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3b01};
    coap_add_path(&get, "d/RU1234567890/config");
    coap_add_option(&get, COAP_OPT_ETAG, cloud_tag, sizeof cloud_tag);
    coap_add_option(&get, COAP_OPT_BLOCK2, &block0, 1);
    int jobs_before = jobs;
    coap_from(ru, &get, 0x10, 0x100);
    struct coap_msg a;
    CHECK(a_job_within(jobs_before) && radio_job_coap_to(network_key(), ru, &a));
    CHECK(a.code == COAP_CODE(2, 3) && a.payload_len == 0 && a.mid == 0x3b01);
    struct gateway_device *d = gateway_device(&gw, ru);
    CHECK(d && strcmp(d->d.serial, "RU1234567890") == 0 && !d->waiting && d->d.module == 0);

    static const uint8_t codes0[] = {0x01, 0x5d, 0x01, 0x00};
    struct coap_msg report = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3b02, .payload = codes0,
                              .payload_len = sizeof codes0};
    coap_add_path(&report, "h/4242/hvac/codes");
    coap_from(ru, &report, 0x11, 0x101);
    run(2);
    CHECK(logged("reports boiler interface module 0, which drives no boiler: set its id on the setup page"));
    CHECK(d->d.module == 0 && d->d.kind == HA_KIND_THERMOSTAT && !d->d.module_missing);
    /* Ten minutes on with no id: a boiler problem in Home Assistant. */
    clock_ms += GATEWAY_MODULE_MISSING_MS;
    run(2);
    CHECK(d->d.module_missing && logged("RU1234567890: no boiler interface module id after 10 min"));

    static const uint8_t codes80[] = {0x01, 0x5d, 0x01, 0x50};
    report.mid = 0x3b03, report.payload = codes80, report.payload_len = sizeof codes80;
    int rereads = times_logged("RU1234567890: asked to read its config again");
    coap_from(ru, &report, 0x12, 0x102);
    run(2);
    CHECK(logged("boiler interface module 80 (ebus_a), kept and served") && d->d.module == 80);
    CHECK(!d->d.module_missing && d->d.module == 80);
    CHECK(times_logged("RU1234567890: asked to read its config again") == rereads + 1);

    get.mid = 0x3b04;
    CHECK(answered_get(ru, &get, 0x13, 0x103, &a) && a.code == COAP_CODE(2, 5));
    /* Its id, its own week on (02b3) and the home's clock (02b2, UTC here). */
    static const uint8_t module80[] = {0x01, 0x5d, 0x02, 0x00, 0x50}, week_on[] = {0x02, 0xb3, 0x01, 0x01},
                         utc[] = {0x02, 0xb2, 0x02, 0x00, 0x00};
    CHECK(holds(&a, module80, sizeof module80) && holds(&a, week_on, sizeof week_on) && holds(&a, utc, sizeof utc));

    /* A new time zone moves the home's offset: asked to read it, id kept. */
    rereads = times_logged("RU1234567890: asked to read its config again");
    CHECK(gateway_set_timezone(&gw, "CET-1CEST,M3.5.0,M10.5.0/3", NULL));
    run(2);
    CHECK(logged("the devices' clock: UTC+60 min") &&
          times_logged("RU1234567890: asked to read its config again") == rereads + 1);
    get.mid = 0x3b05;
    static const uint8_t cet[] = {0x02, 0xb2, 0x02, 0x00, 0x3c};
    CHECK(answered_get(ru, &get, 0x14, 0x104, &a) && a.code == COAP_CODE(2, 5) && holds(&a, module80, sizeof module80) && holds(&a, cet, sizeof cet));
    CHECK(gateway_set_timezone(&gw, "", NULL));
    memset(&inst.timezone, 0, sizeof inst.timezone);

    /* A flow limit: 30-75 C or 0, kept in flash, and the thermostat is asked
     * to read its config again (its ETag moved), then gets it in c/1/config. */
    char out[4096];
    static const char *const bad[] = {"flow_limit=29", "flow_limit=76", "flow_limit=x", "flow_limit=",
                                      "flow_limit=55&stale_minutes=99999"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(web("POST", "/api/settings", bad[i], out, sizeof out) == 400);
    CHECK(gw.flow_limit_c == 0 && gw.stale_minutes == INSTALL_STALE_MINUTES_DEFAULT);
    rereads = times_logged("RU1234567890: asked to read its config again");
    CHECK(web("POST", "/api/settings", "flow_limit=55", out, sizeof out) == 200);
    run(2);
    CHECK(logged("flow limit 55 C") && times_logged("RU1234567890: asked to read its config again") == rereads + 1);
    CHECK(gw.session.flow_limit_c == 55);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"flow_limit\":55"));
    run_past_save();
    restart_from_flash();
    CHECK(gw.flow_limit_c == 55 && gw.session.flow_limit_c == 55);
}

/* The last z/s write the radio sent, decoded; the device ACKs it. */
static bool zone_write_taken(struct tado_report *r, uint8_t seq, uint32_t counter)
{
    struct coap_msg write;
    if (!radio_job_coap(network_key(), &write) || !coap_path_is(&write, "z/s") ||
        !tado_report_decode(write.payload, write.payload_len, r))
        return false;
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, seq, counter);
    run(1);
    return true;
}

/* The radio sends a POST d/sched, the room's week to be read again; the
 * device ACKs it. */
static bool week_fetch_taken(uint8_t seq, uint32_t counter)
{
    struct coap_msg fetch;
    if (!radio_job_coap(network_key(), &fetch) || fetch.code != COAP_POST || !coap_path_is(&fetch, "d/sched") ||
        fetch.payload_len)
        return false;
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 5), .mid = fetch.mid};
    device_sends_coap(&ack, seq, counter);
    run(1);
    return true;
}

/* Past a week's settle time: exactly one job, the fetch, which the device ACKs. */
static bool a_week_fetch_after_settling(uint8_t seq, uint32_t counter)
{
    int before = jobs;
    for (uint32_t i = 0; i < (GATEWAY_WEEK_SETTLE_MS + 2 * GATEWAY_WEEK_CHECK_MS) / 10 && jobs == before; i++)
        run(1);
    return jobs == before + 1 && week_fetch_taken(seq, counter);
}

static void run_minutes(int minutes)
{
    for (int i = 0; i < minutes * 6000; i++)
        run(1);
}

/* Room 11 in Auto on a Friday schedule around the test clock's start
 * (Friday 2026-11-06 13:00 in Amsterdam): 18 C, 21 C from 13:02, 19 C from
 * 13:05, 19 C again (a block of the same temperature) from 13:08. */
static struct gateway_identity identity_in_auto(void)
{
    struct gateway_identity id = identity_with_room(5000);
    inst.rooms[0].auto_mode = true;
    memcpy(inst.timezone, "CET-1CEST,M3.5.0,M10.5.0/3", sizeof "CET-1CEST,M3.5.0,M10.5.0/3");
    static const char WEEK[] = "00:00=17;00:00=17;00:00=17;00:00=17;"
                               "00:00=18,13:02=21,13:05=19,13:08=19.5;00:00=17;00:00=17";
    CHECK(schedule_parse(WEEK, strlen(WEEK), &inst.rooms[0].schedule));
    return id;
}

/* No clock at the start: a room in Auto gets no write (not its Heat
 * setpoint either) until the time is known; then its block's. */
static void a_room_in_auto_waits_for_the_clock(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    clock_set = false;
    run(200);
    CHECK(jobs == 0 && !gateway_room(&gw, 11)->sched_known);
    clock_set = true;
    run(2);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000));
    CHECK((r.fields & TADO_SETPOINT) && r.setpoint == 1800 && r.on);
    CHECK(logged("room Living: schedule, 18 C"));
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* Each block change writes its temperature; one of the same temperature
 * writes nothing. A setpoint set in Auto holds until the next change, which
 * ends it; a boost runs on over a change. Away, a change writes nothing. */
static void a_room_in_auto_follows_its_schedule(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000) && r.setpoint == 1800);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"mode\":\"auto\"") &&
          strstr(last_on("tado/zone/11/state"), "\"next_change\":\"2026-11-06T12:02:00Z\",\"next_target\":\"21 \xc2\xb0" "C\""));
    CHECK(last_on("homeassistant/sensor/tado_zone_11/next_change/config"));

    /* A setpoint in Auto: held, the Heat setpoint stays 18. */
    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "23", 2, false);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x51, 0x7001));
    CHECK((r.fields & TADO_OVERLAY) && r.overlay && r.overlay_setpoint == 2300 && gateway_room(&gw, 11)->setpoint == 1800);
    CHECK(logged("23.00 C until the schedule's next change"));

    /* 13:02: 21 C, and the hold ends. */
    jobs_before = jobs;
    run_minutes(2);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x52, 0x7002));
    CHECK(r.setpoint == 2100 && !((r.fields & TADO_OVERLAY) && r.overlay) && logged("room Living: schedule, 21 C"));

    /* A boost, then 13:05's 19 C: written under the boost, which runs on. */
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/preset/set", "boost", 5, false);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x53, 0x7003) && r.overlay_setpoint == 2500);
    jobs_before = jobs;
    run_minutes(3);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x54, 0x7004));
    CHECK(r.setpoint == 1900 && r.overlay == TADO_OVERLAY_TIMER && r.overlay_setpoint == 2500);
    CHECK(gateway_boost_left(&gw, 11) > 0 && logged("schedule, 19 C under the boost"));
    gateway_command(&gw, "tado/zone/11/preset/set", "none", 4, false);
    run(100);
    CHECK(zone_write_taken(&r, 0x55, 0x7005));

    /* Away: 13:08's 19.5 C is noted, not written. The devices' own week is
     * the away temperature now: once that settles they are asked to read it,
     * and nothing else goes out. */
    gateway_set_away(&gw, true);
    run(100);
    CHECK(zone_write_taken(&r, 0x56, 0x7006));
    CHECK(a_week_fetch_after_settling(0x57, 0x7007));
    jobs_before = jobs;
    run_minutes(3);
    CHECK(jobs == jobs_before && gateway_room(&gw, 11)->sched_setpoint == 1950);
    /* Home again: the room heats to the block in force. */
    jobs_before = jobs;
    gateway_set_away(&gw, false);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x58, 0x7008) && r.setpoint == 1950);

    /* Heat: its own 18 C again; Auto comes back after a restart. */
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/mode/set", "heat", 4, false);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x59, 0x7009) && r.setpoint == 1800);
    gateway_command(&gw, "tado/zone/11/mode/set", "auto", 4, false);
    run_past_save();
    restart_from_flash();
    CHECK(gateway_room(&gw, 11)->auto_mode);
    CHECK(strcmp(gw.timezone, "CET-1CEST,M3.5.0,M10.5.0/3") == 0);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* A device put in a room before its serial was known: once a request names
 * it, the session learns its kind too (a valve's peers depend on it). */
static void a_member_s_kind_reaches_the_session_when_its_serial_does(void)
{
    struct gateway_identity id = identity_with_room(5000);
    uint8_t valve[8];
    memcpy(valve, device(), 8);
    valve[0] ^= 0x20;
    inst.n_devices = 2;
    inst.devices[1] = (struct install_device){.zone = 11, .serial = ""};
    memcpy(inst.devices[1].eui, valve, 8);
    start(&id);
    run(3);
    const struct session_zone *z = session_zone(&gw.session, 11);
    CHECK(z && z->n_members == 2 && memcmp(z->members[1].eui, valve, 8) == 0 && !z->members[1].valve);
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3c01};
    coap_add_path(&get, "d/VA1111111111/config");
    coap_from(valve, &get, 0x10, 0x100);
    run(3);
    z = session_zone(&gw.session, 11);
    CHECK(z && z->n_members == 2 && memcmp(z->members[1].eui, valve, 8) == 0 && z->members[1].valve);
    inst.n_devices = 1;
}

/* A setpoint held in Auto runs on over a block of the same temperature (a
 * midnight block, or two neighbours alike): it ends at the next block of
 * another temperature, the change Home Assistant shows. */
static void a_hold_runs_on_over_a_block_of_the_same_temperature(void)
{
    struct gateway_identity id = identity_in_auto();
    static const char WEEK[] = "00:00=17;00:00=17;00:00=17;00:00=17;00:00=18,13:02=18,13:04=21;00:00=17;00:00=17";
    CHECK(schedule_parse(WEEK, strlen(WEEK), &inst.rooms[0].schedule));
    start(&id);
    run(3);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000) && r.setpoint == 1800);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"next_change\":\"2026-11-06T12:04:00Z\""));
    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "23", 2, false);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x51, 0x7001) && r.overlay_setpoint == 2300);
    jobs_before = jobs;
    run_minutes(3); /* past 13:02 */
    CHECK(jobs == jobs_before && session_zone(&gw.session, 11)->overlay);
    run_minutes(1); /* 13:04: 21 C, the hold ends */
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x52, 0x7002) && r.setpoint == 2100);
    CHECK(!((r.fields & TADO_OVERLAY) && r.overlay));
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* An Auto room with no device: a setpoint is refused, its Heat one stays. The
 * time zone is set over the API, refused when it would need escaping. */
static void auto_without_a_device_and_the_time_zone_setting(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    uint8_t empty = gateway_add_room(&gw, "Empty");
    CHECK(gateway_set_auto(&gw, empty, true));
    CHECK(!gateway_set_setpoint(&gw, empty, 2300) && gateway_room(&gw, empty)->setpoint == SESSION_DEFAULT_SETPOINT);
    static char out[8192];
    CHECK(web("POST", "/api/settings", "timezone=UTC0", out, sizeof out) == 200 && strcmp(gw.timezone, "UTC0") == 0);
    CHECK(web("POST", "/api/settings", "timezone=a%22b", out, sizeof out) == 400 && strcmp(gw.timezone, "UTC0") == 0);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"timezone\":\"UTC0\"") &&
          strstr(out, "\"timezone_name\":\"\""));
    /* The zone's name goes with its rule, kept in flash for the page to show. */
    static const char CET[] = "timezone=CET-1CEST%2CM3.5.0%2CM10.5.0%2F3&timezone_name=";
    CHECK(web("POST", "/api/settings", "timezone=CET-1CEST%2CM3.5.0%2CM10.5.0%2F3&timezone_name=Europe%2FAmsterdam", out, sizeof out) == 200 &&
          strcmp(gw.timezone, "CET-1CEST,M3.5.0,M10.5.0/3") == 0 && strcmp(gw.timezone_name, "Europe/Amsterdam") == 0 &&
          logged("time zone Europe/Amsterdam (CET-1CEST,M3.5.0,M10.5.0/3)"));
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"timezone_name\":\"Europe/Amsterdam\""));
    run_past_save();
    restart_from_flash();
    CHECK(strcmp(gw.timezone, "CET-1CEST,M3.5.0,M10.5.0/3") == 0 && strcmp(gw.timezone_name, "Europe/Amsterdam") == 0);
    char body[160];
    snprintf(body, sizeof body, "%sEurope%%2FParis", CET); /* the same rule, another name */
    CHECK(web("POST", "/api/settings", body, out, sizeof out) == 200 && strcmp(gw.timezone_name, "Europe/Paris") == 0);
    snprintf(body, sizeof body, "%sEurope%%22Paris", CET);
    CHECK(web("POST", "/api/settings", body, out, sizeof out) == 400 && strcmp(gw.timezone_name, "Europe/Paris") == 0);
    snprintf(body, sizeof body, "%s%.*s", CET, INSTALL_TIMEZONE_MAX + 1, "America/Argentina/ComodRivadavia/and/much/more/beyond");
    CHECK(web("POST", "/api/settings", body, out, sizeof out) == 400 && strcmp(gw.timezone_name, "Europe/Paris") == 0);
    CHECK(web("POST", "/api/settings", "stale_minutes=10&timezone_name=Europe%2FBerlin", out, sizeof out) == 400 &&
          gw.stale_minutes != 10 && strcmp(gw.timezone_name, "Europe/Paris") == 0); /* a name goes with its rule */
    /* A rule without a name (an older page, or typed): no name, the rule shows. */
    CHECK(web("POST", "/api/settings", "timezone=UTC0", out, sizeof out) == 200 && gw.timezone_name[0] == '\0');
    gateway_set_timezone(&gw, "", NULL);
    memset(&inst.timezone, 0, sizeof inst.timezone);
    memset(&inst.timezone_name, 0, sizeof inst.timezone_name);
}

/* A schedule over MQTT: a bad one is refused and the old one stays; a good
 * one is kept, published back retained and run at once. */
static void a_schedule_comes_over_mqtt(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000));
    const char *bad = "00:00=17";
    gateway_command(&gw, "tado/zone/11/schedule/set", bad, strlen(bad), false);
    CHECK(logged("tado/zone/11/schedule/set refused") && gateway_room(&gw, 11)->schedule.day[4].n == 4);
    static const char WEEK[] = "00:00=20;00:00=20;00:00=20;00:00=20;00:00=20;00:00=20;00:00=20";
    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/schedule/set", WEEK, strlen(WEEK), false);
    CHECK(strcmp(last_on("tado/zone/11/schedule"), WEEK) == 0);
    CHECK(a_job_within(jobs_before) && zone_write_taken(&r, 0x51, 0x7001) && r.setpoint == 2000);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"next_target\":\"none\""));
    /* Saved on its own at once, the installation not with it; it comes
     * back at a restart. */
    CHECK(schedule_saves == 1 && install_saves == 0);
    saved = inst; /* the installation as flash held it from before */
    restart_from_flash();
    char text[SCHEDULE_TEXT_MAX];
    size_t tn = schedule_format(&gateway_room(&gw, 11)->schedule, text, sizeof text);
    CHECK(tn == strlen(WEEK) && memcmp(text, WEEK, tn) == 0);

    /* The same week again, as Home Assistant's sync sends it each hour: it
     * is echoed, which the sync waits for, and nothing else happens. */
    size_t published_before = n_published;
    jobs_before = jobs;
    int saves_before = schedule_saves;
    gateway_command(&gw, "tado/zone/11/schedule/set", WEEK, strlen(WEEK), false);
    run(40); /* past the 30 s after which a new week is offered to the devices */
    CHECK(n_published > published_before && strcmp(published[published_before].topic, "tado/zone/11/schedule") == 0 &&
          strcmp(published[published_before].payload, WEEK) == 0);
    CHECK(jobs == jobs_before);
    CHECK(schedule_saves == saves_before);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The valve's controller run by the gateway (docs/PLAN.md "Virtual devices",
 * phase A): on the device's temperature, and on one sent over MQTT once the
 * room is measured by the gateway, fresh for 30 minutes; stepped once a
 * minute, starting over on a new source; 0 with no target. Nothing goes on
 * air for it yet. */
static void the_gateway_runs_a_rooms_controller(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    static char out[8192];
    /* The sensor, its owner, reports 18.66 C and 56.5 %; the room holds 18.00. */
    static const uint8_t sen[] = {0x01, 0x2d, 0x02, 0x07, 0x4a, 0x01, 0x35, 0x02, 0x02, 0x35};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x2301, .payload = sen, .payload_len = sizeof sen};
    coap_add_path(&put, "d/SU9876543210/sen");
    device_sends_coap(&put, 0x31, 0x910);
    run(1);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    struct gateway_room *r = gateway_room(&gw, 11);
    CHECK(r->ctl_source == GATEWAY_MEASURE_DEVICE && r->ctl_demand == 0); /* warm enough */
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"controller\":{\"demand\":0,\"on\":\"device\"}") &&
          !strstr(out, "measured_by"));

    /* A temperature sent for it waits until the room is measured by the gateway. */
    gateway_command(&gw, "tado/zone/11/temperature/set", "17.5", 4, false);
    CHECK(r->has_sent_temp && r->sent_temp == 1750);
    gateway_command(&gw, "tado/zone/11/temperature/set", "abc", 3, false);
    gateway_command(&gw, "tado/zone/11/temperature/set", "51", 2, false);
    CHECK(r->sent_temp == 1750);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_DEVICE);
    CHECK(web("POST", "/api/rooms/11/measure", "by=sideways", out, sizeof out) == 400 &&
          web("POST", "/api/rooms/11/measure", "", out, sizeof out) == 400 &&
          web("POST", "/api/rooms/11/measure", "by=device%ZZ", out, sizeof out) == 400 && !r->gateway_measures);
    CHECK(web("POST", "/api/rooms/11/measure", "by=gateway", out, sizeof out) == 200 && r->gateway_measures &&
          logged("room Living: measured by the gateway"));
    gateway_command(&gw, "tado/zone/11/temperature/set", "17.5", 4, false); /* sent again, as a sender does */
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    /* 18.00 against 17.50: Kp 1000*50/2000 = 25, Ki 500*50/30000 = 0.83: 26 %. */
    CHECK(r->ctl_source == GATEWAY_MEASURE_SENT && r->ctl_demand == 26);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_demand == 27); /* the integrator grows: 25 + 1.67 */
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"measured_by\":\"gateway\"") &&
          strstr(out, "\"sent_temperature\":17.50,\"sent_age_s\":120") && strstr(out, "\"controller\":{\"demand\":27,\"on\":\"sent\"}"));

    /* An open window: no target, no heat, and it starts over. */
    gateway_command(&gw, "tado/zone/11/window/set", "open", 4, false);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_demand == 0 && r->ctl.n == 0);
    gateway_command(&gw, "tado/zone/11/window/set", "reset", 5, false);

    /* Not sent again for 30 minutes: the device's temperature again. */
    clock_ms += GATEWAY_SENT_TEMP_MAX_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_DEVICE && r->ctl_demand == 0 && !r->has_sent_temp); /* forgotten */
    gateway_command(&gw, "tado/zone/11/temperature/set", "18", 2, false);
    gateway_command(&gw, "tado/zone/11/temperature/set", "none", 4, false);
    CHECK(!r->has_sent_temp);
    /* The device silent for over an hour: no temperature, no heat. */
    clock_ms += GATEWAY_DEVICE_TEMP_MAX_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_NONE && r->ctl_demand == 0);
    /* Nor its humidity: the room's goes, not shown as current. */
    CHECK(!(r->r.fields & TADO_HUMIDITY));
    run(1);
    CHECK(last_on("tado/zone/11/state") && !strstr(last_on("tado/zone/11/state"), "humidity"));

    /* Kept in flash; the temperature itself is not. */
    run_past_save();
    restart_from_flash();
    r = gateway_room(&gw, 11);
    CHECK(r->gateway_measures && !r->has_sent_temp);
    CHECK(web("POST", "/api/rooms/11/measure", "by=device", out, sizeof out) == 200 && !r->gateway_measures);

    /* A zone above 99 is never measured by the gateway, not even from flash. */
    struct install big = {.n_rooms = 1, .rooms = {{.zone = 120, .name = "Big", .gateway_measures = true}}};
    static uint8_t blob[INSTALL_MAX_BLOB];
    size_t n = install_encode(&big, blob, sizeof blob);
    struct install back;
    CHECK(n && install_decode(blob, n, &back) && back.n_rooms == 1 && !back.rooms[0].gateway_measures);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* Phase B: the gateway owns a room it measures, on air, only when asked;
 * the room's demand is then its controller's, in Home Assistant too, and its
 * measure goes to the room's device; turned off it goes back, and measured
 * by its device turns it off. Kept in flash. */
static void the_gateway_drives_a_room_it_measures_only_when_asked(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    static char out[8192];
    struct gateway_room *r = gateway_room(&gw, 11);
    CHECK(web("POST", "/api/rooms/11/measure", "drive=1", out, sizeof out) == 400 && !r->gateway_drives);
    CHECK(web("POST", "/api/rooms/11/measure", "by=gateway&drive=2", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11/measure", "by=gateway", out, sizeof out) == 200 && !r->gateway_drives &&
          !session_zone(&gw.session, 11)->owned); /* measured alone: nothing on air */
    gateway_command(&gw, "tado/zone/11/temperature/set", "17.5", 4, false);
    CHECK(web("POST", "/api/rooms/11/measure", "drive=1", out, sizeof out) == 200 && r->gateway_drives &&
          session_zone(&gw.session, 11)->owned && logged("room Living: the gateway owns it now"));
    CHECK(session_zone(&gw.session, 11)->has_measure); /* at once: the thermostat may register any moment */
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"driven\":true"));

    gateway_command(&gw, "tado/zone/11/temperature/set", "17.5", 4, false);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_demand == 26 && session_zone(&gw.session, 11)->has_measure);
    CHECK(r->r.demand == 26 && (r->r.fields & TADO_DEMAND)); /* the room's demand is ours */
    run(1);
    CHECK(last_on("tado/zone/11/state") && strstr(last_on("tado/zone/11/state"), "\"demand\":26"));

    /* The sensor gone: never the measure it pushed, read back from its
     * device as the zone's (4060); the device's own reading, or none. */
    static const uint8_t zone_temp[] = {0x40, 0x60, 0x02, 0x06, 0xd6}; /* 17.50, ours */
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x2311, .payload = zone_temp,
                           .payload_len = sizeof zone_temp};
    coap_add_path(&put, "z/p");
    device_sends_coap(&put, 0x31, 0x911);
    run(1);
    gateway_command(&gw, "tado/zone/11/temperature/set", "none", 4, false);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_NONE && r->ctl_demand == 0 && r->r.demand == 0);

    run_past_save();
    restart_from_flash();
    r = gateway_room(&gw, 11);
    CHECK(r->gateway_drives && session_zone(&gw.session, 11)->owned);

    CHECK(web("POST", "/api/rooms/11/measure", "by=device", out, sizeof out) == 200 && !r->gateway_measures &&
          !r->gateway_drives && !session_zone(&gw.session, 11)->owned && logged("room Living: its device owns it again"));
    struct install one = {.n_rooms = 1, .rooms = {{.zone = 11, .name = "One", .gateway_drives = true}}};
    static uint8_t blob[INSTALL_MAX_BLOB];
    size_t n = install_encode(&one, blob, sizeof blob);
    struct install back;
    CHECK(n && install_decode(blob, n, &back) && !back.rooms[0].gateway_drives); /* never without measured */
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The weather curve (freedo DefaultFlowAt): the flow limit lowered by
 * 3.2 + 0.33 x outdoor C, the cut 0-8 C, never below 30 C; served from the
 * outdoor sensor's topic once on, moved by a whole degree and at most every
 * 30 minutes, back to the full limit without a reading for an hour. */
static void the_flow_limit_follows_the_weather_curve(void)
{
    /* The curve itself, as freedo's tests have it. */
    CHECK(gateway_flow_curve(60, -1500) == 60);  /* cut 3.2 - 4.95 < 0: none */
    CHECK(gateway_flow_curve(60, 0) == 57);      /* 3.2 */
    CHECK(gateway_flow_curve(60, 1000) == 53);   /* 6.5 rounds to 7 */
    CHECK(gateway_flow_curve(60, 2500) == 52);   /* the 8 C plateau */
    CHECK(gateway_flow_curve(35, 2500) == 30);   /* never below 30 */
    CHECK(gateway_flow_curve_centi(60, 1000) == 5350);

    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    static char out[8192];
    CHECK(web("POST", "/api/settings", "flow_limit=60&outdoor_topic=zigbee2mqtt%2FOutside", out, sizeof out) == 200);
    CHECK(web("POST", "/api/settings", "flow_curve=2", out, sizeof out) == 400);
    CHECK(web("POST", "/api/settings", "flow_curve=1", out, sizeof out) == 200 && gw.flow_curve);
    /* Retained: its age unknown, not taken. Then a live reading below zero. */
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":4.2}", 19, true);
    CHECK(!gw.has_outdoor);
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"battery\":90,\"temperature\":-2.5}", 33, false);
    CHECK(gw.has_outdoor && gw.outdoor == -250);
    clock_ms += 60000;
    run(1);
    CHECK(gw.served_flow_c == 58 && gw.session.flow_limit_c == 58); /* cut 3.2 - 0.83 = 2.4: 2 */
    CHECK(logged("flow limit 58 C from the weather curve at -2.50 C outside"));
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"flow_curve\":true,\"flow_served\":58") &&
          strstr(out, "\"outdoor\":-2.50"));
    run(1);
    CHECK(last_on("tado/gateway/state") && strstr(last_on("tado/gateway/state"), "\"outdoor\":-2.50,\"flow_limit\":58"));
    CHECK(last_on("homeassistant/sensor/tado_gateway/outdoor/config") &&
          strstr(last_on("homeassistant/sensor/tado_gateway/outdoor/config"), "\"name\":\"Outdoor temperature\""));

    /* Warmer by 10 C within the half hour: held, then moved. */
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":7.5}", 19, false);
    clock_ms += 60000;
    run(1);
    CHECK(gw.served_flow_c == 58);
    clock_ms += GATEWAY_FLOW_MIN_INTERVAL_MS;
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":7.5}", 19, false);
    run(1);
    CHECK(gw.served_flow_c == 54); /* cut 3.2 + 2.475 = 5.7: 6 */
    /* Less than a degree off: kept, however long. */
    clock_ms += GATEWAY_FLOW_MIN_INTERVAL_MS;
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":9}", 17, false);
    run(1);
    CHECK(gw.served_flow_c == 54); /* exact 54.83 */

    /* No reading for an hour: the full limit, at once. */
    clock_ms += GATEWAY_OUTDOOR_MAX_MS + 60000;
    run(1);
    CHECK(!gw.has_outdoor && gw.served_flow_c == 60 && logged("flow limit 60 C: no outdoor reading for the weather curve"));
    /* Back within the half hour: it waits its turn (a sensor that comes and
     * goes must not have the thermostat read its config every minute). */
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":-2.5}", 20, false);
    clock_ms += 60000;
    run(1);
    CHECK(gw.served_flow_c == 60);
    clock_ms += GATEWAY_FLOW_MIN_INTERVAL_MS;
    gateway_command(&gw, "zigbee2mqtt/Outside", "{\"temperature\":-2.5}", 20, false);
    run(1);
    CHECK(gw.served_flow_c == 58);
    /* A new maximum: the curve's value under it at once, one move. */
    CHECK(web("POST", "/api/settings", "flow_limit=55", out, sizeof out) == 200 && gw.served_flow_c == 53 &&
          times_logged("flow limit 53 C from the weather curve") == 1);

    /* Kept in flash: the switch and the topic. */
    run_past_save();
    restart_from_flash();
    CHECK(gw.flow_curve && strcmp(gw.outdoor_topic, "zigbee2mqtt/Outside") == 0 && gw.served_flow_c == 55);
    CHECK(web("POST", "/api/settings", "outdoor_topic=a%2B", out, sizeof out) == 400); /* no wildcards */
    n_published = 0; /* the record holds 64 */
    CHECK(web("POST", "/api/settings", "flow_limit=0&flow_curve=0&outdoor_topic=", out, sizeof out) == 200 &&
          !gw.outdoor_topic[0] && !gw.flow_curve);
    run(1); /* neither means anything now: out of Home Assistant */
    CHECK(last_on("homeassistant/sensor/tado_gateway/outdoor/config") &&
          !last_on("homeassistant/sensor/tado_gateway/outdoor/config")[0] &&
          !last_on("homeassistant/sensor/tado_gateway/flow_limit/config")[0]);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* A room's temperature read from a sensor's own topic, as Zigbee2MQTT
 * publishes it: JSON with "temperature", fresh for two hours, gone when its
 * availability says offline; a retained reading is too old to trust. */
static void a_rooms_temperature_from_a_zigbee2mqtt_topic(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    static char out[8192];
    struct gateway_room *r = gateway_room(&gw, 11);
    uint32_t gen = gw.measure_topics_gen;
    CHECK(web("POST", "/api/rooms/11/measure", "topic=zigbee2mqtt%2Fliving%2B", out, sizeof out) == 400 &&
          !r->measure_topic[0] && gw.measure_topics_gen == gen); /* a wildcard */
    CHECK(web("POST", "/api/rooms/11/measure", "topic=tado%2Fzone%2F11%2Ftemperature%2Fset", out, sizeof out) == 400 &&
          !r->measure_topic[0]); /* the gateway's own */
    CHECK(web("POST", "/api/rooms/11/measure", "by=gateway&topic=zigbee2mqtt%2FLiving%20sensor", out, sizeof out) == 200 &&
          r->gateway_measures && strcmp(r->measure_topic, "zigbee2mqtt/Living sensor") == 0 && gw.measure_topics_gen == gen + 1 &&
          logged("room Living: its temperature from zigbee2mqtt/Living sensor"));
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"measure_topic\":\"zigbee2mqtt/Living sensor\""));

    static const char RETAINED[] = "{\"temperature\":15.5}", LIVE[] = "{\"battery\":90,\"humidity\":51.2,\"temperature\":19.25}";
    gateway_command(&gw, "zigbee2mqtt/Living sensor", RETAINED, sizeof RETAINED - 1, true);
    CHECK(!r->has_sent_temp);
    gateway_command(&gw, "zigbee2mqtt/Living sensor", LIVE, sizeof LIVE - 1, false);
    CHECK(r->has_sent_temp && r->sent_temp == 1925 && r->sent_max_ms == GATEWAY_TOPIC_TEMP_MAX_MS);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_SENT); /* 18.00 against 19.25: no heat */
    clock_ms += GATEWAY_SENT_TEMP_MAX_MS + ZONECTL_STEP_MS; /* past what a sent one gets, not a topic's */
    run(1);
    CHECK(r->has_sent_temp && r->ctl_source == GATEWAY_MEASURE_SENT);

    /* Offline, also retained, ends it; online does not bring it back. */
    gateway_command(&gw, "zigbee2mqtt/Living sensor/availability", "{\"state\":\"offline\"}", 19, true);
    CHECK(!r->has_sent_temp);
    gateway_command(&gw, "zigbee2mqtt/Living sensor", LIVE, sizeof LIVE - 1, false);
    gateway_command(&gw, "zigbee2mqtt/Living sensor/availability", "online", 6, false);
    CHECK(r->has_sent_temp);
    gateway_command(&gw, "zigbee2mqtt/Other sensor", "{\"temperature\":30}", 18, false);
    CHECK(r->sent_temp == 1925); /* another topic is not the room's */
    /* Offline is the topic's: a reading sent to temperature/set stays. */
    gateway_command(&gw, "tado/zone/11/temperature/set", "20", 2, false);
    gateway_command(&gw, "zigbee2mqtt/Living sensor/availability", "offline", 7, false);
    CHECK(r->has_sent_temp && r->sent_temp == 2000);

    /* Zigbee2MQTT's sensors, from a scan of its device list, offered as topics. */
    struct z2m_scan scan;
    z2m_scan_start(&scan);
    static const char LIST[] = "[{\"friendly_name\":\"Badkamer\",\"definition\":{\"exposes\":[{\"property\":\"temperature\"}]}}]";
    z2m_scan_feed(&scan, LIST, sizeof LIST - 1);
    gateway_set_sensors(&gw, &scan);
    CHECK(web("GET", "/api/sensors", "", out, sizeof out) == 200 && strcmp(out, "{\"topics\":[\"zigbee2mqtt/Badkamer\"],\"more\":false}") == 0);

    /* The topic kept in flash, its reading not; clearing it forgets both. */
    run_past_save();
    restart_from_flash();
    r = gateway_room(&gw, 11);
    CHECK(strcmp(r->measure_topic, "zigbee2mqtt/Living sensor") == 0 && !r->has_sent_temp);
    CHECK(web("POST", "/api/rooms/11/measure", "topic=", out, sizeof out) == 200 && !r->measure_topic[0] && r->gateway_measures);

    /* A sensor that reports the zone's own temperature (4060) is the room's measure too. */
    gateway_set_room_measured(&gw, 11, false);
    static const uint8_t zone_t[] = {0x40, 0x60, 0x02, 0x06, 0xd6}; /* 17.50 */
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x2401, .payload = zone_t, .payload_len = sizeof zone_t};
    coap_add_path(&put, "h/4242/z/11/act");
    device_sends_coap(&put, 0x32, 0x920);
    run(1);
    clock_ms += ZONECTL_STEP_MS;
    run(1);
    CHECK(r->ctl_source == GATEWAY_MEASURE_DEVICE && r->ctl_demand == 26); /* as from a sent 17.50 */
    /* Each by its own age: the zone's gone stale while its own still comes, its own serves. */
    static const uint8_t own_t[] = {0x01, 0x2d, 0x02, 0x07, 0x08}; /* 18.00 */
    for (int i = 0; i < 7; i++) {
        clock_ms += 10 * ZONECTL_STEP_MS;
        struct coap_msg sen = {.type = COAP_CON, .code = COAP_PUT, .mid = (uint16_t)(0x2410 + i), .payload = own_t, .payload_len = sizeof own_t};
        coap_add_path(&sen, "d/SU9876543210/sen");
        device_sends_coap(&sen, (uint8_t)(0x33 + i), 0x930u + (uint32_t)i);
        run(1);
    }
    CHECK(r->ctl_source == GATEWAY_MEASURE_DEVICE && r->ctl.hist[r->ctl.n - 1] == 1800); /* its own, not the old 17.50 */
    /* A deleted room's topic is not heard any more. */
    gateway_set_room_measure_topic(&gw, 11, "zigbee2mqtt/Living sensor");
    uint32_t before = gw.measure_topics_gen;
    CHECK(gateway_delete_room(&gw, 11) && gw.measure_topics_gen == before + 1);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* A room whose week comes from elsewhere: its source named over MQTT, kept in
 * flash and shown on the page, which may not edit the week then; "none" from
 * either side ends it. */
static void a_week_from_mqtt_locks_the_page_editor(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    static char out[8192];
    static const char *const bad[] = {"",   "   ",          "Node \"RED\"", "C:\\week", "Home\nAssistant",
                                      "Kl\xe9\x61" /* Latin-1 */, "Caf\xc3" /* cut off */, "\xed\xa0\x80" /* a surrogate */,
                                      "\xc0\xaf" /* overlong */};
    char too_long[INSTALL_SOURCE_MAX + 2];
    memset(too_long, 'a', sizeof too_long - 1);
    too_long[sizeof too_long - 1] = '\0';
    for (size_t i = 0; i <= sizeof bad / sizeof bad[0]; i++) {
        const char *b = i < sizeof bad / sizeof bad[0] ? bad[i] : too_long;
        gateway_command(&gw, "tado/zone/11/source/set", b, strlen(b), false);
        CHECK(gateway_room(&gw, 11)->source[0] == '\0');
    }
    too_long[INSTALL_SOURCE_MAX] = '\0'; /* the longest there may be */
    gateway_command(&gw, "tado/zone/11/source/set", too_long, strlen(too_long), false);
    CHECK(strcmp(gateway_room(&gw, 11)->source, too_long) == 0);
    CHECK(gateway_set_room_source(&gw, 11, " None ", 6) && gateway_room(&gw, 11)->source[0] == '\0');
    const char *spaced = "  Woonkamer \xc3\xa9\xf0\x9f\x94\xa5 ";
    CHECK(gateway_set_room_source(&gw, 11, spaced, strlen(spaced)) &&
          strcmp(gateway_room(&gw, 11)->source, "Woonkamer \xc3\xa9\xf0\x9f\x94\xa5") == 0); /* UTF-8, spaces dropped */
    CHECK(gateway_set_room_source(&gw, 11, "NONE", 4) && gateway_room(&gw, 11)->source[0] == '\0');
    const char *src = "Home Assistant";
    gateway_command(&gw, "tado/zone/11/source/set", src, strlen(src), false);
    CHECK(strcmp(gateway_room(&gw, 11)->source, src) == 0 && logged("room Living: its week comes from Home Assistant"));
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"source\":\"Home Assistant\""));
    const char *week = "schedule=00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20%3B"
                       "00%3A00%3D20";
    struct schedule held = gateway_room(&gw, 11)->schedule;
    CHECK(web("POST", "/api/rooms/11/schedule", week, out, sizeof out) == 409 &&
          memcmp(&gateway_room(&gw, 11)->schedule, &held, sizeof held) == 0);
    /* The source's own week still comes in. */
    static const char WEEK[] = "00:00=19;00:00=19;00:00=19;00:00=19;00:00=19;00:00=19;00:00=19";
    gateway_command(&gw, "tado/zone/11/schedule/set", WEEK, strlen(WEEK), false);
    CHECK(gateway_room(&gw, 11)->schedule.day[0].b[0].setpoint == 1900);

    run_past_save();
    restart_from_flash();
    CHECK(strcmp(gateway_room(&gw, 11)->source, src) == 0);
    CHECK(web("POST", "/api/rooms/11/source", "source=a%22b", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11/source", "source=none", out, sizeof out) == 200 &&
          gateway_room(&gw, 11)->source[0] == '\0' && logged("room Living: its week is edited here again"));
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && !strstr(out, "\"source\""));
    CHECK(web("POST", "/api/rooms/11/schedule", week, out, sizeof out) == 200);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The page's API for a room's week and mode: the week read and written in
 * the text form (form-encoded), a bad one refused with the old kept; mode
 * auto and heat, refused with off or as anything else. */
static void a_schedule_and_mode_over_the_page_api(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    static char out[8192];
    CHECK(web("GET", "/api/rooms/11/schedule", "", out, sizeof out) == 200 &&
          strstr(out, "\"schedule\":\"00:00=17;00:00=17;00:00=17;00:00=17;00:00=18,13:02=21,13:05=19,13:08=19.5;"));
    CHECK(web("GET", "/api/rooms/12/schedule", "", out, sizeof out) == 404);
    CHECK(web("GET", "/api/rooms/11", "", out, sizeof out) == 404);
    CHECK(web("GET", "/api/rooms", "", out, sizeof out) == 404);
    CHECK(web("GET", "/api/rooms/11/delete", "", out, sizeof out) == 404 && gateway_room(&gw, 11));
    /* The next change in the home's time, today's without a day. */
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 &&
          strstr(out, "\"next_at\":\"13:02\",\"next_setpoint\":2100") && strstr(out, "\"day_blocks\":12"));
    /* 00:00=20,06:30=off on Monday, 20 the rest of the week */
    const char *week = "schedule=00%3A00%3D20%2C06%3A30%3Doff%3B00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20%3B"
                       "00%3A00%3D20%3B00%3A00%3D20%3B00%3A00%3D20";
    CHECK(web("POST", "/api/rooms/11/schedule", week, out, sizeof out) == 200);
    CHECK(gateway_room(&gw, 11)->schedule.day[0].n == 2 && gateway_room(&gw, 11)->schedule.day[0].b[1].setpoint == 0);
    CHECK(web("POST", "/api/rooms/11/schedule", "schedule=00%3A00%3D20", out, sizeof out) == 400);
    CHECK(gateway_room(&gw, 11)->schedule.day[0].n == 2);
    CHECK(web("POST", "/api/rooms/11", "mode=heat", out, sizeof out) == 200 && !gateway_room(&gw, 11)->auto_mode);
    CHECK(web("POST", "/api/rooms/11", "mode=auto", out, sizeof out) == 200 && gateway_room(&gw, 11)->auto_mode);
    CHECK(web("POST", "/api/rooms/11", "mode=cool", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11", "mode=heat&off=1", out, sizeof out) == 400 && gateway_room(&gw, 11)->auto_mode);
    /* A mode says what a setpoint means and turns the room on: not together. */
    uint16_t own = gateway_room(&gw, 11)->setpoint;
    CHECK(web("POST", "/api/rooms/11", "mode=heat&setpoint=22", out, sizeof out) == 400 &&
          gateway_room(&gw, 11)->auto_mode && gateway_room(&gw, 11)->setpoint == own);
    CHECK(web("POST", "/api/rooms/11", "mode=heat&boost=1", out, sizeof out) == 400 && gateway_boost_left(&gw, 11) == 0);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"auto\":true") &&
          strstr(out, "\"next_at\":\"Mon 06:30\",\"next_setpoint\":0"));
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The next change is found by the calendar, in local time: from Saturday
 * 2027-03-27 noon (winter time) the next Monday 07:00 comes after the
 * switch to summer time on the Sunday, so it is 05:00 UTC, not 06:00. */
static void the_next_change_counts_summer_time(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    CHECK(gateway_set_timezone(&gw, "CET-1CEST,M3.5.0,M10.5.0/3", NULL));
    CHECK(!gateway_set_timezone(&gw, "CET\"1", NULL) && !gateway_set_timezone(&gw, "a&b", NULL));
    struct schedule s;
    static const char WEEK[] = "00:00=17,07:00=20;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17;00:00=17";
    CHECK(schedule_parse(WEEK, strlen(WEEK), &s) && gateway_set_schedule(&gw, 11, &s));
    /* Saturday 2027-03-27 12:00 local (11:00 UTC): next Monday 07:00 CEST = 05:00 UTC. */
    struct tm t = {.tm_year = 127, .tm_mon = 2, .tm_mday = 27, .tm_hour = 12, .tm_isdst = -1};
    time_t sat = mktime(&t);
    unix_base = (uint32_t)sat - clock_ms / 1000u; /* the clock jumps there */
    run(1);
    CHECK(gateway_room(&gw, 11)->sched_has_next && gateway_room(&gw, 11)->sched_next_unix == 1806296400u);
    gateway_set_timezone(&gw, "", NULL);
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The device GETs a week (path under our home when it starts with "z/"),
 * block 0 in 128 bytes, with etag when not NULL; *a is the answer. */
static bool week_read(const char *path, const uint8_t *etag, uint16_t mid, uint8_t seq, uint32_t counter,
                      struct coap_msg *a)
{
    char full[48];
    if (path[0] == 'z')
        snprintf(full, sizeof full, "h/%lu/%s", (unsigned long)gw.id.home_id, path);
    else
        snprintf(full, sizeof full, "%s", path);
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = mid};
    if (etag)
        coap_add_option(&get, COAP_OPT_ETAG, etag, TADO_ETAG_LEN);
    coap_add_path(&get, full);
    static const uint8_t block0 = 0x03;
    coap_add_option(&get, COAP_OPT_BLOCK2, &block0, 1);
    int before = jobs;
    device_sends_coap(&get, seq, counter);
    run(1);
    return a_job_within(before) && radio_job_coap(network_key(), a) && a->mid == mid;
}

/* The answer is block 0 of the week the room's devices run on their own,
 * under its ETag (tag). */
static bool answers_week(const struct coap_msg *a, const struct schedule *week, uint8_t tag[TADO_ETAG_LEN])
{
    uint8_t doc[SCHEDULE_DEVICE_MAX];
    size_t n = schedule_device_document(week, doc, sizeof doc);
    tado_etag(doc, n, tag);
    const struct coap_option *e = coap_find(a, COAP_OPT_ETAG);
    size_t first = n < 64 ? n : 64;
    return a->code == COAP_CODE(2, 5) && e && e->len == TADO_ETAG_LEN && memcmp(e->value, tag, TADO_ETAG_LEN) == 0 &&
           a->payload_len == first && memcmp(a->payload, doc, first) == 0;
}

/* The largest week, seven different days of the most blocks, is served
 * whole (several blocks of 64), not 2.03 for one that does not fit. */
static void the_largest_week_reaches_the_devices(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000));
    struct schedule big;
    memset(&big, 0, sizeof big);
    for (size_t d = 0; d < SCHEDULE_DAYS; d++) {
        big.day[d].n = SCHEDULE_DAY_BLOCKS;
        for (size_t i = 0; i < SCHEDULE_DAY_BLOCKS; i++)
            big.day[d].b[i] = (struct schedule_block){(uint16_t)(i * 115 + d), (uint16_t)(2000 + 25 * i + d)};
        big.day[d].b[0].start = 0;
    }
    uint8_t doc[SCHEDULE_DEVICE_MAX], tag[TADO_ETAG_LEN];
    CHECK(schedule_device_document(&big, doc, sizeof doc) > 800);
    CHECK(gateway_set_schedule(&gw, 11, &big));
    struct coap_msg a;
    CHECK(week_read("z/11/sched", NULL, 0x3201, 0x51, 0x7001, &a) && answers_week(&a, &big, tag));
}

/* The devices' own week (02b3 on, h/<home>/z/<N>/sched): in Auto the room's
 * schedule, else what it does now all week; their clock is the home's offset
 * from UTC (02b2), DST included. A device is asked to read the week once
 * after its first config read, and again when the week moves. */
static void the_devices_hold_the_rooms_week(void)
{
    struct gateway_identity id = identity_in_auto();
    start(&id);
    run(3);
    struct tado_report r;
    CHECK(a_job_within(0) && zone_write_taken(&r, 0x50, 0x7000));
    CHECK(logged("the devices' clock: UTC+60 min")); /* Amsterdam in November */

    /* Auto: its schedule, on its zone's path and on its own. */
    struct coap_msg a;
    uint8_t tag[TADO_ETAG_LEN];
    CHECK(week_read("z/11/sched", NULL, 0x3201, 0x51, 0x7001, &a) && answers_week(&a, &gateway_room(&gw, 11)->schedule, tag));
    CHECK(logged("SU9876543210 reads its room's week"));
    CHECK(week_read("d/SU9876543210/sched", NULL, 0x3202, 0x52, 0x7002, &a) &&
          answers_week(&a, &gateway_room(&gw, 11)->schedule, tag));
    /* It holds that one: 2.03, keep it. */
    CHECK(week_read("z/11/sched", tag, 0x3203, 0x53, 0x7003, &a) && a.code == COAP_CODE(2, 3) && !a.payload_len);
    /* A zone of no room of ours: 2.03 as before. */
    CHECK(week_read("z/12/sched", NULL, 0x3204, 0x54, 0x7004, &a) && a.code == COAP_CODE(2, 3));

    /* Its config turns the week on, on the home's clock; that first read
     * also has it fetch the week once its changes settle, a later one not. */
    int before = jobs;
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3205};
    coap_add_path(&get, "d/SU9876543210/config");
    device_sends_coap(&get, 0x55, 0x7005);
    run(1);
    static const struct tado_zone_role owner11 = {TADO_ROLE_OWNER, 11};
    struct tado_device_doc sd = {.shape = TADO_DOC_SENSOR, .home_id = gw.id.home_id, .offline_schedule = 1,
                                 .has_utc_offset = true, .utc_offset_min = 60, .roles = &owner11, .n_roles = 1};
    uint8_t want[64];
    size_t wn = tado_device_document(want, sizeof want, &sd);
    CHECK(a_job_within(before) && radio_job_coap(network_key(), &a) && a.code == COAP_CODE(2, 5));
    CHECK_BYTES(a.payload, a.payload_len, want, wn);
    CHECK(a_week_fetch_after_settling(0x56, 0x7006));
    get.mid = 0x3206;
    before = jobs;
    device_sends_coap(&get, 0x57, 0x7007);
    run_minutes(1);
    CHECK(jobs == before + 1); /* its answer alone */

    /* Heat: its own 18 C all week, and the devices are asked to read it. */
    before = jobs;
    gateway_command(&gw, "tado/zone/11/mode/set", "heat", 4, false);
    CHECK(a_job_within(before) && zone_write_taken(&r, 0x58, 0x7008));
    struct schedule heat;
    schedule_all_day(&heat, 1800);
    CHECK(week_read("z/11/sched", NULL, 0x3207, 0x59, 0x7009, &a) && answers_week(&a, &heat, tag));
    CHECK(a_week_fetch_after_settling(0x5a, 0x700a));
    /* Off: off all week. */
    gateway_set_off(&gw, 11, true);
    struct schedule off;
    schedule_all_day(&off, SCHEDULE_OFF);
    before = jobs;
    CHECK(a_job_within(before) && zone_write_taken(&r, 0x5b, 0x700b));
    CHECK(week_read("z/11/sched", NULL, 0x3208, 0x5c, 0x700c, &a) && answers_week(&a, &off, tag));

    /* Summer time: the devices' clock moves with it. */
    struct tm t = {.tm_year = 127, .tm_mon = 2, .tm_mday = 28, .tm_hour = 1, .tm_min = 59, .tm_isdst = -1};
    unix_base = (uint32_t)mktime(&t) - clock_ms / 1000u;
    run_minutes(2);
    CHECK(logged("the devices' clock: UTC+120 min"));
    memset(&inst.timezone, 0, sizeof inst.timezone);
}

/* The sensor owns its room; a valve put in it follows: the valve gets its
 * config written with role 0x05, the zone document lists both, the room's
 * values stay the sensor's, and a full room takes no more. */
static void a_valve_joins_the_sensors_room(void)
{
    struct gateway_identity id = identity_with_room(5000); /* the sensor in zone 11 */
    start(&id);
    run(3);
    device_takes_restate(0x50, 0x7000);
    uint8_t valve[8];
    memcpy(valve, device(), 8);
    valve[0] ^= 0x20;
    struct coap_msg get = {.type = COAP_CON, .code = COAP_GET, .mid = 0x3901};
    coap_add_path(&get, "d/VA9876543210/config");
    coap_from(valve, &get, 0x10, 0x100);
    run(1);
    int jobs_before = jobs;
    CHECK(gateway_assign(&gw, valve, 11));
    CHECK(logged("put in room Living, following its owner") && logged("VA9876543210: its config written to it"));
    const struct session_zone *z = session_zone(&gw.session, 11);
    CHECK(z && z->n_members == 2 && memcmp(session_zone_owner(z), device(), 8) == 0 && z->members[1].valve);
    CHECK(a_job_within(jobs_before));

    /* Its temperature is its own, not the room's. */
    static const uint8_t sen[] = {0x01, 0x2d, 0x02, 0x08, 0x00};
    struct coap_msg report = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3902, .payload = sen,
                              .payload_len = sizeof sen};
    coap_add_path(&report, "d/VA9876543210/sen");
    coap_from(valve, &report, 0x11, 0x101);
    run(1);
    CHECK(strstr(last_on("tado/device/VA9876543210/state"), "\"temperature\":20.48"));
    CHECK(!strstr(last_on("tado/zone/11/state"), "20.48"));

    /* Full at SESSION_MAX_MEMBERS. */
    for (int i = 2; i < SESSION_MAX_MEMBERS; i++) {
        uint8_t more[8];
        memcpy(more, valve, 8);
        more[2] ^= (uint8_t)i;
        coap_from(more, &get, (uint8_t)(0x12 + i), (uint32_t)(0x102 + i));
        run(1);
        CHECK(gateway_assign(&gw, more, 11));
    }
    uint8_t fifth[8];
    memcpy(fifth, valve, 8);
    fifth[1] ^= 0x01;
    coap_from(fifth, &get, 0x20, 0x200);
    run(1);
    CHECK(session_zone(&gw.session, 11)->n_members == SESSION_MAX_MEMBERS);
    CHECK(!gateway_assign(&gw, fifth, 11));
}

/* A sensor has no child lock. */
static void no_child_lock_on_a_sensor(void)
{
    struct gateway_identity id = identity_with_room(5000); /* the sensor, SU9876543210 */
    start(&id);
    run(3);
    static char out[256];
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "lock=1", out, sizeof out) == 409);
    int jobs_before = jobs;
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "config=1", out, sizeof out) == 200); /* a sensor's too */
    struct coap_msg r;
    CHECK(a_job_within(jobs_before) && radio_job_coap(network_key(), &r) && coap_path_is(&r, "d/config"));
    CHECK(logged("SU9876543210: config written to it") && !logged("SU9876543210: config written to it (it homes"));
    /* A restart, by hand: POST d/reboot?id=11 on its sample. */
    jobs_before = jobs;
    CHECK(web("POST", "/api/devices/0bb1cefa07c51b00", "reboot=1", out, sizeof out) == 200);
    CHECK(a_job_within(jobs_before) && logged("SU9876543210: asked to restart"));
    CHECK(radio_job_coap(network_key(), &r) && r.code == COAP_POST && coap_path_is(&r, "d/reboot"));
    gateway_command(&gw, "tado/device/SU9876543210/lock/set", "ON", 2, false);
    CHECK(logged("lock/set refused") && !gateway_device(&gw, device())->d.locked);
    CHECK(last_on("homeassistant/switch/tado_SU9876543210/child_lock/config") == NULL);
}

/* After the gateway's own start each room is written once to its device, so
 * a real ACK and echo confirm it rather than whenever the device next
 * reports; a CC1312 reboot alone does not repeat it, and a device that stays
 * silent stays unconfirmed. */
static void each_room_is_restated_once_after_a_start(void)
{
    struct gateway_identity id = identity_with_room(5000); /* 18 C */
    start(&id);
    run(3);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"confirmed\":false"));
    CHECK(a_job_within(0));
    struct coap_msg write;
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){.on = true, .setpoint = 1800});
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    CHECK_BYTES(write.payload, write.payload_len, want, wn); /* the room's own state, no 6440 */
    /* Its 2.04 is the confirmation: a device echoes a state only when it
     * changed, as the sensor showed on 2026-12-01. */
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, 0x60, 0x6000);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"setpoint\":18.00"));
    CHECK(strstr(last_on("tado/zone/11/state"), "\"target\":18.00,\"confirmed\":true"));

    /* The CC1312 reboots: configured again, nothing restated. */
    coord_init(&fw);
    coord_boot(&fw, "watchdog");
    run(3);
    int jobs_before = jobs;
    CHECK(fw.configured && !a_job_within(jobs_before));

    /* Started again with a device that never answers: unconfirmed, and the
     * write repeated, then given up. */
    id = identity_with_room(6000);
    start(&id);
    run(3);
    CHECK(a_job_within(0));
    for (int i = 0; i < 400 * SESSION_WRITE_ATTEMPTS; i++)
        run(10);
    CHECK(jobs == SESSION_WRITE_ATTEMPTS);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"confirmed\":false"));
}

/* Boost from Home Assistant's preset, and its end: no device, no boost. */
static void a_boost_from_home_assistant(void)
{
    struct gateway_identity id = identity_with_room(5000);
    uint8_t zone_without = 0;
    start(&id);
    run(3);
    zone_without = gateway_add_room(&gw, "Empty");
    CHECK(gateway_boost(&gw, zone_without, true) == GATEWAY_BOOST_NO_DEVICE);

    int jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/preset/set", "boost", 5, false);
    CHECK(a_job_within(jobs_before));
    struct coap_msg write;
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){
        .on = true, .setpoint = 1800, .overlay = TADO_OVERLAY_TIMER, .overlay_on = true, .overlay_setpoint = 2500,
        .marker = true});
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    CHECK_BYTES(write.payload, write.payload_len, want, wn);
    uint32_t left = gateway_boost_left(&gw, 11);
    CHECK(left > 1790 && left <= 1800);
    static char out[4096];
    char want_left[32];
    snprintf(want_left, sizeof want_left, "\"boost_left\":%lu", (unsigned long)left);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, want_left));

    gateway_command(&gw, "tado/zone/11/preset/set", "eco", 3, false);
    CHECK(logged("tado/zone/11/preset/set refused"));
    CHECK(web("POST", "/api/rooms/11", "boost=0", out, sizeof out) == 200);
    CHECK(gateway_boost_left(&gw, 11) == 0);
    CHECK(web("POST", "/api/rooms/11", "boost=0", out, sizeof out) == 409); /* none runs */
}

/* A device that does not confirm its target: unavailable in Home Assistant
 * after the stale time, available again once it confirms. Configurable, off
 * with 0, and never for a room without a device. */
static void a_room_whose_device_does_not_confirm_goes_unavailable(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    CHECK(gw.stale_minutes == INSTALL_STALE_MINUTES_DEFAULT);
    static char out[4096];
    CHECK(web("POST", "/api/settings", "stale_minutes=2", out, sizeof out) == 200);
    CHECK(web("POST", "/api/settings", "stale_minutes=99999", out, sizeof out) == 400);
    CHECK(web("POST", "/api/settings", "stale_minutes=", out, sizeof out) == 400);
    uint8_t empty = gateway_add_room(&gw, "Empty"); /* no device: never stale */

    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, false);
    run(100); /* the write goes, unanswered */
    CHECK(!strstr(last_on("tado/zone/11/state"), "stale"));
    for (int i = 0; i < 2 * 6000 + 10; i++)
        run(1); /* two minutes */
    CHECK(strstr(last_on("tado/zone/11/state"), "\"confirmed\":false,\"stale\":true"));
    char topic[32];
    snprintf(topic, sizeof topic, "tado/zone/%u/state", empty);
    CHECK(!strstr(last_on(topic), "stale"));

    /* The device takes it after all: its echo, as at its periodic read. */
    uint8_t echo[64];
    size_t en = home_state(echo, sizeof echo, 2100, -1);
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3601, .payload = echo, .payload_len = en};
    coap_add_path(&put, "z/s");
    gw.session.zones[0].write.writing = false; /* its ACKs were lost: the gateway gave up */
    device_sends_coap(&put, 0x74, 0x3200);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"target\":21.00,\"confirmed\":true") &&
          !strstr(last_on("tado/zone/11/state"), "stale"));

    /* 0: never. */
    CHECK(web("POST", "/api/settings", "stale_minutes=0", out, sizeof out) == 200);
    gateway_command(&gw, "tado/zone/11/setpoint/set", "22", 2, false);
    for (int i = 0; i < 3 * 6000; i++)
        run(1);
    CHECK(!strstr(last_on("tado/zone/11/state"), "stale"));
    run_past_save();
    CHECK(saved.stale_minutes == 0);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"stale_minutes\":0"));
}

/* Away with a room off: confirmed once the device ACKs off, and its report
 * agrees. A
 * setpoint set while away is the home one: nothing goes to the device. */
static void away_off_is_confirmed_by_the_device_and_setpoints_wait_for_home(void)
{
    struct gateway_identity id = identity_with_room(5000); /* away temperature: off */
    start(&id);
    run(3);
    int jobs_before = jobs;
    gateway_set_away(&gw, true);
    CHECK(a_job_within(jobs_before));
    struct coap_msg write;
    CHECK(radio_job_coap(network_key(), &write));
    struct coap_msg ack = {.type = COAP_ACK, .code = COAP_CODE(2, 4), .mid = write.mid};
    device_sends_coap(&ack, 0x75, 0x3300);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"confirmed\":true")); /* ACKed: the device holds off */
    uint8_t off[64];
    size_t on = tado_zone_block(off, sizeof off, &(struct tado_zone_block){.away = true});
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x3701, .payload = off, .payload_len = on};
    coap_add_path(&put, "z/s");
    device_sends_coap(&put, 0x76, 0x3301);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"confirmed\":true"));
    a_job_within(jobs); /* the 2.04 to that report */

    /* A setpoint while away is held over the away temperature until changed;
     * the home setpoint stays, and Home Assistant's target is the held one. */
    jobs_before = jobs;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, false);
    CHECK(a_job_within(jobs_before) && gateway_room(&gw, 11)->setpoint == 1800);
    CHECK(radio_job_coap(network_key(), &write));
    uint8_t want[64];
    size_t wn = tado_zone_block(want, sizeof want, &(struct tado_zone_block){
        .away = true, .overlay = TADO_OVERLAY_MANUAL, .overlay_on = true, .overlay_setpoint = 2100, .marker = true});
    CHECK_BYTES(write.payload, write.payload_len, want, wn);
    run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"target\":21.00"));
    CHECK(gateway_boost_left(&gw, 11) == 0); /* held, not a boost */
    for (int i = 0; i < 2 * 6000; i++)
        run(1);
    CHECK(session_zone(&gw.session, 11)->overlay); /* until changed: no end of its own */

    /* Home again: the hold is kept, as an overlay set on a device is. */
    gateway_set_away(&gw, false);
    CHECK(session_zone(&gw.session, 11)->overlay);
    /* A setpoint at home ends it. */
    gateway_command(&gw, "tado/zone/11/setpoint/set", "19", 2, false);
    CHECK(!session_zone(&gw.session, 11)->overlay && gateway_room(&gw, 11)->setpoint == 1900);
}

/* An unconfirmed device that left its room does not make the next one stale. */
static void a_new_device_in_a_room_starts_its_own_stale_time(void)
{
    struct gateway_identity id = identity_with_room(5000);
    uint8_t other[8];
    memcpy(other, device(), 8);
    other[0] ^= 0x20;
    inst.n_devices = 2;
    memcpy(inst.devices[1].eui, other, 8);
    start(&id);
    run(3);
    gw.stale_minutes = 1;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, false);
    for (int i = 0; i < 6000 + 10; i++)
        run(1);
    CHECK(strstr(last_on("tado/zone/11/state"), "\"stale\":true"));
    CHECK(gateway_assign(&gw, device(), 0));
    run(1);
    CHECK(gateway_assign(&gw, other, 11));
    run(1);
    CHECK(!strstr(last_on("tado/zone/11/state"), "stale"));
}

/* The page's room changes: a boost with a setpoint is refused, and a refused
 * request changes nothing; settings take a whole number. */
static void the_page_refuses_contradicting_room_changes(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    static char out[4096];
    CHECK(web("POST", "/api/rooms/11", "setpoint=21&boost=1", out, sizeof out) == 400);
    CHECK(web("POST", "/api/rooms/11", "name=Kitchen&boost=0", out, sizeof out) == 409); /* none runs */
    CHECK(strcmp(gateway_room(&gw, 11)->name, "Living") == 0 && gateway_room(&gw, 11)->setpoint == 1800);
    CHECK(web("POST", "/api/settings", "stale_minutes=0abc", out, sizeof out) == 400);
    CHECK(web("POST", "/api/settings", "stale_minutes=3e1", out, sizeof out) == 400);
    CHECK(gw.stale_minutes == INSTALL_STALE_MINUTES_DEFAULT);
    CHECK(web("GET", "/api/state", "", out, sizeof out) == 200 && strstr(out, "\"boost_setpoint\":2500,\"boost_minutes\":30"));
}

/* A window that ends while d/pair is out does not cut the join short, and a
 * second window does not take it over. */
static void a_join_under_way_outlasts_its_window(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    CHECK(gateway_pair(&gw, 1));
    struct coap_msg pair = joiner_gets_d_pair();
    CHECK(session_pair_state(&gw.session) == SESSION_PAIR_PAIRING);
    run(120); /* past the window */
    CHECK(pair_open_now() && gw.pair == GATEWAY_PAIR_JOINING && !gateway_pair(&gw, 120));
    device_answers_d_pair(&pair);
    CHECK(gw.pair == GATEWAY_PAIR_JOINED && saved.n_devices == 1);
}

static void a_pair_window_without_a_joiner_closes_at_its_end(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    CHECK(gateway_pair(&gw, 2));
    CHECK(gateway_pair_left(&gw) == 2);
    run(150);
    CHECK(pair_open_now());
    run(60);
    CHECK(!pair_open_now() && gw.pair == GATEWAY_PAIR_CLOSED && session_pair_state(&gw.session) == SESSION_PAIR_IDLE);
    CHECK(logged("no device joined") && !fw.pair_open);
    CHECK(saved.n_devices == 0);
}

/* A TX the CC1312 keeps answering busy is given up after 8 s, while reading
 * on, as its queue does not drain. */
static void a_busy_cc1312_is_retried_then_given_up(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    radio_stalled = true;
    for (int i = 0; i < TX_QUEUE_LEN; i++)
        CHECK(gwlink_tx(&gw.link, &BROADCAST, NULL, NULL) >= 0);
    uint32_t from = clock_ms;
    CHECK(gwlink_tx(&gw.link, &BROADCAST, NULL, NULL) < 0);
    CHECK(clock_ms - from >= GWLINK_BUSY_GIVE_UP_MS && clock_ms - from < GWLINK_BUSY_GIVE_UP_MS + 500);
}

/* Runs until the gateway has the CC1312 configured, at most limit_ms. */
static bool configured_within(uint32_t limit_ms)
{
    uint32_t from = clock_ms;
    while (!(gw.configured && fw.configured) && clock_ms - from < limit_ms)
        run(1);
    return gw.configured && fw.configured;
}

/* A CC1312 silent from the start (it missed the reset at power-up): after
 * GATEWAY_RADIO_SILENT_MS of unanswered PINGs the gateway pulses its reset
 * line once, and it is configured. */
static void a_silent_cc1312_is_reset(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    radio_dies();
    run(3);
    CHECK(!gw.configured && n_radio_resets == 0); /* one missed PING is no reason */
    CHECK(configured_within(15000));
    CHECK(n_radio_resets == 1);
    CHECK(radio_resets[0] >= GATEWAY_RADIO_SILENT_MS && radio_resets[0] < GATEWAY_RADIO_SILENT_MS + 3000);
    CHECK(logged("resetting it") && logged("answers again"));
}

/* A CC1312 that hangs while configured, with a setpoint on its way: the
 * unanswered TX makes the gateway PING it at once rather than after
 * GATEWAY_RADIO_QUIET_MS; it is reset, configured from a fresh block, and the
 * write reaches the device. */
static void a_cc1312_that_hangs_is_reset_and_the_write_goes_out(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    run(3);
    CHECK(gw.configured);
    radio_dies();
    uint32_t from = clock_ms;
    gateway_command(&gw, "tado/zone/11/setpoint/set", "21", 2, false);
    while (gw.configured && clock_ms - from < GATEWAY_RADIO_QUIET_MS)
        run(1);
    CHECK(!gw.configured && logged("stopped answering"));
    CHECK(clock_ms - from < GATEWAY_RADIO_QUIET_MS / 2);
    CHECK(configured_within(15000) && n_radio_resets == 1);
    CHECK(fw.counter == 5000 + GATEWAY_COUNTER_BLOCK); /* a fresh block */
    int before = jobs;
    for (int i = 0; i < 3000 && jobs == before; i++)
        run(1);
    struct coap_msg write;
    CHECK(radio_job_coap(network_key(), &write) && coap_path_is(&write, "z/s"));
    static const uint8_t setpoint_21[] = {0x62, 0x00, 0x02, 0x08, 0x34}; /* 6200 = 2100 */
    CHECK(memmem(write.payload, write.payload_len, setpoint_21, sizeof setpoint_21) != NULL);
}

/* One that answers PING but not CONFIG is no working CC1312 either. */
static void a_cc1312_that_takes_no_config_is_reset(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    radio_deaf_to_config = true;
    CHECK(configured_within(20000));
    CHECK(n_radio_resets == 1 && logged("refused CONFIG (status -1)"));
}

/* A quiet but healthy CC1312 gets a PING now and then, and no reset. */
static void a_quiet_cc1312_is_only_pinged(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    run(3);
    radio_stalled = true; /* its main loop says nothing, its host link answers */
    uint32_t from = clock_ms;
    while (clock_ms - from < 3 * GATEWAY_RADIO_QUIET_MS)
        run(1);
    CHECK(gw.configured && n_radio_resets == 0 && !logged("stopped answering"));
}

/* A CC1312 held in reset (a probe on its JTAG header without power): the
 * pulses come further and further apart, up to GATEWAY_RADIO_RESET_MAX_MS,
 * and once it is let go it is configured again. */
static void a_cc1312_held_in_reset_is_pulsed_less_and_less(void)
{
    struct gateway_identity id = identity(5000);
    start(&id);
    radio_dies();
    radio_held = true;
    while (clock_ms < 20u * 60000u)
        run(1);
    CHECK(n_radio_resets >= 6 && n_radio_resets <= 10);
    uint32_t want = GATEWAY_RADIO_SILENT_MS; /* each wait as set, give or take a PING's round */
    CHECK(radio_resets[0] >= want && radio_resets[0] < want + 2000);
    for (int i = 1; i < n_radio_resets && i < 16; i++) {
        want = 2 * want < GATEWAY_RADIO_RESET_MAX_MS ? 2 * want : GATEWAY_RADIO_RESET_MAX_MS;
        uint32_t gap = radio_resets[i] - radio_resets[i - 1];
        CHECK(gap >= want && gap < want + 2000);
    }
    radio_held = false;
    radio_boots(); /* the probe let go */
    CHECK(configured_within(5000));
    CHECK(logged("answers again"));
}

/* Before SNTP no time goes out, and no last_seen either. */
static void without_a_clock_there_is_no_last_seen(void)
{
    struct gateway_identity id = identity_with_room(5000);
    start(&id);
    clock_set = false;
    run(3);
    static const uint8_t sen[] = {0x01, 0x2d, 0x02, 0x07, 0x4a};
    struct coap_msg put = {.type = COAP_CON, .code = COAP_PUT, .mid = 0x2301, .payload = sen,
                           .payload_len = sizeof sen};
    coap_add_path(&put, "d/SU9876543210/sen");
    device_sends_coap(&put, 0x50, 0x910);
    run(1);
    CHECK(strcmp(last_on("tado/device/SU9876543210/state"), "{\"temperature\":18.66,\"rssi\":-61}") == 0);
    CHECK(last_on("homeassistant/sensor/tado_SU9876543210/last_seen/config") == NULL);
}

void run_gateway_tests(void)
{
    verbose = getenv("VERBOSE") != NULL;
    configures_the_cc1312_from_a_reserved_block();
    configures_the_cc1312_again_after_it_rebooted();
    a_tx_refused_as_not_configured_leads_to_a_new_config();
    reserves_the_next_block_before_the_counters_run_out();
    refuses_to_configure_without_a_saved_block();
    a_refused_config_does_not_use_up_a_block_per_attempt();
    sends_nothing_past_a_floor_it_could_not_save();
    keeps_the_carrier_the_cc1312_retunes_to();
    publishes_a_report_for_home_assistant();
    the_gateway_runs_a_rooms_controller();
    a_rooms_temperature_from_a_zigbee2mqtt_topic();
    the_gateway_drives_a_room_it_measures_only_when_asked();
    the_flow_limit_follows_the_weather_curve();
    a_paired_device_waits_for_a_room_then_takes_it();
    rooms_and_devices_on_the_setup_page();
    room_numbers_come_round_after_255();
    no_pair_window_with_the_device_table_full();
    a_setpoint_from_home_assistant_reaches_the_device();
    the_same_setpoint_again_only_ends_an_overlay();
    the_home_goes_away_and_comes_back();
    a_room_switched_off_and_on();
    a_valves_child_lock();
    each_room_is_restated_once_after_a_start();
    no_child_lock_on_a_sensor();
    a_valve_joins_the_sensors_room();
    a_wall_thermostat_becomes_the_heat_source();
    a_moved_thermostat_keeps_its_id_and_gets_it_served();
    a_rooms_controller_options_reach_its_zone_document();
    an_open_window_holds_the_room_and_shows_in_home_assistant();
    a_room_in_auto_waits_for_the_clock();
    a_room_in_auto_follows_its_schedule();
    a_schedule_comes_over_mqtt();
    a_member_s_kind_reaches_the_session_when_its_serial_does();
    a_hold_runs_on_over_a_block_of_the_same_temperature();
    auto_without_a_device_and_the_time_zone_setting();
    the_next_change_counts_summer_time();
    the_devices_hold_the_rooms_week();
    the_largest_week_reaches_the_devices();
    a_schedule_and_mode_over_the_page_api();
    a_week_from_mqtt_locks_the_page_editor();
    a_valves_config_written_when_it_gets_a_room();
    a_boost_from_home_assistant();
    a_room_whose_device_does_not_confirm_goes_unavailable();
    away_off_is_confirmed_by_the_device_and_setpoints_wait_for_home();
    a_new_device_in_a_room_starts_its_own_stale_time();
    the_page_refuses_contradicting_room_changes();
    a_join_under_way_outlasts_its_window();
    a_pair_window_without_a_joiner_closes_at_its_end();
    a_busy_cc1312_is_retried_then_given_up();
    a_silent_cc1312_is_reset();
    a_cc1312_that_hangs_is_reset_and_the_write_goes_out();
    a_cc1312_that_takes_no_config_is_reset();
    a_quiet_cc1312_is_only_pinged();
    a_cc1312_held_in_reset_is_pulsed_less_and_less();
    without_a_clock_there_is_no_last_seen();
}
