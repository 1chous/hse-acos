#ifndef COMMON_H
#define COMMON_H
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <signal.h>

#define MAX_LIFTS 32
#define MAX_PASSENGERS 512
#define MAX_ACTORS (MAX_LIFTS + MAX_PASSENGERS)
#define MAX_PEERS 1024
#define BUFFER_SIZE 65536
#define LINE_SIZE 512

typedef struct {
    int floors, lifts, capacity, passengers, seed, strategy;
    int arrival_min, arrival_max, travel_ms, door_ms, board_ms, leave_ms;
    int initial[MAX_LIFTS], from[MAX_PASSENGERS], to[MAX_PASSENGERS];
    long long arrival[MAX_PASSENGERS];
} Config;

typedef struct {
    int fd, role, actor, failed;
    long long accepted;
    size_t used, sent, length;
    char input[LINE_SIZE], output[BUFFER_SIZE];
} Connection;

enum { FUTURE, WAITING, RESERVED, RIDING, DELIVERED };
enum { IDLE, PICKUP, PICKUP_OPEN, BOARDING, PICKUP_CLOSE,
       DROPOFF, DROPOFF_OPEN, LEAVING, DROPOFF_CLOSE };
enum { APPEAR = 1, MOVE, OPEN, CLOSE, BOARD, LEAVE };

typedef struct {
    int state, lift;
    long long appeared, boarded;
} Passenger;
typedef struct {
    int floor, doors, phase, pickup, direction, load;
} Lift;
typedef struct {
    int online, action, argument, delay;
    unsigned long sequence;
} Actor;
typedef struct {
    Config cfg;
    Passenger passenger[MAX_PASSENGERS];
    Lift lift[MAX_LIFTS];
    Actor actor[MAX_ACTORS];
    int started, delivered, boarded, failed;
    long long start, waiting_total;
} Model;

extern volatile sig_atomic_t stop_signal;
void setup_signals(void);
long long now_ms(void);
int parse_number(const char *s, int low, int high, int *value);
int read_config(const char *path, Config *cfg);
int listen_tcp(const char *ip, const char *port);
int connect_tcp(const char *ip, const char *port);
int nonblocking(int fd);
void connection_init(Connection *c, int fd);
int queue_line(Connection *c, const char *line);
int receive_data(Connection *c);
int next_line(Connection *c, char *line);
int flush_output(Connection *c);
int run_client(const char *ip, const char *port, const char *hello, int observer);

/* Только сервер изменяет подтверждённую модель; клиенты выполняют команды. */
void model_init(Model *m, const Config *cfg);
void model_step(Model *m);
int model_ack(Model *m, int actor, unsigned long sequence);
int model_done(const Model *m);
void model_command(const Actor *a, char *line, size_t size);
const char *passenger_state(int state);
void event(const char *format, ...);
void send_actor(int actor);
#endif
