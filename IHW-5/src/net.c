#include "common.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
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

static int open_udp(const char *ip, const char *port, int server)
{
    struct sockaddr_in address;
    int number;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    if (parse_number(port, 1, 65535, &number) ||
        inet_pton(AF_INET, ip, &address.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    address.sin_port = htons((unsigned short)number);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
        (server ? bind(fd, (struct sockaddr *)&address, sizeof(address)) :
                  connect(fd, (struct sockaddr *)&address, sizeof(address)))) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int bind_udp(const char *ip, const char *port) { return open_udp(ip, port, 1); }
int connect_udp(const char *ip, const char *port) { return open_udp(ip, port, 0); }

int send_packet(int fd, const struct sockaddr_in *address, const char *line)
{
    size_t size = strlen(line);
    if (!size || size >= LINE_SIZE) { errno = EMSGSIZE; return -1; }
    ssize_t n = address ? sendto(fd, line, size, 0,
                                (const struct sockaddr *)address, sizeof(*address)) :
                          send(fd, line, size, 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                 errno == ENOBUFS || errno == ECONNREFUSED || errno == EHOSTUNREACH ||
                 errno == ENETUNREACH)) return 0;
    return n == (ssize_t)size ? 0 : -1;
}

int receive_packet(int fd, struct sockaddr_in *address, char *line)
{
    struct sockaddr_in source;
    socklen_t size = sizeof(source);
    ssize_t n = recvfrom(fd, line, LINE_SIZE, 0, (struct sockaddr *)&source, &size);
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK ||
                 errno == ECONNREFUSED || errno == EHOSTUNREACH ||
                 errno == ENETUNREACH)) return 0;
    if (n < 0) return -1;
    if (!n || n >= LINE_SIZE || memchr(line, 0, (size_t)n)) return 2;
    line[n] = 0;
    if (address) *address = source;
    return 1;
}

int split_fields(char *line, char **fields, int capacity)
{
    int count = 0;
    char *save;
    for (char *word = strtok_r(line, " \t\r\n", &save); word;
         word = strtok_r(NULL, " \t\r\n", &save)) {
        if (count == capacity) return 0;
        fields[count++] = word;
    }
    return count;
}

int valid_token(const char *token)
{
    return strlen(token) == TOKEN_SIZE - 1 &&
           strspn(token, "0123456789abcdef") == TOKEN_SIZE - 1;
}

static int new_token(char *token)
{
    unsigned char bytes[8];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return -1;
    size_t used = 0;
    while (used < sizeof(bytes)) {
        ssize_t n = read(fd, bytes + used, sizeof(bytes) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        used += (size_t)n;
    }
    if (close(fd)) return -1;
    for (size_t i = 0; i < sizeof(bytes); ++i)
        snprintf(token + i * 2, 3, "%02x", (unsigned int)bytes[i]);
    return 0;
}

int run_client(const char *ip, const char *port, char role, int id)
{
    setup_signals();
    char token[TOKEN_SIZE], hello[80], ack[80] = "";
    if (new_token(token)) { perror("token"); return 1; }
    int fd = connect_udp(ip, port);
    if (fd < 0) { perror("socket UDP"); return 1; }
    snprintf(hello, sizeof(hello), "HELLO %c %d %s", role, id, token);
    int result = 1, registered = 0, current = 0, completed = 0;
    long long due = 0, retry = 0, started = now_ms(), finish = 0;
    while (!stop_signal) {
        long long now = now_ms();
        if (finish && now >= finish) goto cleanup;
        if (!registered && now - started >= REGISTER_MS) {
            dprintf(2, "Нет подтверждения регистрации\n");
            break;
        }
        if (!finish && current > completed && now >= due) {
            completed = current;
            snprintf(ack, sizeof(ack), "ACK %s %d", token, completed);
            retry = 0;
        }
        if (now >= retry) {
            const char *message = finish ? ack : !registered ? hello :
                                  completed == current && completed ? ack : NULL;
            if (message && send_packet(fd, NULL, message)) { perror("send"); break; }
            retry = now + RETRY_MS;
        }
        struct pollfd p = { .fd = fd, .events = POLLIN };
        int status = poll(&p, 1, 20);
        if (status < 0) { if (errno == EINTR) continue; perror("poll"); break; }
        if (p.revents & POLLNVAL) break;
        if (!(p.revents & (POLLIN | POLLERR))) continue;
        char line[LINE_SIZE], *fields[7];
        int received = receive_packet(fd, NULL, line);
        if (received < 0) { perror("recvfrom"); break; }
        if (received != 1) continue;
        int count = split_fields(line, fields, 7);
        if (count < 2 || strcmp(fields[1], token)) continue;
        if (count == 3 && !strcmp(fields[0], "REJECT")) {
            dprintf(2, "Регистрация отклонена: %s\n", fields[2]);
            break;
        }
        if (count == 3 && !strcmp(fields[0], "STOP") &&
            (!strcmp(fields[2], "DONE") || !strcmp(fields[2], "INTERRUPTED") ||
             !strcmp(fields[2], "ERROR"))) {
            if (!finish) {
                result = !strcmp(fields[2], "ERROR") ? 1 : 0;
                if (dprintf(1, "STOP %s\n", fields[2]) < 0) { result = 1; break; }
                finish = now_ms() + FINISH_MS + RETRY_MS;
                registered = 1;
                snprintf(ack, sizeof(ack), "BYE %s", token);
            }
            retry = 0;
            continue;
        }
        if (finish) continue;
        if (count == 2 && !strcmp(fields[0], "OK")) {
            if (!registered && dprintf(1, "Зарегистрирован: %c%d\n", role, id) < 0) break;
            registered = 1;
            continue;
        }
        int sequence, delay, action, argument;
        if (count != 6 || strcmp(fields[0], "DO") ||
            parse_number(fields[2], 1, INT_MAX, &sequence) ||
            parse_number(fields[3], 0, INT_MAX, &delay) ||
            parse_number(fields[4], APPEAR, LEAVE, &action) ||
            parse_number(fields[5], 0, INT_MAX, &argument)) continue;
        if ((role == 'L' && (action < MOVE || action > CLOSE || argument < 1)) ||
            (role == 'P' && action != APPEAR && action != BOARD && action != LEAVE)) continue;
        registered = 1;
        if (sequence <= completed) {
            char old_ack[80];
            snprintf(old_ack, sizeof(old_ack), "ACK %s %d", token, sequence);
            if (send_packet(fd, NULL, old_ack)) { perror("send"); break; }
        } else if (sequence != current && current == completed &&
                   sequence - 1 == completed) {
            current = sequence;
            due = now_ms() + delay;
            const char *names[] = { "", "появление пассажира", "движение лифта",
                "открытие дверей", "закрытие дверей", "посадка", "высадка" };
            if (dprintf(1, "Команда %d: %s, аргумент %d, задержка %d ms\n",
                        sequence, names[action], argument, delay) < 0) break;
        }
    }
    result = stop_signal ? 128 + stop_signal : 1;
cleanup:
    if (close(fd) && result == 0) result = 1;
    return result;
}
