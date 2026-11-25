#include "common.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t stop_signal;
static void on_signal(int number) { stop_signal = number; }

void setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_signal;
    if (sigaction(SIGINT, &sa, NULL) || sigaction(SIGTERM, &sa, NULL)) {
        perror("sigaction"); exit(1);
    }
    sa.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &sa, NULL)) { perror("sigaction"); exit(1); }
}

long long now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) { perror("clock_gettime"); exit(1); }
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int address(const char *ip, const char *port, struct sockaddr_in *a)
{
    int number;
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    if (parse_number(port, 1, 65535, &number) ||
        inet_pton(AF_INET, ip, &a->sin_addr) != 1) { errno = EINVAL; return -1; }
    a->sin_port = htons((unsigned short)number);
    return 0;
}

int listen_tcp(const char *ip, const char *port)
{
    struct sockaddr_in a;
    if (address(ip, port, &a)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0), yes = 1;
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) ||
        bind(fd, (struct sockaddr *)&a, sizeof(a)) || listen(fd, 64) || nonblocking(fd)) {
        close(fd); return -1;
    }
    return fd;
}

int connect_tcp(const char *ip, const char *port)
{
    struct sockaddr_in a;
    if (address(ip, port, &a)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (nonblocking(fd)) { close(fd); return -1; }
    if (!connect(fd, (struct sockaddr *)&a, sizeof(a))) return fd;
    if (errno != EINPROGRESS) { close(fd); return -1; }
    struct pollfd p = { .fd = fd, .events = POLLOUT };
    long long deadline = now_ms() + 5000;
    int status;
    do {
        long long left = deadline - now_ms();
        status = poll(&p, 1, left > 0 ? (int)left : 0);
    } while (status < 0 && errno == EINTR && !stop_signal);
    int error = 0;
    socklen_t size = sizeof(error);
    if (status <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) || error) {
        if (error) errno = error;
        else if (!status) errno = ETIMEDOUT;
        close(fd); return -1;
    }
    return fd;
}

void connection_init(Connection *c, int fd)
{
    memset(c, 0, sizeof(*c));
    c->fd = fd; c->actor = -1; c->accepted = now_ms();
}

int queue_line(Connection *c, const char *line)
{
    size_t n = strlen(line);
    if (n + 1 > BUFFER_SIZE - c->length) {
        memmove(c->output, c->output + c->sent, c->length - c->sent);
        c->length -= c->sent; c->sent = 0;
    }
    if (n + 1 > BUFFER_SIZE - c->length) { c->failed = 1; return -1; }
    memcpy(c->output + c->length, line, n);
    c->length += n;
    c->output[c->length++] = '\n';
    return 0;
}

int receive_data(Connection *c)
{
    ssize_t n = recv(c->fd, c->input + c->used, LINE_SIZE - 1 - c->used, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 2;
    if (n <= 0) return (int)n;
    if (memchr(c->input + c->used, 0, (size_t)n)) return -1;
    c->used += (size_t)n;
    c->input[c->used] = 0;
    return 1;
}

int next_line(Connection *c, char *line)
{
    char *end = memchr(c->input, '\n', c->used);
    if (!end) return c->used == LINE_SIZE - 1 ? -1 : 0;
    size_t n = (size_t)(end - c->input);
    memcpy(line, c->input, n); line[n] = 0;
    memmove(c->input, end + 1, c->used - n - 1);
    c->used -= n + 1;
    return 1;
}

int flush_output(Connection *c)
{
    while (c->sent < c->length) {
        ssize_t n = send(c->fd, c->output + c->sent, c->length - c->sent, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (n <= 0) return -1;
        c->sent += (size_t)n;
    }
    c->sent = c->length = 0;
    return 0;
}

int run_client(const char *ip, const char *port, const char *hello, int observer)
{
    setup_signals();
    Connection *c = calloc(1, sizeof(*c));
    if (!c) { perror("calloc"); return 1; }
    int fd = connect_tcp(ip, port);
    if (fd < 0) { perror("connect"); free(c); return 1; }
    connection_init(c, fd);
    queue_line(c, hello);
    unsigned long current = 0;
    long long due = 0;
    int result = 1, registered = 0;
    while (!stop_signal) {
        if (c->failed || flush_output(c)) break;
        if (current && due && now_ms() >= due) {
            char ack[80];
            snprintf(ack, sizeof(ack), "ACK %lu", current);
            queue_line(c, ack); due = 0;
        }
        struct pollfd p = { .fd = fd, .events = POLLIN };
        if (c->length > c->sent) p.events |= POLLOUT;
        int status = poll(&p, 1, 50);
        if (status < 0) { if (errno == EINTR) continue; break; }
        if (!registered && now_ms() - c->accepted > 5000) break;
        if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
            if (receive_data(c) <= 0) break;
            char line[LINE_SIZE];
            int n;
            while ((n = next_line(c, line)) > 0) {
                if (!strncmp(line, "STOP ", 5)) {
                    result = !strcmp(line + 5, "ERROR") ? 1 : 0;
                    dprintf(STDOUT_FILENO, "%s\n", line);
                    goto finish;
                }
                if (!strcmp(line, "OK")) registered = 1;
                if (!strncmp(line, "REJECT ", 7)) {
                    dprintf(STDERR_FILENO, "%s\n", line); goto finish;
                }
                if (observer) {
                    if (dprintf(STDOUT_FILENO, "%s\n", line) < 0) goto finish;
                    continue;
                }
                unsigned long sequence;
                int delay, argument, action;
                char extra;
                if (sscanf(line, "DO %lu %d %d %d %c", &sequence, &delay,
                           &action, &argument, &extra) == 4 && sequence && delay >= 0 &&
                    action >= APPEAR && action <= LEAVE) {
                    if (sequence != current) {
                        current = sequence; due = now_ms() + delay;
                        const char *names[] = { "", "появление пассажира", "движение лифта",
                            "открытие дверей", "закрытие дверей", "посадка", "высадка" };
                        dprintf(STDOUT_FILENO, "Команда %lu: %s, аргумент %d, задержка %d ms\n",
                                sequence, names[action],
                                argument + (action == APPEAR || action == BOARD || action == LEAVE), delay);
                    }
                } else if (strcmp(line, "OK")) goto finish;
            }
            if (n < 0) break;
        }
        if (p.revents & POLLNVAL) break;
    }
    if (stop_signal) result = 128 + stop_signal;
finish:
    close(fd); free(c);
    return result;
}
