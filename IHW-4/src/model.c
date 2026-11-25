#include "common.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *passenger_state(int state)
{
    const char *names[] = { "ещё не появился", "ожидает", "назначен",
                            "в лифте", "доставлен" };
    return state >= FUTURE && state <= DELIVERED ? names[state] : "ошибка";
}

void model_init(Model *m, const Config *cfg)
{
    memset(m, 0, sizeof(*m)); m->cfg = *cfg;
    for (int i = 0; i < cfg->lifts; ++i) m->lift[i].floor = cfg->initial[i];
    for (int i = 0; i < cfg->passengers; ++i) m->passenger[i].lift = -1;
}

void model_command(const Actor *a, char *line, size_t size)
{
    snprintf(line, size, "DO %lu %d %d %d", a->sequence, a->delay, a->action, a->argument);
}

static void issue(Model *m, int actor, int action, int argument, int delay)
{
    Actor *a = &m->actor[actor];
    if (a->action || !a->online) return;
    if (a->sequence == INT_MAX) { m->failed = 1; return; }
    ++a->sequence; a->action = action; a->argument = argument; a->delay = delay;
    if (action == MOVE)
        event("Лифт %d: начало движения %d -> %d", actor + 1, m->lift[actor].floor, argument);
    else if (action == OPEN || action == CLOSE)
        event("Лифт %d: %s дверей, этаж %d", actor + 1,
              action == OPEN ? "открытие" : "закрытие", m->lift[actor].floor);
    else if (action == BOARD || action == LEAVE)
        event("Пассажир %d: начало %s, лифт %d, этаж %d", actor - m->cfg.lifts + 1,
              action == BOARD ? "посадки" : "высадки", argument + 1, m->lift[argument].floor);
    send_actor(actor);
}

static int direction(const Model *m, int p)
{
    return m->cfg.to[p] > m->cfg.from[p] ? 1 : -1;
}

static void assign(Model *m)
{
    for (;;) {
        int oldest = -1, nearest = -1, distance = INT_MAX;
        for (int p = 0; p < m->cfg.passengers; ++p) {
            Passenger *v = &m->passenger[p];
            if (v->state == WAITING && m->actor[m->cfg.lifts + p].online &&
                (oldest < 0 || v->appeared < m->passenger[oldest].appeared)) oldest = p;
        }
        if (oldest < 0) return;
        for (int i = 0; i < m->cfg.lifts; ++i) {
            int d = abs(m->lift[i].floor - m->cfg.from[oldest]);
            if (m->lift[i].phase == IDLE && m->actor[i].online && d < distance) {
                nearest = i; distance = d;
            }
        }
        if (nearest < 0) return;
        Lift *l = &m->lift[nearest];
        l->pickup = m->cfg.from[oldest]; l->direction = direction(m, oldest);
        l->phase = PICKUP;
        int count = 0;
        /* Сначала резервируем старейшего; затем остальных пассажиров той же группы. */
        m->passenger[oldest].state = RESERVED;
        m->passenger[oldest].lift = nearest;
        event("Вызов пассажира %d назначен лифту %d", oldest + 1, nearest + 1);
        ++count;
        for (int p = 0; p < m->cfg.passengers && count < m->cfg.capacity; ++p) {
            if (m->passenger[p].state != WAITING || !m->actor[m->cfg.lifts + p].online ||
                m->cfg.from[p] != l->pickup || direction(m, p) != l->direction) continue;
            m->passenger[p].state = RESERVED; m->passenger[p].lift = nearest; ++count;
            event("Вызов пассажира %d назначен лифту %d", p + 1, nearest + 1);
        }
    }
}

