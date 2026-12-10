#include "net.h"
#include "railway.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_PEERS (MAX_TRAINS + 32)
#define ACK_TIMEOUT_MS 2000

typedef enum { FREE, OBSERVER, TRAIN } Role;

typedef struct {
    struct sockaddr_in address;
    long long last_seen;
    int train, stop_ack;
    Role role;
} Peer;

typedef struct {
    Config config;
    Train trains[MAX_TRAINS];
    int clients[MAX_TRAINS];
    Peer peers[MAX_PEERS];
    struct timespec start;
    int total, occupied, finished, pending;
    int group_size, groups, last_entry, admitted, warnings, maximum_wait;
    long total_wait;
    long long permit_deadline, permit_number, next_send;
    Direction direction;
    int progressed[MAX_TRAINS];
    int socket_fd, log_fd, log_error;
    RunResult result;
} Railway;

static Railway railway;

static int current_minute(void) {
    long long start = (long long)railway.start.tv_sec * 1000 +
                      railway.start.tv_nsec / 1000000;
    int step = railway.config.delay_ms ? railway.config.delay_ms : 1;
    long long minute = (milliseconds() - start) / step;
    return minute > 1000000000 ? 1000000000 : (int)minute;
}

static int find_peer(const struct sockaddr_in *address) {
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *peer = &railway.peers[i];
        if (peer->role != FREE && address->sin_port == peer->address.sin_port &&
            address->sin_addr.s_addr == peer->address.sin_addr.s_addr) return i;
    }
    return -1;
}

static void disconnect(int slot) {
    Peer *peer = &railway.peers[slot];
    if (peer->role == TRAIN) railway.clients[peer->train] = -1;
    peer->role = FREE;
}

static void send_peer(int slot, const char *line) {
    send_line(railway.socket_fd, &railway.peers[slot].address, line);
}

static void send_permit(int slot) {
    char line[LINE_SIZE];
    snprintf(line, sizeof(line), "GO %lld\n", railway.permit_number);
    send_peer(slot, line);
    railway.next_send = milliseconds() + RETRY_MS;
}

static void record(const char *line) {
    if (railway.log_fd >= 0 && write_all(railway.log_fd, line, strlen(line)) < 0) {
        railway.log_error = 1;
    }
}

static void event(int minute, const char *name, int index, Direction direction,
                  const char *message) {
    char line[LINE_SIZE];
    snprintf(line, sizeof(line), "time=%05d event=%-10s train=%03d dir=%-4s occupancy=%d | %s\n",
             minute, name, index + 1, direction_name(direction), railway.occupied, message);
    record(line);
    if (railway.config.local_only &&
        (strcmp(name, "DIRECTION") == 0 || strcmp(name, "PERMIT") == 0 ||
         strcmp(name, "REVOKE") == 0 || strcmp(name, "CLEAR") == 0)) {
        write_all(STDOUT_FILENO, line, strlen(line));
    }
    for (int i = 0; i < MAX_PEERS; i++) {
        if (railway.peers[i].role == OBSERVER ||
            (railway.peers[i].role == TRAIN && railway.peers[i].train == index)) {
            send_peer(i, line);
        }
    }
}

static void snapshot(int slot, int minute) {
    static const char *states[] = {"PLANNED", "WAITING", "ON_TRACK", "FINISHED", "PERMITTED"};
    char line[LINE_SIZE];
    snprintf(line, sizeof(line),
             "SNAPSHOT time=%05d dir=%s occupancy=%d capacity=%d group=%d finished=%d/%d\n",
             minute, direction_name(railway.direction), railway.occupied,
             railway.config.capacity, railway.group_size, railway.finished, railway.total);
    send_peer(slot, line);
    for (int i = 0; i < railway.total; i++) {
        Train *train = &railway.trains[i];
        snprintf(line, sizeof(line),
                 "STATE train=%03d dir=%s type=%s state=%s connected=%d\n",
                 train->id, direction_name(train->direction),
                 train->passenger ? "passenger" : "freight", states[train->state],
                 railway.clients[i] >= 0);
        send_peer(slot, line);
    }
}

