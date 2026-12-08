/* Home Assistant topics and payloads: state JSON as reported, discovery
 * configs, and what may not go into a topic. */
#include "gateway.h"
#include "ha.h"
#include "harness.h"

static void a_discovery_config_byte_for_byte(void)
{
    char topic[96], payload[768];
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "SU9876543210", HA_TEMPERATURE));
    CHECK(strcmp(topic, "homeassistant/sensor/tado_SU9876543210/temperature/config") == 0);
    CHECK(strcmp(payload,
                 "{\"name\":\"Temperature\",\"unique_id\":\"tado_SU9876543210_temperature\","
                 "\"state_topic\":\"tado/device/SU9876543210/state\","
                 "\"value_template\":\"{{ value_json.temperature | default('None') }}\",\"device_class\":\"temperature\","
                 "\"unit_of_measurement\":\"\xc2\xb0" "C\",\"state_class\":\"measurement\","
                 "\"availability_topic\":\"tado/gateway/status\",\"device\":{\"identifiers\":[\"tado_SU9876543210\"],"
                 "\"name\":\"tado SU9876543210\",\"manufacturer\":\"tado\",\"model\":\"Wireless Temperature Sensor\","
                 "\"serial_number\":\"SU9876543210\"}}") == 0);

    CHECK(ha_zone_discovery(topic, sizeof topic, payload, sizeof payload, 11, "Living", HA_ZONE_DEMAND));
    CHECK(strcmp(topic, "homeassistant/sensor/tado_zone_11/demand/config") == 0);
    CHECK(strstr(payload, "\"state_topic\":\"tado/zone/11/state\"") && strstr(payload, "\"icon\":\"mdi:radiator\""));

    /* A device entity is not a zone's, and the other way round. */
    CHECK(!ha_zone_discovery(topic, sizeof topic, payload, sizeof payload, 11, "Living", HA_TEMPERATURE));
    CHECK(!ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "VA1", HA_ZONE_DEMAND));
    /* The longest serial allowed still makes a whole config. */
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "SU1234567890123", HA_BATTERY));
    CHECK(strstr(payload, "\"serial_number\":\"SU1234567890123\"}}") != NULL);

    /* Too small: nothing, rather than a cut config. */
    CHECK(!ha_device_discovery(topic, sizeof topic, payload, 100, "SU9876543210", HA_TEMPERATURE));
}

/* A serial comes from the device's request path and goes into topics. */
static void only_letters_and_digits_go_into_a_topic(void)
{
    CHECK(ha_serial_ok("VA1234567890", 12));
    CHECK(!ha_serial_ok("VA12/#", 6));
    CHECK(!ha_serial_ok("VA1+", 4));
    CHECK(!ha_serial_ok("VA1", 3));
    CHECK(!ha_serial_ok("VA12345678901234", 16));
    char topic[96], payload[768];
    CHECK(!ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "VA\"12", HA_TEMPERATURE));
}

static void temperatures_below_zero_and_whole_ones(void)
{
    struct ha_device d = {.r = {.fields = TADO_TEMPERATURE, .temperature = -5}};
    char out[128];
    CHECK(ha_device_state(out, sizeof out, &d) && strcmp(out, "{\"temperature\":-0.05}") == 0);
    d.r.temperature = -1250;
    CHECK(ha_device_state(out, sizeof out, &d) && strcmp(out, "{\"temperature\":-12.50}") == 0);
    d.r.temperature = 2000;
    CHECK(ha_device_state(out, sizeof out, &d) && strcmp(out, "{\"temperature\":20.00}") == 0);
    d.r.fields = 0;
    CHECK(ha_device_state(out, sizeof out, &d) && strcmp(out, "{}") == 0);
    d.r.fields = TADO_TEMPERATURE;
    CHECK(ha_device_state(out, 10, &d) == 0);
}

/* The zone heats to a running overlay's setpoint; the z/s echo keeps 6280
 * after an overlay ended (docs/SENSOR.md), which then does not count. */
