#include "common.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static Model model;
static Connection *peers;
static int actor_peer[MAX_ACTORS], log_fd = -1, io_error;
static long long origin;

void event(const char *format, ...)
{
    char message[400], line[LINE_SIZE];
    va_list args;
    va_start(args, format); vsnprintf(message, sizeof(message), format, args); va_end(args);
    snprintf(line, sizeof(line), "%8lld ms | %s", now_ms() - origin, message);
    if (dprintf(log_fd, "%s\n", line) < 0) io_error = 1;
    for (int i = 0; i < MAX_PEERS; ++i)
        if (peers[i].fd >= 0 && peers[i].role == 'O') queue_line(&peers[i], line);
}

void send_actor(int actor)
{
    int i = actor_peer[actor];
    if (i < 0 || !model.actor[actor].action) return;
    char line[LINE_SIZE];
    model_command(&model.actor[actor], line, sizeof(line));
    queue_line(&peers[i], line);
}

static void disconnect_peer(int i)
{
    Connection *c = &peers[i];
    int actor = c->actor;
    close(c->fd); c->fd = -1; c->role = 0;
    if (actor >= 0) {
        actor_peer[actor] = -1; model.actor[actor].online = 0;
        event("Участник %c%d отключён; подтверждённое состояние сохранено",
              actor < model.cfg.lifts ? 'L' : 'P',
              actor < model.cfg.lifts ? actor + 1 : actor - model.cfg.lifts + 1);
    }
}

static void snapshot(Connection *c)
{
    const char *phases[] = { "свободен", "к месту посадки", "открытие для посадки",
        "посадка", "закрытие после посадки", "к месту высадки",
        "открытие для высадки", "высадка", "закрытие после высадки" };
    char line[LINE_SIZE];
    snprintf(line, sizeof(line), "Снимок: %s, этажей %d, лифтов %d, мест %d, пассажиров %d, доставлено %d",
             model.started ? "моделирование идёт" : "ожидание участников", model.cfg.floors,
             model.cfg.lifts, model.cfg.capacity, model.cfg.passengers, model.delivered);
    queue_line(c, line);
    for (int i = 0; i < model.cfg.lifts; ++i) {
        Lift *l = &model.lift[i];
        snprintf(line, sizeof(line), "Лифт %d: этаж %d, двери %s, занято %d/%d, фаза %s, сеть %s",
                 i + 1, l->floor, l->doors ? "открыты" : "закрыты", l->load,
                 model.cfg.capacity, phases[l->phase], model.actor[i].online ? "подключён" : "отключён");
        queue_line(c, line);
    }
    for (int p = 0; p < model.cfg.passengers; ++p) {
        Passenger *v = &model.passenger[p];
        snprintf(line, sizeof(line), "Пассажир %d: %d -> %d, %s, лифт %d, сеть %s", p + 1,
                 model.cfg.from[p], model.cfg.to[p], passenger_state(v->state), v->lift + 1,
                 model.actor[model.cfg.lifts + p].online ? "подключён" : "отключён");
        queue_line(c, line);
    }
    queue_line(c, "Конец снимка");
}

static int handle_line(int i, const char *line)
{
    Connection *c = &peers[i];
    if (!c->role) {
        char role, id_text[32], extra;
        int id;
        if (sscanf(line, "HELLO %c %31s %c", &role, id_text, &extra) != 2 ||
            parse_number(id_text, 0, MAX_PASSENGERS, &id)) return -1;
        if (role == 'O' && id == 0) {
            c->role = role; queue_line(c, "OK"); snapshot(c); return 0;
        }
        int actor;
        if (role == 'L' && id >= 1 && id <= model.cfg.lifts) actor = id - 1;
        else if (role == 'P' && id >= 1 && id <= model.cfg.passengers) actor = model.cfg.lifts + id - 1;
        else return -1;
        if (actor_peer[actor] >= 0) {
            queue_line(c, "REJECT номер уже подключён");
            flush_output(c); return -1;
        }
        c->role = role; c->actor = actor;
        actor_peer[actor] = i; model.actor[actor].online = 1;
        queue_line(c, "OK");
        event("Участник %c%d подключён", role, id);
        send_actor(actor);
        return 0;
    }
    int sequence;
    if (c->actor < 0 || strncmp(line, "ACK ", 4) ||
        parse_number(line + 4, 1, 2147483647, &sequence)) return -1;
    return model_ack(&model, c->actor, (unsigned long)sequence);
}