static void register_peer(const struct sockaddr_in *address, int slot,
                          const char *line, int minute) {
    int id;
    int watch = strcmp(line, "WATCH") == 0;
    const char *error = NULL;
    if (watch && railway.config.local_only) {
        error = "ERROR Наблюдение отключено\n";
    } else if (!watch && (strncmp(line, "TRAIN ", 6) != 0 ||
               read_number(line + 6, &id) == FAIL || id < 1 || id > railway.total)) {
        error = "ERROR Некорректный номер поезда или команда\n";
    }
    if (error) {
        send_line(railway.socket_fd, address, error);
        return;
    }

    Role role = watch ? OBSERVER : TRAIN;
    int index = watch ? -1 : id - 1;
    if (slot >= 0 && (railway.peers[slot].role != role || railway.peers[slot].train != index)) {
        send_line(railway.socket_fd, address, "ERROR Роль уже зарегистрирована\n");
        return;
    }
    if (slot < 0 && !watch && railway.clients[index] >= 0) {
        send_line(railway.socket_fd, address, "BUSY\n");
        return;
    }
    int new_peer = slot < 0;
    if (new_peer) {
        for (int i = 0; i < MAX_PEERS; i++) {
            if (railway.peers[i].role == FREE) {
                slot = i;
                break;
            }
        }
        if (slot < 0) {
            send_line(railway.socket_fd, address, "ERROR Нет свободных мест\n");
            return;
        }
        railway.peers[slot] = (Peer){.address = *address, .train = index, .role = role};
    }
    railway.peers[slot].last_seen = milliseconds();
    if (watch) {
        send_peer(slot, "WATCHING\n");
        snapshot(slot, minute);
        return;
    }

    railway.clients[index] = slot;
    Train *train = &railway.trains[index];
    char reply[LINE_SIZE];
    snprintf(reply, sizeof(reply), "REGISTERED train=%03d dir=%s type=%s arrival=%d state=%d\n",
             id, direction_name(train->direction), train->passenger ? "passenger" : "freight",
             train->arrival, train->state);
    send_peer(slot, reply);
    if (new_peer) event(minute, "REGISTER", index, train->direction, "Клиент поезда подключился");
    if (train->state == PERMITTED) send_permit(slot);
}

static void enter(int index, int minute) {
    Train *train = &railway.trains[index];
    if (train->state != PERMITTED || railway.pending != index) return;
    if (railway.occupied >= railway.config.capacity ||
        train->direction != railway.direction ||
        (railway.last_entry >= 0 && minute - railway.last_entry < railway.config.gap)) {
        railway.result = RUN_INVARIANT_ERROR;
        return;
    }

    int waited = minute - train->arrival;
    train->state = ON_TRACK;
    train->entry_time = minute;
    railway.pending = -1;
    railway.occupied++;
    railway.group_size++;
    railway.last_entry = minute;
    railway.admitted++;
    railway.total_wait += waited;
    if (waited > railway.maximum_wait) railway.maximum_wait = waited;
    event(minute, "ENTER", index, train->direction, "Поезд въехал на участок");
    if (waited >= railway.config.max_wait) {
        railway.warnings++;
        event(minute, "WAIT_ALERT", index, train->direction, "Поезд достиг порога ожидания");
    }
}

static void drop_peer(int slot, int minute) {
    int index = railway.peers[slot].train;
    disconnect(slot);
    if (index >= 0) {
        event(minute, "DISCONNECT", index, railway.trains[index].direction,
              "Клиент поезда отключился");
    }
}

static void read_peer(void) {
    struct sockaddr_in address;
    char line[LINE_SIZE];
    int result = receive_line(railway.socket_fd, &address, line);
    if (result < 0) railway.result = RUN_ERROR;
    if (result != 1 || stop_requested) return;

    int minute = current_minute();
    if (railway.config.until > 0 && minute >= railway.config.until) return;
    int slot = find_peer(&address);
    if (strcmp(line, "WATCH") == 0 || strncmp(line, "TRAIN ", 6) == 0) {
        register_peer(&address, slot, line, minute);
    } else if (slot < 0) {
        if (strcmp(line, "PING") == 0) {
            send_line(railway.socket_fd, &address, "ERROR Регистрация истекла\n");
        }
    } else if (strcmp(line, "BYE") == 0) {
        drop_peer(slot, minute);
    } else if (strcmp(line, "PING") == 0) {
        railway.peers[slot].last_seen = milliseconds();
        send_peer(slot, "PONG\n");
    } else if (railway.peers[slot].role == TRAIN && railway.pending == railway.peers[slot].train) {
        char expected[LINE_SIZE];
        snprintf(expected, sizeof(expected), "ENTER %lld", railway.permit_number);
        if (strcmp(expected, line) == 0 && milliseconds() < railway.permit_deadline) {
            enter(railway.pending, minute);
        }
    }
}