static void a_zone_shows_the_setpoint_it_heats_to(void)
{
    struct tado_report z = {0}, r = {0};
    r.fields = TADO_SETPOINT | TADO_OVERLAY | TADO_OVERLAY_SETPOINT;
    r.setpoint = 1800;
    r.overlay = 0;
    r.overlay_setpoint = 2100;
    ha_merge(&z, &r);
    char out[128];
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){0}) && strcmp(out, "{\"setpoint\":18.00}") == 0);

    struct tado_report overlay = {.fields = TADO_OVERLAY | TADO_OVERLAY_SETPOINT, .overlay = 2,
                                  .overlay_setpoint = 2100};
    ha_merge(&z, &overlay);
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){0}) && strcmp(out, "{\"setpoint\":21.00}") == 0);

    /* The zone's own measure wins over the owner's temperature. */
    struct tado_report m = {.fields = TADO_TEMPERATURE | TADO_ZONE_TEMPERATURE, .temperature = 1900,
                            .zone_temperature = 1875};
    ha_merge(&z, &m);
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){0}) && strcmp(out, "{\"temperature\":18.75,\"setpoint\":21.00}") == 0);
    CHECK(ha_zone_entities(&z, &(struct ha_target){0}) == (1ull << HA_ZONE_TEMPERATURE | 1ull << HA_ZONE_SETPOINT | 1ull << HA_ZONE_CLIMATE));
}

/* The room's thermostat: what it shows comes from the room's state, what is
 * set goes to tado/zone/<n>/setpoint/set. */
static void a_room_is_a_climate_entity(void)
{
    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_zone_discovery(topic, sizeof topic, payload, sizeof payload, 11, "Living", HA_ZONE_CLIMATE));
    CHECK(strcmp(topic, "homeassistant/climate/tado_zone_11/config") == 0);
    CHECK(strcmp(payload,
                 "{\"~\":\"tado/zone/11\",\"name\":null,\"unique_id\":\"tado_zone_11_climate\",\"modes\":[\"off\",\"heat\",\"auto\"],"
                 "\"mode_command_topic\":\"~/mode/set\",\"mode_state_topic\":\"~/state\","
                 "\"mode_state_template\":\"{{ value_json.mode | default('heat') }}\","
                 "\"temperature_command_topic\":\"~/setpoint/set\","
                 "\"temperature_command_template\":\"{{ '%.1f' | format(value) }}\","
                 "\"temperature_state_topic\":\"~/state\","
                 "\"temperature_state_template\":\"{{ value_json.target | default('None') }}\","
                 "\"json_attributes_topic\":\"~/state\","
                 "\"json_attributes_template\":\"{{ {'confirmed': value_json.confirmed | default(false), "
                 "'reported_setpoint': value_json.setpoint | default(none)} | tojson }}\","
                 "\"current_temperature_topic\":\"~/state\","
                 "\"current_temperature_template\":\"{{ value_json.temperature | default('None') }}\","
                 "\"current_humidity_topic\":\"~/state\","
                 "\"current_humidity_template\":\"{{ value_json.humidity | default('None') }}\","
                 "\"action_topic\":\"~/state\","
                 "\"action_template\":\"{{ 'off' if value_json.mode | default('heat') == 'off' "
                 "else 'heating' if value_json.demand | default(0) > 0 else 'idle' }}\","
                 "\"preset_modes\":[\"boost\"],\"preset_mode_command_topic\":\"~/preset/set\","
                 "\"preset_mode_state_topic\":\"~/state\","
                 "\"preset_mode_value_template\":\"{{ 'boost' if value_json.boost | default(false) else 'none' }}\","
                 "\"min_temp\":5,\"max_temp\":25,\"temp_step\":0.1,\"precision\":0.1,\"temperature_unit\":\"C\","
                 "\"availability\":[{\"topic\":\"tado/gateway/status\"},{\"topic\":\"tado/zone/11/state\","
                 "\"value_template\":\"{{ 'offline' if value_json.stale | default(false) else 'online' }}\"}],"
                 "\"availability_mode\":\"all\","
                 "\"device\":{\"identifiers\":[\"tado_zone_11\"],\"name\":\"Living\",\"manufacturer\":\"Lokado\"}}") == 0);
    struct tado_report none = {0};
    CHECK(ha_zone_entities(&none, &(struct ha_target){0}) == 1ull << HA_ZONE_CLIMATE); /* from the start */

    /* The largest one fits the gateway's publishing buffer. */
    static struct gateway g;
    CHECK(ha_zone_discovery(g.topic, sizeof g.topic, g.payload, sizeof g.payload, 255, "12345678901234567890123",
                            HA_ZONE_CLIMATE));
}

