#include "netcfg.h"

#include <string.h>

#include "web.h"

/* A field into out (cap with its NUL); missing is "" when not required. */
static bool field(const char *body, size_t len, const char *key, char *out, size_t cap, bool required)
{
    enum web_field f = web_form(body, len, key, out, cap);
    if (f == WEB_FIELD_MISSING) {
        out[0] = '\0';
        return !required;
    }
    return f == WEB_FIELD_OK && (!required || out[0]);
}

static bool all_hex(const char *s)
{
    for (; *s; s++)
        if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f') || (*s >= 'A' && *s <= 'F')))
            return false;
    return true;
}

const char *netcfg_from_form(const char *body, size_t len, struct netcfg *out)
{
    memset(out, 0, sizeof *out);
    if (!field(body, len, "ssid", out->ssid, sizeof out->ssid, true))
        return "the WiFi name: 1 to 32 bytes";
    if (!field(body, len, "wifi_pass", out->wifi_pass, sizeof out->wifi_pass, false))
        return "the WiFi password: 8 to 63 characters, or none for an open network";
    size_t wl = strlen(out->wifi_pass);
    if (wl && (wl < 8 || (wl == 64 && !all_hex(out->wifi_pass))))
        return "the WiFi password: 8 to 63 characters, or none for an open network";
    bool uri = field(body, len, "mqtt_uri", out->mqtt_uri, sizeof out->mqtt_uri, true);
    size_t scheme = strncmp(out->mqtt_uri, "mqtt://", 7) == 0    ? 7
                    : strncmp(out->mqtt_uri, "mqtts://", 8) == 0 ? 8
                                                                 : 0;
    if (!uri || !scheme || strlen(out->mqtt_uri) <= scheme || strchr(out->mqtt_uri, '@'))
        return "the MQTT broker: mqtt://host or mqtt://host:port (user and password in their own fields)";
    if (!field(body, len, "mqtt_user", out->mqtt_user, sizeof out->mqtt_user, false) ||
        !field(body, len, "mqtt_pass", out->mqtt_pass, sizeof out->mqtt_pass, false))
        return "the MQTT user and password: up to 64 bytes each";
    if (!field(body, len, "web_pass", out->web_pass, sizeof out->web_pass, true) || strlen(out->web_pass) < 6)
        return "the page's password: 6 to 64 bytes (it guards the heating)";
    return NULL;
}