void model_step(Model *m)
{
    if (!m->started) {
        for (int a = 0; a < m->cfg.lifts + m->cfg.passengers; ++a)
            if (!m->actor[a].online) return;
        m->started = 1; m->start = now_ms();
        event("Начало моделирования: этажей %d, лифтов %d, вместимость %d, пассажиров %d",
              m->cfg.floors, m->cfg.lifts, m->cfg.capacity, m->cfg.passengers);
        for (int p = 0; p < m->cfg.passengers; ++p)
            issue(m, m->cfg.lifts + p, APPEAR, p, (int)m->cfg.arrival[p]);
    }
    assign(m);
    for (int i = 0; i < m->cfg.lifts; ++i) {
        Lift *l = &m->lift[i];
        if (!m->actor[i].online || m->actor[i].action) continue;
        int target = -1, waiting = -1;
        for (int p = 0; p < m->cfg.passengers; ++p) {
            if (m->passenger[p].lift != i) continue;
            if (l->phase == BOARDING && m->passenger[p].state == RESERVED) { waiting = p; break; }
            if (m->passenger[p].state != RIDING) continue;
            if (l->phase == LEAVING && m->cfg.to[p] == l->floor) { waiting = p; break; }
            if (target < 0 || abs(m->cfg.to[p] - l->floor) < abs(target - l->floor)) target = m->cfg.to[p];
        }
        if (l->phase == PICKUP && l->floor == l->pickup) l->phase = PICKUP_OPEN;
        if (l->phase == BOARDING || l->phase == LEAVING) {
            if (waiting >= 0) {
                issue(m, m->cfg.lifts + waiting, l->phase == BOARDING ? BOARD : LEAVE,
                      i, l->phase == BOARDING ? m->cfg.board_ms : m->cfg.leave_ms);
                continue;
            }
            l->phase = l->phase == BOARDING ? PICKUP_CLOSE : DROPOFF_CLOSE;
        }
        if (l->phase == DROPOFF && target == l->floor) l->phase = DROPOFF_OPEN;
        if (l->phase == PICKUP || l->phase == DROPOFF) {
            int destination = l->phase == PICKUP ? l->pickup : target;
            if (destination < 0) { m->failed = 1; continue; }
            issue(m, i, MOVE, l->floor + (destination > l->floor ? 1 : -1), m->cfg.travel_ms);
        } else if (l->phase == PICKUP_OPEN || l->phase == DROPOFF_OPEN) {
            issue(m, i, OPEN, l->floor, m->cfg.door_ms);
        } else if (l->phase == PICKUP_CLOSE || l->phase == DROPOFF_CLOSE) {
            issue(m, i, CLOSE, l->floor, m->cfg.door_ms);
        }
    }
}

int model_ack(Model *m, int actor, unsigned long sequence)
{
    Actor *a = &m->actor[actor];
    /* Повтор старого подтверждения не выполняет действие второй раз. */
    if (sequence < a->sequence || (sequence == a->sequence && !a->action)) return 0;
    if (!a->action || sequence != a->sequence) return -1;
    int action = a->action, argument = a->argument;
    if (actor < m->cfg.lifts) {
        Lift *l = &m->lift[actor];
        if (action == MOVE) {
            if (l->doors || abs(l->floor - argument) != 1 || argument < 1 || argument > m->cfg.floors) return -1;
            l->floor = argument;
            event("Лифт %d прибыл на этаж %d", actor + 1, l->floor);
        } else if (action == OPEN) {
            if (l->doors || (l->phase != PICKUP_OPEN && l->phase != DROPOFF_OPEN)) return -1;
            l->doors = 1; l->phase = l->phase == PICKUP_OPEN ? BOARDING : LEAVING;
            event("Лифт %d: двери открыты, этаж %d", actor + 1, l->floor);
        } else if (action == CLOSE) {
            if (!l->doors || (l->phase != PICKUP_CLOSE && l->phase != DROPOFF_CLOSE)) return -1;
            l->doors = 0; l->phase = l->load ? DROPOFF : IDLE;
            event("Лифт %d: двери закрыты, этаж %d", actor + 1, l->floor);
        } else return -1;
    } else {
        int p = actor - m->cfg.lifts;
        Passenger *v = &m->passenger[p];
        if (action == APPEAR) {
            if (v->state != FUTURE) return -1;
            v->state = WAITING; v->appeared = now_ms();
            event("Пассажир %d появился; вызов зарегистрирован: этаж %d -> %d", p + 1, m->cfg.from[p], m->cfg.to[p]);
        } else {
            if (argument < 0 || argument >= m->cfg.lifts || v->lift != argument) return -1;
            Lift *l = &m->lift[argument];
            if (!l->doors) return -1;
            if (action == BOARD) {
                if (v->state != RESERVED || l->phase != BOARDING || l->floor != m->cfg.from[p] || l->load >= m->cfg.capacity) return -1;
                v->state = RIDING; v->boarded = now_ms(); ++l->load; ++m->boarded;
                m->waiting_total += v->boarded - v->appeared;
                event("Пассажир %d: посадка завершена, лифт %d, этаж %d, занято %d/%d", p + 1, argument + 1, l->floor, l->load, m->cfg.capacity);
            } else if (action == LEAVE) {
                if (v->state != RIDING || l->phase != LEAVING || l->floor != m->cfg.to[p] || l->load < 1) return -1;
                v->state = DELIVERED; --l->load; ++m->delivered;
                event("Пассажир %d: высадка завершена, доставлен на этаж %d, лифт %d, занято %d/%d", p + 1, l->floor, argument + 1, l->load, m->cfg.capacity);
            } else return -1;
        }
    }
    a->action = 0;
    return 0;
}

int model_done(const Model *m)
{
    if (!m->started || m->delivered != m->cfg.passengers) return 0;
    for (int i = 0; i < m->cfg.lifts; ++i)
        if (m->lift[i].phase != IDLE || m->lift[i].doors || m->actor[i].action) return 0;
    return 1;
}