/* What Home Assistant sends (temp_step 0.1) and people type on the page. */
static void reads_a_setpoint(void)
{
    CHECK(ha_parse_centi("21", 2) == 2100);
    CHECK(ha_parse_centi("21.5", 4) == 2150);
    CHECK(ha_parse_centi("21.25", 5) == 2125);
    CHECK(ha_parse_centi(" 7.0\n", 5) == 700);
    CHECK(ha_parse_centi("21.255", 6) == 2126);
    CHECK(ha_parse_centi("20.200000000000003", 18) == 2020);
    CHECK(ha_parse_centi("20.29999", 8) == 2030);
    CHECK(ha_parse_centi("-5", 2) == -1);
    CHECK(ha_parse_centi("21,5", 4) == -1);
    CHECK(ha_parse_centi(".5", 2) == -1);
    CHECK(ha_parse_centi("1000", 4) == -1);
    CHECK(ha_parse_centi("", 0) == -1);
}

/* What a sensor publishes: Zigbee2MQTT's JSON, or a plain number. */
static void reads_a_sensors_temperature(void)
{
#define Z(s) ha_sensor_centi(s, sizeof s - 1)
    CHECK(Z("{\"battery\":90,\"humidity\":51.2,\"linkquality\":120,\"temperature\":21.73,\"voltage\":2900}") == 2173);
    CHECK(Z("{\"temperature\": 19}") == 1900);
    CHECK(Z("{\"device_temperature\":30,\"temperature\":18.5}") == 1850); /* the key whole, with its quotes */
    CHECK(Z("21.86") == 2186);
    CHECK(Z("{\"temperature\":-3.5}") == -1); /* below 0: none for a room */
    CHECK(Z("{\"temperature\":null}") == -1);
    CHECK(Z("{\"humidity\":51}") == -1);
    CHECK(Z("{\"temperature\"") == -1);
    CHECK(Z("{\"mode\":\"temperature\",\"temperature\":20.5}") == 2050); /* the word as a value first */
#undef Z
}

/* What Home Assistant sends a room, back to the room and the command. */
static void reads_a_zone_command_topic(void)
{
    unsigned zone;
    CHECK(ha_zone_command("tado/zone/11/setpoint/set", &zone) == HA_ZONE_SETPOINT_SET && zone == 11);
    CHECK(ha_zone_command("tado/zone/3/preset/set", &zone) == HA_ZONE_PRESET_SET && zone == 3);
    CHECK(ha_zone_command("tado/zone/7/mode/set", &zone) == HA_ZONE_MODE_SET && zone == 7);
    CHECK(ha_zone_command("tado/zone/5/window/set", &zone) == HA_ZONE_WINDOW_SET && zone == 5);
    CHECK(ha_zone_command("tado/zone/11/setpoint/set/x", &zone) == HA_ZONE_NO_COMMAND);
    CHECK(ha_zone_command("tado/zone/11/state", &zone) == HA_ZONE_NO_COMMAND);
    CHECK(ha_zone_command("tado/zone/0/setpoint/set", &zone) == HA_ZONE_NO_COMMAND);
    CHECK(ha_zone_command("tado/zone/256/setpoint/set", &zone) == HA_ZONE_NO_COMMAND);
    CHECK(ha_zone_command("tado/zone/1234/setpoint/set", &zone) == HA_ZONE_NO_COMMAND);
    CHECK(ha_zone_command("tado/gateway/pair/set", &zone) == HA_ZONE_NO_COMMAND);
}

/* A valve's child lock: a switch on its device, its state with the device's,
 * and the command topic back to its serial. */