static void expire_peers(int minute) {
    long long now = milliseconds();
    for (int i = 0; i < MAX_PEERS; i++) {
        if (railway.peers[i].role != FREE && now - railway.peers[i].last_seen >= LEASE_MS) {
            drop_peer(i, minute);
        }
    }
}

static void clear_track(int minute) {
    if (railway.occupied == 0 && railway.pending < 0 && railway.direction != EMPTY) {
        event(minute, "CLEAR", -1, railway.direction, "Участок освобождён");
        railway.direction = EMPTY;
        railway.group_size = 0;
    }
}

static void update_trains(int minute) {
    for (int i = 0; i < railway.total; i++) {
        Train *train = &railway.trains[i];
        if (train->state == PLANNED && railway.clients[i] >= 0 && minute >= train->arrival) {
            train->state = WAITING;
            event(minute, "ARRIVE", i, train->direction,
                  train->passenger ? "Пассажирский поезд прибыл на станцию" :
                                     "Грузовой поезд прибыл на станцию");
            event(minute, "QUEUE", i, train->direction, "Поезд ожидает разрешения диспетчера");
        }
        if (train->state != ON_TRACK) continue;
        if (!railway.progressed[i] && minute - train->entry_time >= railway.config.travel / 2) {
            railway.progressed[i] = 1;
            event(minute, "PROGRESS", i, train->direction, "Поезд проходит однопутный участок");
        }
        if (minute - train->entry_time >= railway.config.travel) {
            train->state = FINISHED;
            train->exit_time = minute;
            railway.occupied--;
            railway.finished++;
            event(minute, "EXIT", i, train->direction, "Поезд прибыл на другую станцию");
        }
    }
}

static void dispatch(int minute) {
    Config *config = &railway.config;
    if (railway.pending >= 0 && milliseconds() >= railway.permit_deadline) {
        int slot = railway.clients[railway.pending];
        if (slot >= 0) drop_peer(slot, minute);
    }
    if (railway.pending >= 0 && railway.clients[railway.pending] < 0) {
        int index = railway.pending;
        railway.trains[index].state = WAITING;
        railway.pending = -1;
        event(minute, "REVOKE", index, railway.trains[index].direction,
              "Разрешение отменено до повторного подключения");
    }

    clear_track(minute);
    if (railway.pending >= 0) {
        if (milliseconds() >= railway.next_send) send_permit(railway.clients[railway.pending]);
        return;
    }
    if (railway.occupied >= config->capacity ||
        (railway.last_entry >= 0 && minute - railway.last_entry < config->gap)) return;

    Train available[MAX_TRAINS];
    memcpy(available, railway.trains, (size_t)railway.total * sizeof(*available));
    for (int i = 0; i < railway.total; i++) {
        if (railway.clients[i] < 0) available[i].state = PLANNED;
    }

    if (railway.direction == EMPTY) {
        railway.direction = choose_direction(available, railway.total, minute, config);
        if (railway.direction == EMPTY) return;
        railway.groups++;
        event(minute, "DIRECTION", -1, railway.direction, "Диспетчер установил направление");
    }

    if (railway.group_size >= config->max_group) return;
    int index = choose_train(available, railway.total, railway.direction, minute, config);
    if (index < 0) return;
    railway.trains[index].state = PERMITTED;
    railway.pending = index;
    railway.permit_deadline = milliseconds() + ACK_TIMEOUT_MS;
    event(minute, "PERMIT", index, railway.direction, "Диспетчер разрешил въезд");
    railway.permit_number++;
    send_permit(railway.clients[index]);
}

static void exchange(void) {
    struct pollfd fd = {.fd = railway.socket_fd, .events = POLLIN};
    int step = railway.config.delay_ms ? railway.config.delay_ms : 1;
    if (poll(&fd, 1, step < 20 ? step : 20) < 0) {
        if (errno != EINTR) railway.result = RUN_ERROR;
        return;
    }
    if (fd.revents & POLLIN) read_peer();
    if (fd.revents & (POLLERR | POLLNVAL)) railway.result = RUN_ERROR;
}

static const char *reason(RunResult result) {
    switch (result) {
        case RUN_OK: return "completed";
        case RUN_TIME_LIMIT: return "time_limit";
        case RUN_INTERRUPTED: return "interrupted";
        case RUN_INVARIANT_ERROR: return "invariant_error";
        default: return "io_error";
    }
}

