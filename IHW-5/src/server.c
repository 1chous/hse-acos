#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    struct sockaddr_in address;
    char token[TOKEN_SIZE];
    long long retry;
    int stopped;
} Peer;

static Model model;
static Peer peers[MAX_ACTORS];
static int socket_fd = -1, log_fd = -1, io_error;
static long long origin;

void event(const char *format, ...)
{
    char message[400];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(message) ||
        dprintf(log_fd, "%8lld ms | %s\n", now_ms() - origin, message) < 0 ||
        dprintf(1, "%8lld ms | %s\n", now_ms() - origin, message) < 0) io_error = 1;
}

static void reply(const struct sockaddr_in *address, const char *line)
{
    if (send_packet(socket_fd, address, line)) io_error = 1;
}

void send_actor(int actor)
{
    Actor *a = &model.actor[actor];
    if (!a->online || !a->action) return;
    char line[LINE_SIZE];
    snprintf(line, sizeof(line), "DO %s %lu %d %d %d", peers[actor].token,
             a->sequence, a->delay, a->action, a->argument);
    reply(&peers[actor].address, line);
    peers[actor].retry = now_ms() + RETRY_MS;
}

static int same_address(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_family == b->sin_family && a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
}

static int find_peer(const struct sockaddr_in *address, const char *token)
{
    for (int i = 0; i < model.cfg.lifts + model.cfg.passengers; ++i)
        if (model.actor[i].online && same_address(address, &peers[i].address) &&
            !strcmp(token, peers[i].token)) return i;
    return -1;
}

static void registration(const struct sockaddr_in *address, char **fields)
{
    int id, actor = -1;
    if (!valid_token(fields[3])) return;
    char response[80];
    if (!parse_number(fields[2], 1, MAX_PASSENGERS, &id)) {
        if (!strcmp(fields[1], "L") && id <= model.cfg.lifts) actor = id - 1;
        if (!strcmp(fields[1], "P") && id <= model.cfg.passengers)
            actor = model.cfg.lifts + id - 1;
    }
    if (actor < 0) {
        snprintf(response, sizeof(response), "REJECT %s invalid_role_or_id", fields[3]);
    } else if (model.actor[actor].online &&
               (!same_address(address, &peers[actor].address) ||
                strcmp(fields[3], peers[actor].token))) {
        snprintf(response, sizeof(response), "REJECT %s duplicate_id", fields[3]);
    } else {
        if (!model.actor[actor].online) {
            peers[actor].address = *address;
            memcpy(peers[actor].token, fields[3], TOKEN_SIZE);
            model.actor[actor].online = 1;
            event("Участник %s%d зарегистрирован", fields[1], id);
        }
        snprintf(response, sizeof(response), "OK %s", fields[3]);
    }
    reply(address, response);
    if (actor >= 0 && find_peer(address, fields[3]) == actor) send_actor(actor);
}

static void handle_packet(struct sockaddr_in *address, char *line, int finishing)
{
    char *fields[5];
    int count = split_fields(line, fields, 5);
    if (!finishing && count == 4 && !strcmp(fields[0], "HELLO")) {
        registration(address, fields);
        return;
    }
    if (count < 2) return;
    int actor = find_peer(address, fields[1]);
    if (actor < 0) return;
    if (finishing) {
        if (count == 2 && !strcmp(fields[0], "BYE")) peers[actor].stopped = 1;
        return;
    }
    int sequence;
    if (count == 3 && !strcmp(fields[0], "ACK") &&
        !parse_number(fields[2], 1, INT_MAX, &sequence))
        model_ack(&model, actor, (unsigned long)sequence);
}

static int receive_packets(int finishing)
{
    for (int i = 0; i < 64; ++i) {
        char line[LINE_SIZE];
        struct sockaddr_in address;
        int result = receive_packet(socket_fd, &address, line);
        if (result < 0) return -1;
        if (!result) break;
        if (result == 1) handle_packet(&address, line, finishing);
    }
    return 0;
}

static void finish_clients(const char *reason)
{
    long long until = now_ms() + FINISH_MS, retry = 0;
    while (now_ms() < until) {
        int pending = 0;
        long long now = now_ms();
        for (int i = 0; i < model.cfg.lifts + model.cfg.passengers; ++i) {
            if (!model.actor[i].online || peers[i].stopped) continue;
            pending = 1;
            if (now >= retry) {
                char line[80];
                snprintf(line, sizeof(line), "STOP %s %s", peers[i].token, reason);
                reply(&peers[i].address, line);
            }
        }
        if (!pending) return;
        if (now >= retry) retry = now + RETRY_MS;
        struct pollfd p = { .fd = socket_fd, .events = POLLIN };
        if (poll(&p, 1, 20) < 0 && errno != EINTR) { io_error = 1; return; }
        if (receive_packets(1)) { io_error = 1; return; }
    }
}

int main(int argc, char **argv)
{
    Config cfg;
    if (argc != 5) {
        dprintf(2, "Использование: %s IP PORT INPUT LOG\n", argv[0]);
        return 2;
    }
    if (read_config(argv[3], &cfg)) {
        dprintf(2, "Некорректный входной файл\n");
        return 1;
    }
    setup_signals();
    socket_fd = bind_udp(argv[1], argv[2]);
    if (socket_fd < 0) { perror("bind UDP"); return 1; }
    log_fd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (log_fd < 0) { perror("log"); close(socket_fd); return 1; }
    model_init(&model, &cfg);
    origin = now_ms();
    if (dprintf(1, "Готово: UDP %s:%s; ожидаются %d участников\n",
                argv[1], argv[2], cfg.lifts + cfg.passengers) < 0) io_error = 1;
    int result = 0;
    while (!stop_signal && !model.failed && !io_error) {
        struct pollfd p = { .fd = socket_fd, .events = POLLIN };
        if (poll(&p, 1, 20) < 0) {
            if (errno == EINTR) continue;
            perror("poll"); result = 1; break;
        }
        if (p.revents & POLLNVAL || receive_packets(0)) {
            result = 1;
            break;
        }
        model_step(&model);
        long long now = now_ms();
        for (int i = 0; i < cfg.lifts + cfg.passengers; ++i)
            if (model.actor[i].action && now >= peers[i].retry) send_actor(i);
        if (model_done(&model)) break;
    }
    if (model.failed || io_error) result = 1;
    if (stop_signal) result = 128 + stop_signal;
    event("Итог: доставлено %d/%d; среднее ожидание посадки %.2f ms (%d пассажиров)",
          model.delivered, cfg.passengers,
          model.boarded ? (double)model.waiting_total / model.boarded : 0, model.boarded);
    for (int p = 0; p < cfg.passengers; ++p)
        if (model.passenger[p].state != DELIVERED)
            event("Пассажир %d, %d -> %d: %s; назначенный лифт %d", p + 1,
                  cfg.from[p], cfg.to[p], passenger_state(model.passenger[p].state),
                  model.passenger[p].lift + 1);
    if (io_error) result = 1;
    finish_clients(result == 1 ? "ERROR" : result ? "INTERRUPTED" : "DONE");
    if (dprintf(1, "Завершение: доставлено %d/%d; код %d\n",
                model.delivered, cfg.passengers, result) < 0) io_error = 1;
    if (close(log_fd)) io_error = 1;
    if (close(socket_fd)) io_error = 1;
    return io_error ? 1 : result;
}