static void a_valves_child_lock_switch(void)
{
    char topic[96], payload[HA_PAYLOAD_MAX], serial[16];
    struct ha_device d = {.serial = "VA9876543210", .kind = HA_KIND_VALVE, .locked = true};
    CHECK(ha_device_entities(&d) == 1ull << HA_CHILD_LOCK);
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_CHILD_LOCK));
    CHECK(strcmp(topic, "homeassistant/switch/tado_VA9876543210/child_lock/config") == 0);
    CHECK(strstr(payload, "\"command_topic\":\"tado/device/VA9876543210/lock/set\""));
    CHECK(strstr(payload, "\"state_topic\":\"tado/device/VA9876543210/state\""));
    CHECK(strstr(payload, "\"identifiers\":[\"tado_VA9876543210\"]")); /* on the valve's device */
    char out[128];
    CHECK(ha_device_state(out, sizeof out, &d) && strcmp(out, "{\"child_lock\":true}") == 0);
    d.kind = HA_KIND_SENSOR;
    CHECK(ha_device_entities(&d) == 0 && ha_device_state(out, sizeof out, &d) && strcmp(out, "{}") == 0);

    CHECK(ha_lock_command("tado/device/VA9876543210/lock/set", serial, sizeof serial) &&
          strcmp(serial, "VA9876543210") == 0);
    CHECK(!ha_lock_command("tado/device//lock/set", serial, sizeof serial));
    CHECK(!ha_lock_command("tado/device/VA\"1/lock/set", serial, sizeof serial));
    CHECK(!ha_lock_command("tado/device/VA9876543210/lock/set/x", serial, sizeof serial));
    CHECK(!ha_lock_command("tado/zone/1/lock/set", serial, sizeof serial));
    CHECK(!ha_lock_command("tado/device/VA9876543210/lock/set", serial, 8)); /* does not fit */
}

/* A valve's health as its own reports carry it: our valve's err and mnt
 * from 2026-12-01, and freedo's codes for the rest. */
static void a_valves_status_and_calibration(void)
{
    static const uint8_t err_ok[] = {0x01, 0xa3, 0x04, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t mnt_started[] = {0x01, 0xfa, 0x01, 0x01, 0x01, 0xfb, 0x01, 0x00, 0x01, 0xb8, 0x01, 0x01};
    struct ha_device d = {.serial = "VA9876543210", .kind = HA_KIND_VALVE};
    struct tado_report r;
    CHECK(tado_report_decode(err_ok, sizeof err_ok, &r) && r.fields == TADO_FAULT && r.fault == 0);
    ha_merge(&d.r, &r);
    CHECK(tado_report_decode(mnt_started, sizeof mnt_started, &r) && r.calibration == TADO_CALIB_STARTED);
    ha_merge(&d.r, &r);
    char out[256];
    CHECK(ha_device_state(out, sizeof out, &d) &&
          strcmp(out, "{\"child_lock\":false,\"status\":\"ok\",\"problem\":false,\"calibration\":\"started\"}") == 0);
    CHECK(ha_device_entities(&d) == (1ull << HA_CHILD_LOCK | 1ull << HA_STATUS | 1ull << HA_PROBLEM | 1ull << HA_CALIBRATION));

    /* Off its radiator (code 8), as freedo measured; a failed calibration. */
    static const uint8_t err_unmounted[] = {0x01, 0xa3, 0x04, 0x00, 0x00, 0x40, 0x00};
    static const uint8_t mnt_failed[] = {0x01, 0xfa, 0x01, 0x03, 0x01, 0xfb, 0x01, 0x06};
    CHECK(tado_report_decode(err_unmounted, sizeof err_unmounted, &r) && r.fault == 0x4000);
    ha_merge(&d.r, &r);
    CHECK(tado_report_decode(mnt_failed, sizeof mnt_failed, &r));
    ha_merge(&d.r, &r);
    CHECK(ha_device_state(out, sizeof out, &d) &&
          strstr(out, "\"status\":\"notMounted\",\"problem\":true,\"calibration\":\"failed (lowVoltage)\""));

    /* The names and ratings of the word. */
    CHECK(strcmp(ha_fault_name(0), "ok") == 0 && !ha_fault_problem(0));
    CHECK(strcmp(ha_fault_name(13u << 11), "lowVoltage") == 0 && ha_fault_problem(13u << 11));
    CHECK(strcmp(ha_fault_name(TADO_FAULT_NO_CONFIG), "noConfigAnswer") == 0 && !ha_fault_problem(TADO_FAULT_NO_CONFIG));
    CHECK(strcmp(ha_fault_name(TADO_FAULT_NO_NEIGHBOUR | TADO_FAULT_STORE_WRITE), "storeWrite") == 0 &&
          ha_fault_problem(TADO_FAULT_STORE_WRITE));
    CHECK(strcmp(ha_fault_name(TADO_FAULT_IGNORED), "ok") == 0 && !ha_fault_problem(TADO_FAULT_IGNORED));
    CHECK(strcmp(ha_fault_name(0x400000), "unknown") == 0 && ha_fault_problem(0x400000));

    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_PROBLEM));
    CHECK(strcmp(topic, "homeassistant/binary_sensor/tado_VA9876543210/problem/config") == 0);
    CHECK(strstr(payload, "\"device_class\":\"problem\"") && strstr(payload, "value_json.problem"));
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_STATUS));
    CHECK(strcmp(topic, "homeassistant/sensor/tado_VA9876543210/status/config") == 0 &&
          strstr(payload, "\"entity_category\":\"diagnostic\"") && !strstr(payload, "state_class"));
}

