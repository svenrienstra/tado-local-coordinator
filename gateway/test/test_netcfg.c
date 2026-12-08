/* The setup page's form: the network settings as typed, checked. */

#include <string.h>

#include "harness.h"
#include "netcfg.h"

#define FORM(s) netcfg_from_form(s, sizeof s - 1, &c)

static void takes_what_was_typed(void)
{
    struct netcfg c;
    /* As a browser sends it: a space as '+', and & + % = encoded. */
    CHECK(FORM("ssid=Home+WiFi+&wifi_pass=p%26ss%2Bw%25rd%3D1&mqtt_uri=mqtt%3A%2F%2F192.168.1.10%3A1883"
               "&mqtt_user=ha&mqtt_pass=a%2Bb%26c%3Dd%25&web_pass=s3cret!") == NULL);
    CHECK(strcmp(c.ssid, "Home WiFi ") == 0); /* the trailing space kept */
    CHECK(strcmp(c.wifi_pass, "p&ss+w%rd=1") == 0 && strcmp(c.mqtt_pass, "a+b&c=d%") == 0);
    CHECK(strcmp(c.mqtt_uri, "mqtt://192.168.1.10:1883") == 0 && strcmp(c.mqtt_user, "ha") == 0);
    /* An open network, no MQTT login: fine. */
    CHECK(FORM("ssid=Open&mqtt_uri=mqtt%3A%2F%2Fbroker&web_pass=123456") == NULL && !c.wifi_pass[0] && !c.mqtt_user[0]);
    /* A one-letter host, either scheme. */
    CHECK(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2Fb&web_pass=123456") == NULL && strcmp(c.mqtt_uri, "mqtt://b") == 0);
    /* WPA's 64 hex digits. */
    CHECK(FORM("ssid=x&wifi_pass=0123456789abcdef0123456789abcdef0123456789abcdef0123456789ABCDEF"
               "&mqtt_uri=mqtts%3A%2F%2Fb&web_pass=123456") == NULL);
}

static void refuses_what_cannot_work(void)
{
    struct netcfg c;
    CHECK(FORM("wifi_pass=12345678&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=123456") != NULL);  /* no WiFi name */
    CHECK(FORM("ssid=x&wifi_pass=1234567&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=123456") != NULL); /* too short for WPA */
    CHECK(FORM("ssid=x&wifi_pass=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdeZ"
               "&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=123456") != NULL); /* 64, not hex */
    CHECK(FORM("ssid=123456789012345678901234567890123&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=123456") != NULL); /* 33 bytes */
    CHECK(FORM("ssid=x&mqtt_uri=http%3A%2F%2Fb&web_pass=123456") != NULL);
    CHECK(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2F&web_pass=123456") != NULL);
    CHECK(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2Fuser%3Apass%40b&web_pass=123456") != NULL); /* a login in the URI */
    /* Each refused for its own field, not one before it. */
    CHECK(strstr(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=12345"), "page's password")); /* too short */
    CHECK(strstr(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2Fbb"), "page's password"));
    CHECK(strstr(FORM("ssid=x&mqtt_uri=mqtt%3A%2F%2Fbb&web_pass=123456&mqtt_pass=%ZZ"), "MQTT user")); /* malformed */
}

void run_netcfg_tests(void)
{
    takes_what_was_typed();
    refuses_what_cannot_work();
}
