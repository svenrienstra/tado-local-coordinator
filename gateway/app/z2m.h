#ifndef Z2M_H
#define Z2M_H

#include <stdbool.h>
#include <stddef.h>

/* Zigbee2MQTT's device list (zigbee2mqtt/bridge/devices, retained): which
 * devices measure a temperature, to offer their topics for a room. The list
 * is a JSON array of devices, each with "friendly_name" and, deep in its
 * definition, exposes with "property":"temperature". It can be 100 KB and
 * more, so it is scanned as it comes, a piece at a time, without keeping it:
 * a device whose name is longer than Z2M_NAME_MAX, holds what a topic may
 * not (quotes, backslashes, '+', '#') or a JSON escape it cannot be read
 * back from, or that is disabled in Zigbee2MQTT, is left out. Only the
 * default base topic is read. */
#define Z2M_BASE       "zigbee2mqtt"
#define Z2M_DEVICES    Z2M_BASE "/bridge/devices"
#define Z2M_NAME_MAX   51 /* "zigbee2mqtt/" and the name: a room's topic, INSTALL_TOPIC_MAX */
#define Z2M_SENSORS    24

struct z2m_scan {
    int depth;
    bool in_string, escaped, after_string, too_long;
    char string[Z2M_NAME_MAX + 1];
    size_t string_len;
    char key[16];  /* the last key, cut short */
    char name[Z2M_NAME_MAX + 1];
    bool has_name, has_temperature, disabled;
    /* What it found, in the list's order. */
    char sensors[Z2M_SENSORS][Z2M_NAME_MAX + 1];
    size_t n_sensors;
    bool more;     /* more were found than fit */
};

void z2m_scan_start(struct z2m_scan *s);
/* The next piece of the list, in order. */
void z2m_scan_feed(struct z2m_scan *s, const char *piece, size_t len);

#endif