/* The thermostat's outside temperature reads 0 with no sensor on the boiler:
 * unknown, until it ever read another value. An outdoor sensor's reading
 * below zero. */
static void outside_zero_is_unknown_and_readings_below_zero(void)
{
    struct ha_device d = {.serial = "RU9876543210", .kind = HA_KIND_THERMOSTAT};
    d.r.fields = TADO_OUTSIDE;
    char out[512];
    CHECK(ha_device_state(out, sizeof out, &d) && !strstr(out, "outside"));
    d.outside_seen = true;
    CHECK(ha_device_state(out, sizeof out, &d) && strstr(out, "\"outside\":0.00"));
    int32_t c;
    CHECK(ha_sensor_signed_centi("{\"temperature\":-3.25}", 21, &c) && c == -325);
    CHECK(ha_sensor_signed_centi("-0.5", 4, &c) && c == -50 && ha_sensor_signed_centi("12", 2, &c) && c == 1200);
    CHECK(!ha_sensor_signed_centi("{\"humidity\":40}", 15, &c) && !ha_sensor_signed_centi("--1", 3, &c));
    CHECK(ha_sensor_signed_centi("\n-3.5", 5, &c) && c == -350 && !ha_sensor_signed_centi("- 5", 3, &c));
    CHECK(ha_sensor_centi("{\"temperature\":-3.25}", 21) == -1); /* a room's: none below zero */
    CHECK(ha_gateway_state(out, sizeof out, true, -250, 58) && strcmp(out, "{\"outdoor\":-2.50,\"flow_limit\":58}") == 0);
    CHECK(ha_gateway_state(out, sizeof out, false, 0, 0) && strcmp(out, "{}") == 0);
}

/* A valve's motor counters from its d/<serial>/act, as one sent it closed on
 * our plant: published raw, diagnostic, with a history (state_class). */
static void a_valves_motor_counters_raw(void)
{
    static const uint8_t act[] = {0x02, 0x65, 0x02, 0x05, 0x12, 0x02, 0x94, 0x02, 0x04, 0xf4, 0x02, 0x73, 0x02,
                                  0x09, 0x36, 0x02, 0x7c, 0x02, 0x08, 0x61, 0x02, 0x8d, 0x02, 0x00, 0x1e,
                                  0x02, 0x80, 0x02, 0x07, 0x05};
    struct ha_device d = {.serial = "VA9876543210", .kind = HA_KIND_VALVE};
    struct tado_report r;
    CHECK(tado_report_decode(act, sizeof act, &r) && r.valve_0265 == 1298 && r.valve_0294 == 1268);
    ha_merge(&d.r, &r);
    char out[256];
    CHECK(ha_device_state(out, sizeof out, &d) && strstr(out, "\"valve_0265\":1298,\"valve_0294\":1268"));
    CHECK(ha_device_entities(&d) & 1ull << HA_VALVE_0294);
    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_VALVE_0294));
    CHECK(strcmp(topic, "homeassistant/sensor/tado_VA9876543210/valve_0294/config") == 0 &&
          strstr(payload, "\"entity_category\":\"diagnostic\"") && strstr(payload, "state_class") &&
          !strstr(payload, "enabled_by_default"));
}

/* The boiler on the wall thermostat's device, from its reports in freedo's
 * frames_69ec (hvac/mon, hvac/mon/dhw, c/1/act) and an hvac/codes with its
 * module and a boiler fault. */