static void finish(int minute) {
    char summary[LINE_SIZE];
    snprintf(summary, sizeof(summary),
             "SUMMARY reason=%s finished=%d/%d admitted=%d groups=%d max_wait=%d avg_wait=%.2f warnings=%d time=%d\n",
             reason(railway.result), railway.finished, railway.total, railway.admitted,
             railway.groups, railway.maximum_wait,
             railway.admitted ? (double)railway.total_wait / railway.admitted : 0.0,
             railway.warnings, minute);
    record(summary);
    if (!railway.config.local_only) write_all(STDOUT_FILENO, summary, strlen(summary));

    char observer_stop[LINE_SIZE];
    snprintf(observer_stop, sizeof(observer_stop), "STOP %.500s", summary);
    long long deadline = milliseconds() + STOP_TIMEOUT_MS;
    long long next_send = 0;
    struct pollfd fd = {.fd = railway.socket_fd, .events = POLLIN};
    while (milliseconds() < deadline) {
        int waiting = 0;
        long long now = milliseconds();
        for (int i = 0; i < MAX_PEERS; i++) {
            Peer *peer = &railway.peers[i];
            if (peer->role == FREE || peer->stop_ack) continue;
            waiting++;
            if (now >= next_send) send_peer(i, peer->role == OBSERVER ? observer_stop : "STOP\n");
        }
        if (waiting == 0) break;
        if (now >= next_send) next_send = now + RETRY_MS;
        if (poll(&fd, 1, 20) <= 0 || !(fd.revents & POLLIN)) continue;

        struct sockaddr_in address;
        char line[LINE_SIZE];
        if (receive_line(fd.fd, &address, line) != 1) continue;
        int slot = find_peer(&address);
        if (slot >= 0 && (strcmp(line, "STOP_ACK") == 0 || strcmp(line, "BYE") == 0)) {
            railway.peers[slot].stop_ack = 1;
        }
    }
    dprintf(STDOUT_FILENO, "Завершение диспетчера: reason=%s\n", reason(railway.result));
}

int main(int argc, char **argv) {
    struct sockaddr_in address;
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        dprintf(STDOUT_FILENO, "Использование: %s IP PORT [параметры]\n", argv[0]);
        usage(argv[0]);
        return RUN_OK;
    }
    if (argc < 3 || make_address(&address, argv[1], argv[2]) < 0 ||
        read_config(argc - 2, argv + 2, &railway.config) == FAIL ||
        (!railway.config.local_only && railway.config.log_path[0] == '\0')) {
        dprintf(STDERR_FILENO, "Использование: %s IP PORT [параметры]. Справка: --help\n", argv[0]);
        return RUN_ERROR;
    }

    setup_signals();
    railway.socket_fd = bind_udp(&address);
    if (railway.socket_fd < 0) {
        perror("bind");
        return RUN_ERROR;
    }
    railway.log_fd = -1;
    if (!railway.config.local_only) {
        railway.log_fd = open(railway.config.log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (railway.log_fd < 0) {
            perror("log");
            close(railway.socket_fd);
            return RUN_ERROR;
        }
    }
    railway.total = railway.config.left + railway.config.right;
    railway.pending = railway.last_entry = -1;
    railway.direction = EMPTY;
    for (int i = 0; i < MAX_TRAINS; i++) railway.clients[i] = -1;
    make_trains(railway.trains, &railway.config);

    clock_gettime(CLOCK_MONOTONIC, &railway.start);
    dprintf(STDOUT_FILENO, "Сервер слушает %s:%s, поездов: %d\n", argv[1], argv[2], railway.total);
    while (railway.finished < railway.total && railway.result == RUN_OK) {
        int minute = current_minute();
        if (stop_requested) {
            railway.result = RUN_INTERRUPTED;
            break;
        }
        if (railway.config.until > 0 && minute >= railway.config.until) {
            railway.result = RUN_TIME_LIMIT;
            break;
        }
        expire_peers(minute);
        update_trains(minute);
        dispatch(minute);
        if (!valid_state(railway.trains, railway.total, railway.occupied, railway.direction,
                         railway.config.capacity, minute, railway.config.travel)) {
            railway.result = RUN_INVARIANT_ERROR;
            break;
        }
        if (railway.log_error) {
            railway.result = RUN_ERROR;
            break;
        }
        if (railway.finished < railway.total) exchange();
    }
    clear_track(current_minute());
    finish(current_minute());
    close(railway.socket_fd);
    if (railway.log_fd >= 0 && close(railway.log_fd) < 0) return RUN_ERROR;
    if (railway.log_error) return RUN_ERROR;
    return railway.result;
}
