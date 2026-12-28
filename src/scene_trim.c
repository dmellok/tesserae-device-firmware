/* See scene_trim.h. */
#include "scene_trim.h"

#include <stdbool.h>
#include <string.h>

/* The index just past the string that opens at s[i] (a '"'). */
static size_t past_string(const char *s, size_t i)
{
    for (i++; s[i]; i++) {
        if (s[i] == '\\' && s[i + 1]) i++;
        else if (s[i] == '"') return i + 1;
    }
    return i;
}

static size_t past_space(const char *s, size_t i)
{
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r') i++;
    return i;
}

/* The index just past the value that starts at s[i]. */
static size_t past_value(const char *s, size_t i)
{
    int depth = 0;
    for (; s[i]; i++) {
        const char c = s[i];
        if (c == '"') { i = past_string(s, i) - 1; continue; }
        if (c == '{' || c == '[') depth++;
        else if (c == '}' || c == ']') { if (depth == 0) return i; if (--depth == 0) return i + 1; }
        else if (c == ',' && depth == 0) return i;
    }
    return i;
}

void scene_trim_member(char *json, const char *name)
{
    if (!json || !name) return;
    const size_t name_len = strlen(name);
    size_t i = past_space(json, 0);
    if (json[i] != '{') return;
    i++;
    while (json[i]) {
        i = past_space(json, i);
        if (json[i] != '"') return;                     /* the end of the object, or not JSON */
        const size_t key = i, key_end = past_string(json, i);
        size_t colon = past_space(json, key_end);
        if (json[colon] != ':') return;
        const size_t value_end = past_value(json, past_space(json, colon + 1));
        const bool ours = key_end - key == name_len + 2 && strncmp(json + key + 1, name, name_len) == 0;
        size_t after = past_space(json, value_end);
        if (ours) {
            size_t from = key, to = value_end;
            if (json[after] == ',') {
                to = after + 1;                         /* the comma that follows goes with it */
            } else {
                while (from > 0 && json[from - 1] != ',' && json[from - 1] != '{') from--;
                if (from > 0 && json[from - 1] == ',') from--;   /* the last member: the comma before it */
            }
            memmove(json + from, json + to, strlen(json + to) + 1);
            return;
        }
        if (json[after] != ',') return;
        i = after + 1;
    }
}