static void the_boiler_on_the_thermostats_device(void)
{
    struct ha_device d = {.serial = "RU1234567890", .kind = HA_KIND_THERMOSTAT, .module = 80}; /* as the gateway holds it */
    const char *bodies[] = {"045202002e04570101", "044c02166c", "045a0210b8", "4040020a5340000207d04080010020900100",
                            "015d020050046004ffff0000046004001cffff"};
    for (size_t i = 0; i < 5; i++) {
        uint8_t b[64];
        size_t n = strlen(bodies[i]) / 2;
        for (size_t k = 0; k < n; k++) {
            unsigned v;
            sscanf(bodies[i] + 2 * k, "%2x", &v);
            b[k] = (uint8_t)v;
        }
        struct tado_report r;
        CHECK(tado_report_decode(b, n, &r));
        ha_merge(&d.r, &r);
    }
    char out[512];
    CHECK(ha_device_state(out, sizeof out, &d));
    CHECK(strcmp(out, "{\"burner\":true,\"heating\":false,\"modulation\":46,\"flow\":57.40,"
                      "\"dhw_temperature\":42.80,\"boiler_demand\":0,\"boiler_code\":\"fault 28\","
                      "\"boiler_problem\":true,\"module\":\"80 (ebus_a)\"}") == 0);
    uint32_t want = 1ull << HA_BURNER | 1ull << HA_HEATING | 1ull << HA_MODULATION | 1ull << HA_FLOW |
                    1ull << HA_DHW_TEMPERATURE | 1ull << HA_BOILER_DEMAND | 1ull << HA_BOILER_CODE |
                    1ull << HA_BOILER_PROBLEM | 1ull << HA_MODULE;
    CHECK(ha_device_entities(&d) == want);

    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_BURNER));
    CHECK(strcmp(topic, "homeassistant/binary_sensor/tado_RU1234567890/burner/config") == 0);
    CHECK(strstr(payload, "\"device_class\":\"heat\"") && strstr(payload, "value_json.burner") &&
          !strstr(payload, "entity_category") && strstr(payload, "\"model\":\"Smart Thermostat\""));
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_BOILER_PROBLEM));
    CHECK(strstr(payload, "\"device_class\":\"problem\"") && strstr(payload, "\"entity_category\":\"diagnostic\""));
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, d.serial, HA_FLOW));
    CHECK(strcmp(topic, "homeassistant/sensor/tado_RU1234567890/flow/config") == 0 &&
          strstr(payload, "\"device_class\":\"temperature\"") && strstr(payload, "state_class"));

    /* The fault clears: the next hvac/codes carries the diagnostic alone. */
    static const uint8_t cleared[] = {0x04, 0x60, 0x04, 0xff, 0xff, 0x00, 0x00};
    struct tado_report r;
    CHECK(tado_report_decode(cleared, sizeof cleared, &r));
    ha_merge(&d.r, &r);
    CHECK(ha_device_state(out, sizeof out, &d) && strstr(out, "\"boiler_code\":\"S.00\",\"boiler_problem\":false"));
    /* A diagnostic is the boiler's status: S.04 with the burner on. */
    static const uint8_t s04[] = {0x04, 0x60, 0x04, 0xff, 0xff, 0x00, 0x04};
    CHECK(tado_report_decode(s04, sizeof s04, &r));
    ha_merge(&d.r, &r);
    CHECK(ha_device_state(out, sizeof out, &d) && strstr(out, "\"boiler_code\":\"S.04\""));

    /* A thermostat with no id held drives no boiler: once the gateway rates
     * that missing, it is a boiler problem and the setup page is named. */
    struct ha_device lost = {.serial = "RU1234567890", .kind = HA_KIND_THERMOSTAT};
    CHECK(ha_device_state(out, sizeof out, &lost) &&
          strcmp(out, "{\"boiler_problem\":false,\"module\":\"not set: set it on the setup page\"}") == 0);
    CHECK(ha_device_entities(&lost) == (1ull << HA_MODULE | 1ull << HA_BOILER_PROBLEM));
    lost.module_missing = true;
    CHECK(ha_device_state(out, sizeof out, &lost) && strstr(out, "\"boiler_problem\":true"));
}

