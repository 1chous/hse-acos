#ifndef COMMON_H
#define COMMON_H
#define _POSIX_C_SOURCE 200809L
#include <stddef.h>
#include <signal.h>
#include <netinet/in.h>

#define MAX_LIFTS 32
#define MAX_PASSENGERS 512
#define MAX_ACTORS (MAX_LIFTS + MAX_PASSENGERS)
#define LINE_SIZE 512
#define TOKEN_SIZE 17
#define RETRY_MS 200
#define REGISTER_MS 5000
#define FINISH_MS 2000

typedef struct {
    int floors, lifts, capacity, passengers, seed, strategy;
    int arrival_min, arrival_max, travel_ms, door_ms, board_ms, leave_ms;
    int initial[MAX_LIFTS], from[MAX_PASSENGERS], to[MAX_PASSENGERS];
    long long arrival[MAX_PASSENGERS];
} Config;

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
int bind_udp(const char *ip, const char *port);
int connect_udp(const char *ip, const char *port);
int send_packet(int fd, const struct sockaddr_in *address, const char *line);
int receive_packet(int fd, struct sockaddr_in *address, char *line);
int split_fields(char *line, char **fields, int capacity);
int valid_token(const char *token);
int run_client(const char *ip, const char *port, char role, int id);

/* Только сервер изменяет подтверждённую модель; клиенты выполняют команды. */
void model_init(Model *m, const Config *cfg);
void model_step(Model *m);
int model_ack(Model *m, int actor, unsigned long sequence);
int model_done(const Model *m);
const char *passenger_state(int state);
void event(const char *format, ...);
void send_actor(int actor);
#endif
