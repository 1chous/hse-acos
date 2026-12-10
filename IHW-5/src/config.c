#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int parse_number(const char *s, int low, int high, int *value)
{
    char *end;
    errno = 0;
    long n = strtol(s, &end, 10);
    if (errno || !*s || *end || n < low || n > high) return -1;
    *value = (int)n;
    return 0;
}

int read_config(const char *path, Config *c)
{
    char data[32768];
    size_t used = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    for (;;) {
        ssize_t n = read(fd, data + used, sizeof(data) - used - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 || (n > 0 && memchr(data + used, 0, (size_t)n))) {
            close(fd);
            return -1;
        }
        if (!n) break;
        used += (size_t)n;
        if (used == sizeof(data) - 1) { close(fd); return -1; }
    }
    if (close(fd) < 0) return -1;
    data[used] = 0;
    memset(c, 0, sizeof(*c));
    int *fields[] = { &c->floors, &c->lifts, &c->capacity, &c->passengers,
        &c->seed, &c->strategy, &c->arrival_min, &c->arrival_max,
        &c->travel_ms, &c->door_ms, &c->board_ms, &c->leave_ms };
    char *save, *word = strtok_r(data, " \t\r\n", &save);
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (!word || parse_number(word, 0, INT_MAX, fields[i])) return -1;
        word = strtok_r(NULL, " \t\r\n", &save);
    }
    if (c->floors < 2 || c->lifts < 1 || c->lifts > MAX_LIFTS ||
        c->capacity < 1 || c->passengers > MAX_PASSENGERS || c->strategy != 0 ||
        c->arrival_min > c->arrival_max) return -1;
    for (int i = 0; i < c->lifts; ++i) {
        if (!word || parse_number(word, 1, c->floors, &c->initial[i])) return -1;
        word = strtok_r(NULL, " \t\r\n", &save);
    }
    uint32_t random = (uint32_t)c->seed;
    long long time = 0;
    for (int i = 0; i < c->passengers; ++i) {
        if (!word || parse_number(word, 1, c->floors, &c->from[i])) return -1;
        word = strtok_r(NULL, " \t\r\n", &save);
        if (!word || parse_number(word, 1, c->floors, &c->to[i]) ||
            c->from[i] == c->to[i]) return -1;
        word = strtok_r(NULL, " \t\r\n", &save);
        random = random * UINT32_C(1664525) + UINT32_C(1013904223);
        time += c->arrival_min + random %
            ((uint32_t)c->arrival_max - (uint32_t)c->arrival_min + 1);
        if (time > INT_MAX) return -1;
        c->arrival[i] = time;
    }
    return word ? -1 : 0;
}