/* The whole home's Away switch, and a boost as the device reports it. */
static void away_and_boost(void)
{
    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_away_discovery(topic, sizeof topic, payload, sizeof payload));
    CHECK(strcmp(topic, "homeassistant/switch/tado_gateway/away/config") == 0);
    CHECK(strstr(payload, "\"command_topic\":\"tado/home/set\"") && strstr(payload, "\"payload_on\":\"away\""));
    CHECK(strstr(payload, "\"identifiers\":[\"tado_gateway\"]"));

    struct tado_report z = {.fields = TADO_SETPOINT | TADO_OVERLAY | TADO_OVERLAY_SETPOINT, .setpoint = 2000,
                            .overlay = TADO_OVERLAY_TIMER, .overlay_setpoint = 2500};
    char out[128];
    /* Boost is the gateway's word, not the 6240=3 a device may report. */
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){.boost = true}) &&
          strcmp(out, "{\"setpoint\":25.00,\"boost\":true}") == 0);
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){0}) && strcmp(out, "{\"setpoint\":25.00}") == 0);
    z.overlay = TADO_OVERLAY_MANUAL;
    CHECK(ha_zone_state(out, sizeof out, &z, &(struct ha_target){0}) && strcmp(out, "{\"setpoint\":25.00}") == 0);

    /* The gateway's target next to what the device reported: not confirmed
     * until they agree; a room off in away has no target. */
    struct ha_target t = {.known = true, .on = true, .setpoint = 2150};
    CHECK(ha_zone_state(out, sizeof out, &z, &t) &&
          strcmp(out, "{\"setpoint\":25.00,\"mode\":\"heat\",\"target\":21.50,\"confirmed\":false}") == 0);
    t = (struct ha_target){.known = true, .on = false, .confirmed = true};
    struct tado_report empty = {0};
    CHECK(ha_zone_state(out, sizeof out, &empty, &t) && strcmp(out, "{\"mode\":\"heat\",\"confirmed\":true}") == 0);
    /* Switched off: mode off, and the setpoint it heats to once on again. */
    t = (struct ha_target){.known = true, .off = true, .setpoint = 1800, .confirmed = true};
    CHECK(ha_zone_state(out, sizeof out, &empty, &t) &&
          strcmp(out, "{\"mode\":\"off\",\"target\":18.00,\"confirmed\":true}") == 0);
    t = (struct ha_target){.known = true, .on = true, .setpoint = 2000, .stale = true};
    CHECK(ha_zone_state(out, sizeof out, &empty, &t) &&
          strcmp(out, "{\"mode\":\"heat\",\"target\":20.00,\"confirmed\":false,\"stale\":true}") == 0);
    t = (struct ha_target){.known = true, .on = true, .setpoint = 2000, .confirmed = true, .window = true};
    CHECK(ha_zone_state(out, sizeof out, &empty, &t) &&
          strcmp(out, "{\"mode\":\"heat\",\"target\":20.00,\"confirmed\":true,\"window\":true}") == 0);
}

/* A battery's level: the highest reading of the last buckets, so a sag
 * while the motor runs does not count; low below 1.10 V a cell, back above
 * 1.15 V; a percentage linear from 1.10 to 1.50 V a cell. */
