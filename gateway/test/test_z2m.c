/* Zigbee2MQTT's device list scanned for temperature sensors, in pieces. */

#include <string.h>

#include "harness.h"
#include "z2m.h"

/* As Zigbee2MQTT publishes bridge/devices, trimmed: the coordinator, a light,
 * two temperature sensors (one nested in a composite's features), a router
 * that only knows its own chip's temperature, and odd names. */
static const char DEVICES[] =
    "[{\"ieee_address\":\"0x00124b0000000001\",\"type\":\"Coordinator\",\"friendly_name\":\"Coordinator\",\"definition\":null},"
    "{\"friendly_name\":\"Hall light\",\"type\":\"Router\",\"definition\":{\"model\":\"L1\",\"exposes\":[{\"type\":\"light\","
    "\"features\":[{\"name\":\"state\",\"property\":\"state\"},{\"name\":\"brightness\",\"property\":\"brightness\"}]}]}},"
    "{\"friendly_name\":\"Woonkamer temperatuur\",\"type\":\"EndDevice\",\"definition\":{\"exposes\":["
    "{\"type\":\"numeric\",\"name\":\"battery\",\"property\":\"battery\"},"
    "{\"type\":\"numeric\",\"name\":\"temperature\",\"property\":\"temperature\",\"unit\":\"\\u00b0C\"},"
    "{\"type\":\"numeric\",\"name\":\"humidity\",\"property\":\"humidity\"}]},\"supported\":true},"
    "{\"friendly_name\":\"Plug\",\"type\":\"Router\",\"definition\":{\"exposes\":["
    "{\"type\":\"numeric\",\"name\":\"device_temperature\",\"property\":\"device_temperature\"}]}},"
    "{\"definition\":{\"exposes\":[{\"type\":\"composite\",\"features\":[{\"property\":\"temperature\"}]}]},"
    "\"friendly_name\":\"Air quality\"},"
    "{\"friendly_name\":\"Odd \\\"one\\\"\",\"definition\":{\"exposes\":[{\"property\":\"temperature\"}]}},"
    "{\"friendly_name\":\"Caf\\u00e9\",\"definition\":{\"exposes\":[{\"property\":\"temperature\"}]}},"
    "{\"friendly_name\":\"Spare\",\"disabled\":true,\"definition\":{\"exposes\":[{\"property\":\"temperature\"}]}},"
    "{\"friendly_name\":\"A name far too long for a room's topic, which holds sixty-three bytes\","
    "\"definition\":{\"exposes\":[{\"property\":\"temperature\"}]}}]";

static void finds_the_temperature_sensors(void)
{
    for (size_t step = 1; step <= 7; step++) { /* any split, a byte at a time up */
        struct z2m_scan s;
        z2m_scan_start(&s);
        for (size_t at = 0; at < sizeof DEVICES - 1; at += step) {
            size_t n = sizeof DEVICES - 1 - at < step ? sizeof DEVICES - 1 - at : step;
            z2m_scan_feed(&s, DEVICES + at, n);
        }
        CHECK(s.n_sensors == 2 && strcmp(s.sensors[0], "Woonkamer temperatuur") == 0 &&
              strcmp(s.sensors[1], "Air quality") == 0); /* the name after its exposes, too */
    }
}

void run_z2m_tests(void)
{
    finds_the_temperature_sensors();
}
