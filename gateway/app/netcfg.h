#ifndef NETCFG_H
#define NETCFG_H

#include <stdbool.h>
#include <stddef.h>

/* How the gateway reaches the network: its WiFi, its MQTT broker and the
 * page's password. Kept in NVS once set on the setup page (docs/PLAN.md
 * "Installing and updating for others"); a build may also carry them, used
 * where NVS has none. Nothing here is ever shown, logged or sent back. */
#define NETCFG_SSID_MAX 32  /* bytes, as WiFi allows */
#define NETCFG_WIFI_PASS_MAX 64 /* WPA: 8-63 characters, or 64 hex digits */
#define NETCFG_URI_MAX 127
#define NETCFG_FIELD_MAX 64 /* MQTT user and password, the page's password */

struct netcfg {
    char ssid[NETCFG_SSID_MAX + 1];
    char wifi_pass[NETCFG_WIFI_PASS_MAX + 1];
    char mqtt_uri[NETCFG_URI_MAX + 1]; /* mqtt://host[:port] or mqtts://... */
    char mqtt_user[NETCFG_FIELD_MAX + 1];
    char mqtt_pass[NETCFG_FIELD_MAX + 1];
    char web_pass[NETCFG_FIELD_MAX + 1];
};

/* The setup page's form (ssid, wifi_pass, mqtt_uri, mqtt_user, mqtt_pass,
 * web_pass), as it was typed: nothing is trimmed, as a name or a password
 * may end in a space. NULL when it is fit to keep; else what is wrong. */
const char *netcfg_from_form(const char *body, size_t len, struct netcfg *out);

#endif