static void rates_a_battery_as_freedo_does(void)
{
    CHECK(ha_battery_cells(HA_KIND_VALVE) == 2 && ha_battery_cells(HA_KIND_SENSOR) == 3 &&
          ha_battery_cells(HA_KIND_THERMOSTAT) == 3 && ha_battery_cells(HA_KIND_UNKNOWN) == 0);
    struct ha_battery b = {0};
    CHECK(ha_battery_percent(&b, 2) == 0);
    uint32_t t = 1000;
    ha_battery_update(&b, 2, 2900, t); /* 1.45 V a cell */
    CHECK(b.known && !b.low && ha_battery_percent(&b, 2) == 87);
    ha_battery_update(&b, 2, 2100, t + 60000u); /* a sag while the motor runs */
    CHECK(!b.low && ha_battery_percent(&b, 2) == 87);
    ha_battery_update(&b, 2, 2150, t + HA_BATTERY_BUCKET_MS + 1000u); /* the peak is one bucket back */
    CHECK(!b.low && ha_battery_percent(&b, 2) == 87);
    ha_battery_update(&b, 2, 2150, t + 2 * HA_BATTERY_BUCKET_MS + 1000u); /* now it is gone */
    CHECK(b.low && ha_battery_percent(&b, 2) == 0);
    ha_battery_update(&b, 2, 2280, t + 2 * HA_BATTERY_BUCKET_MS + 2000u); /* 1.14 V: not back yet */
    CHECK(b.low && ha_battery_percent(&b, 2) == 10);
    ha_battery_update(&b, 2, 3300, t + 2 * HA_BATTERY_BUCKET_MS + 3000u); /* new cells, over full */
    CHECK(!b.low && ha_battery_percent(&b, 2) == 100);
    /* A long silence starts afresh, keeping the low flag until a reading says otherwise. */
    b = (struct ha_battery){0};
    ha_battery_update(&b, 3, 3000, t);
    CHECK(b.low);
    ha_battery_update(&b, 3, 3400, t + 10 * HA_BATTERY_BUCKET_MS);
    CHECK(b.low && ha_battery_percent(&b, 3) == 8);

    /* Level and low on the device's state and as entities, for a known kind only. */
    struct ha_device d = {.kind = HA_KIND_VALVE};
    ha_battery_update(&d.battery, 2, 2900, t);
    CHECK(ha_device_entities(&d) & 1ull << HA_BATTERY_LEVEL && ha_device_entities(&d) & 1ull << HA_BATTERY_LOW);
    char out[256];
    CHECK(ha_device_state(out, sizeof out, &d) && strstr(out, "\"battery_level\":87,\"battery_low\":false"));
    d.kind = HA_KIND_UNKNOWN;
    CHECK(!(ha_device_entities(&d) & 1ull << HA_BATTERY_LEVEL));
    CHECK(ha_device_state(out, sizeof out, &d) && !strstr(out, "battery_level"));
    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "VA1234567890", HA_BATTERY_LOW));
    CHECK(strcmp(topic, "homeassistant/binary_sensor/tado_VA1234567890/battery_low/config") == 0 &&
          strstr(payload, "\"device_class\":\"battery\"") && strstr(payload, "\"entity_category\":\"diagnostic\""));
    CHECK(ha_device_discovery(topic, sizeof topic, payload, sizeof payload, "VA1234567890", HA_BATTERY_LEVEL));
    CHECK(strstr(payload, "\"unit_of_measurement\":\"%\"") && strstr(payload, "value_json.battery_level"));
}

/* A room's open window: a window binary sensor on its state, and a button
 * that closes it, for every room the gateway knows. */
static void a_rooms_window_sensor_and_button(void)
{
    struct tado_report none = {0};
    CHECK(ha_zone_entities(&none, &(struct ha_target){.known = true, .served = true}) ==
          (1ull << HA_ZONE_WINDOW | 1ull << HA_ZONE_WINDOW_RESET | 1ull << HA_ZONE_CLIMATE));
    CHECK(ha_zone_entities(&none, &(struct ha_target){.known = true}) == 1ull << HA_ZONE_CLIMATE); /* no device */
    char topic[96], payload[HA_PAYLOAD_MAX];
    CHECK(ha_zone_discovery(topic, sizeof topic, payload, sizeof payload, 4, "Den", HA_ZONE_WINDOW));
    CHECK(strcmp(topic, "homeassistant/binary_sensor/tado_zone_4/window/config") == 0);
    CHECK(strstr(payload, "\"device_class\":\"window\"") && strstr(payload, "\"state_topic\":\"tado/zone/4/state\"") &&
          strstr(payload, "value_json.window | default(false)") && !strstr(payload, "entity_category"));
    CHECK(ha_zone_discovery(topic, sizeof topic, payload, sizeof payload, 4, "Den", HA_ZONE_WINDOW_RESET));
    CHECK(strcmp(topic, "homeassistant/button/tado_zone_4/window_reset/config") == 0);
    CHECK(strstr(payload, "\"command_topic\":\"tado/zone/4/window/set\"") && strstr(payload, "\"payload_press\":\"reset\"") &&
          strstr(payload, "\"identifiers\":[\"tado_zone_4\"]"));
}

void run_ha_tests(void)
{
    reads_a_zone_command_topic();
    a_rooms_window_sensor_and_button();
    rates_a_battery_as_freedo_does();
    away_and_boost();
    a_room_is_a_climate_entity();
    a_valves_child_lock_switch();
    a_valves_status_and_calibration();
    a_valves_motor_counters_raw();
    outside_zero_is_unknown_and_readings_below_zero();
    the_boiler_on_the_thermostats_device();
    reads_a_setpoint();
    reads_a_sensors_temperature();
    a_discovery_config_byte_for_byte();
    only_letters_and_digits_go_into_a_topic();
    temperatures_below_zero_and_whole_ones();
    a_zone_shows_the_setpoint_it_heats_to();
}