static void finish_clients(const char *reason)
{
    char line[LINE_SIZE];
    snprintf(line, sizeof(line), "STOP %s", reason);
    for (int i = 0; i < MAX_PEERS; ++i)
        if (peers[i].fd >= 0) queue_line(&peers[i], line);
    long long until = now_ms() + 2000;
    /* Ограниченное ожидание не даёт медленному клиенту удерживать сервер. */
    while (now_ms() < until) {
        int pending = 0;
        struct pollfd fds[MAX_PEERS];
        for (int i = 0; i < MAX_PEERS; ++i) {
            Connection *c = &peers[i];
            if (c->fd >= 0 && (c->failed || flush_output(c))) {
                close(c->fd); c->fd = -1;
            }
            fds[i].fd = c->fd;
            fds[i].events = c->sent < c->length ? POLLOUT : 0;
            if (c->fd >= 0 && c->sent < c->length) pending = 1;
        }
        if (!pending) break;
        if (poll(fds, MAX_PEERS, 20) < 0 && errno != EINTR) break;
    }
}

int main(int argc, char **argv)
{
    Config cfg;
    if (argc != 5) {
        dprintf(2, "Использование: %s IP PORT INPUT LOG\n", argv[0]); return 2;
    }
    if (read_config(argv[3], &cfg)) { dprintf(2, "Некорректный входной файл\n"); return 1; }
    setup_signals();
    int listener = listen_tcp(argv[1], argv[2]);
    if (listener < 0) { perror("listen"); return 1; }
    /* O_EXCL сохраняет существующий журнал вместо его перезаписи. */
    log_fd = open(argv[4], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (log_fd < 0) { perror("log"); close(listener); return 1; }
    peers = calloc(MAX_PEERS, sizeof(*peers));
    if (!peers) { perror("calloc"); close(log_fd); close(listener); return 1; }
    for (int i = 0; i < MAX_PEERS; ++i) peers[i].fd = -1;
    for (int i = 0; i < MAX_ACTORS; ++i) actor_peer[i] = -1;
    model_init(&model, &cfg); origin = now_ms();
    dprintf(1, "Готово: %s:%s; ожидаются %d участников\n", argv[1], argv[2], cfg.lifts + cfg.passengers);
    int result = 0;
    while (!stop_signal && !model.failed && !io_error) {
        struct pollfd fds[MAX_PEERS + 1];
        fds[0] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (int i = 0; i < MAX_PEERS; ++i) {
            Connection *c = &peers[i];
            fds[i + 1] = (struct pollfd){ .fd = c->fd, .events = POLLIN };
            if (c->length > c->sent) fds[i + 1].events |= POLLOUT;
        }
        int status = poll(fds, MAX_PEERS + 1, 20);
        if (status < 0) { if (errno == EINTR) continue; result = 1; break; }
        if (fds[0].revents & POLLIN) {
            /* За один проход принимаем не больше одного соединения на слот. */
            for (int count = 0; count < MAX_PEERS; ++count) {
                int fd = accept(listener, NULL, NULL);
                if (fd < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) result = 1;
                    break;
                }
                int slot = 0;
                while (slot < MAX_PEERS && peers[slot].fd >= 0) ++slot;
                if (slot == MAX_PEERS || nonblocking(fd)) close(fd);
                else connection_init(&peers[slot], fd);
            }
        }
        for (int i = 0; i < MAX_PEERS; ++i) {
            Connection *c = &peers[i];
            if (c->fd < 0) continue;
            short revents = fds[i + 1].fd == c->fd ? fds[i + 1].revents : 0;
            if (revents & (POLLIN | POLLHUP | POLLERR)) {
                int status_read = receive_data(c);
                if (status_read <= 0) c->failed = 1;
                char line[LINE_SIZE];
                int n = 0;
                while (!c->failed && (n = next_line(c, line)) > 0)
                    if (handle_line(i, line)) c->failed = 1;
                if (n < 0) c->failed = 1;
            }
            if ((revents & POLLNVAL) || (!c->role && now_ms() - c->accepted > 5000)) c->failed = 1;
            if (c->failed || flush_output(c)) disconnect_peer(i);
        }
        if (result) break;
        model_step(&model);
        if (model_done(&model)) break;
    }
    if (model.failed || io_error) result = 1;
    if (stop_signal) result = 128 + stop_signal;
    event("Итог: доставлено %d/%d; среднее ожидание посадки %.2f ms (%d пассажиров)",
          model.delivered, cfg.passengers, model.boarded ? (double)model.waiting_total / model.boarded : 0, model.boarded);
    for (int p = 0; p < cfg.passengers; ++p)
        if (model.passenger[p].state != DELIVERED)
            event("Пассажир %d, %d -> %d: %s; назначенный лифт %d", p + 1,
                  cfg.from[p], cfg.to[p], passenger_state(model.passenger[p].state), model.passenger[p].lift + 1);
    finish_clients(result == 1 ? "ERROR" : result ? "INTERRUPTED" : "DONE");
    dprintf(1, "Завершение: доставлено %d/%d; код %d\n", model.delivered, cfg.passengers, result);
    for (int i = 0; i < MAX_PEERS; ++i) if (peers[i].fd >= 0) close(peers[i].fd);
    free(peers);
    if (close(log_fd)) result = 1;
    close(listener);
    return io_error ? 1 : result;
}
