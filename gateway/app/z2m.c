#include "z2m.h"

#include <string.h>

void z2m_scan_start(struct z2m_scan *s)
{
    memset(s, 0, sizeof *s);
}

/* A string just ended: a key when ':' follows, else a value. */
static void string_ended(struct z2m_scan *s, bool is_key)
{
    if (is_key) {
        size_t n = s->too_long ? 0 : s->string_len < sizeof s->key - 1 ? s->string_len : sizeof s->key - 1;
        memcpy(s->key, s->string, n);
        s->key[n] = '\0';
        return;
    }
    /* The array is depth 1, a device's object depth 2. */
    if (s->depth == 2 && strcmp(s->key, "friendly_name") == 0) {
        /* Only a name a room's topic takes (install_topic_ok): no quotes,
         * backslashes or MQTT wildcards. */
        s->has_name = !s->too_long && !strpbrk(s->string, "\"\\+#");
        memcpy(s->name, s->string, s->string_len + 1);
    } else if (s->depth > 2 && strcmp(s->key, "property") == 0 && !s->too_long && strcmp(s->string, "temperature") == 0) {
        s->has_temperature = true;
    }
}

void z2m_scan_feed(struct z2m_scan *s, const char *piece, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        char c = piece[i];
        if (s->in_string) {
            if (s->escaped) {
                s->escaped = false;
                if (c != '"' && c != '\\' && c != '/')
                    s->too_long = true; /* \n, \u00e9, ...: not the name the topic has */
            } else if (c == '\\') {
                s->escaped = true;
                continue; /* the escaped character is kept as it is */
            } else if (c == '"') {
                s->in_string = false;
                s->after_string = true;
                s->string[s->string_len] = '\0';
                continue;
            }
            if (s->string_len < Z2M_NAME_MAX)
                s->string[s->string_len++] = c;
            else
                s->too_long = true;
            continue;
        }
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
            continue;
        if (s->after_string) {
            s->after_string = false;
            string_ended(s, c == ':');
            if (c == ':')
                continue;
        }
        switch (c) {
        case '"':
            s->in_string = true;
            s->string_len = 0;
            s->too_long = false;
            break;
        case '{':
        case '[':
            if (++s->depth == 2)
                s->has_name = s->has_temperature = s->disabled = false; /* a device starts */
            break;
        case '}':
        case ']':
            if (s->depth == 2 && s->has_name && s->has_temperature && !s->disabled) {
                if (s->n_sensors < Z2M_SENSORS)
                    memcpy(s->sensors[s->n_sensors++], s->name, sizeof s->name);
                else
                    s->more = true;
            }
            if (s->depth > 0)
                s->depth--;
            break;
        default:
            if (s->depth == 2 && c == 't' && strcmp(s->key, "disabled") == 0)
                s->disabled = true; /* "disabled":true; false has no t */
            break;
        }
    }
}
