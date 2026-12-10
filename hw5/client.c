#include "net.h"
#include "railway.h"

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef TRAIN_CLIENT
#define ARG_COUNT 4
#define ARGUMENTS "IP PORT ID"
#else
#define ARG_COUNT 3
#define ARGUMENTS "IP PORT"
#endif

int main(int argc, char **argv) {
    struct sockaddr_in address;
    if (argc != ARG_COUNT || make_address(&address, argv[1], argv[2]) < 0) {
        dprintf(STDERR_FILENO, "Использование: %s " ARGUMENTS "\n", argv[0]);
        return RUN_ERROR;
    }

    char command[LINE_SIZE] = "WATCH\n";
#ifdef TRAIN_CLIENT
    int id;
    if (read_number(argv[3], &id) == FAIL || id < 1 || id > MAX_TRAINS) {
        dprintf(STDERR_FILENO, "Некорректный номер поезда\n");
        return RUN_ERROR;
    }
    snprintf(command, sizeof(command), "TRAIN %d\n", id);
#endif

    setup_signals();
    int fd = connect_udp(&address);
    if (fd < 0) {
        perror("connect");
        return stop_requested ? RUN_INTERRUPTED : RUN_ERROR;
    }

    struct pollfd socket = {.fd = fd, .events = POLLIN};
    int registered = 0;
    long long deadline = milliseconds() + SERVER_TIMEOUT_MS;
    long long next_send = 0;
    long long stop_deadline = 0;
    int result = RUN_ERROR;
    while (!stop_requested) {
        long long now = milliseconds();
        if (stop_deadline ? now >= stop_deadline : now >= deadline) break;
        if (!stop_deadline && now >= next_send) {
            send_line(fd, NULL, registered ? "PING\n" : command);
            next_send = now + (registered ? HEARTBEAT_MS : RETRY_MS);
        }
        int ready = poll(&socket, 1, 20);
        if (ready < 0 && errno != EINTR) break;
        if (ready <= 0 || !(socket.revents & (POLLIN | POLLERR))) continue;

        char line[LINE_SIZE];
        if (receive_line(fd, NULL, line) != 1) continue;
        if (strcmp(line, "STOP") == 0 || strncmp(line, "STOP SUMMARY ", 13) == 0) {
            send_line(fd, NULL, "STOP_ACK\n");
            if (!stop_deadline) {
                if (line[4] == ' ') dprintf(STDOUT_FILENO, "%s\n", line + 5);
                dprintf(STDOUT_FILENO, "Сервер завершил работу\n");
                result = RUN_OK;
                stop_deadline = milliseconds() + STOP_TIMEOUT_MS;
            }
            continue;
        }
        if (stop_deadline || strcmp(line, "BUSY") == 0) continue;
        if (strncmp(line, "ERROR ", 6) == 0) {
            dprintf(STDERR_FILENO, "%s\n", line);
            break;
        }
        deadline = milliseconds() + SERVER_TIMEOUT_MS;
        if (strcmp(line, "PONG") == 0) continue;
#ifdef TRAIN_CLIENT
        if (strncmp(line, "REGISTERED ", 11) == 0) registered = 1;
        if (strncmp(line, "GO ", 3) == 0) {
            char reply[LINE_SIZE];
            snprintf(reply, sizeof(reply), "ENTER %.500s\n", line + 3);
            send_line(fd, NULL, reply);
            continue;
        }
#else
        if (strcmp(line, "WATCHING") == 0) {
            registered = 1;
            continue;
        }
#endif
        if (dprintf(STDOUT_FILENO, "%s\n", line) < 0) break;
    }

    if (!stop_deadline) send_line(fd, NULL, "BYE\n");
    close(fd);
    if (stop_requested) return RUN_INTERRUPTED;
    if (result != RUN_OK && milliseconds() >= deadline) {
        dprintf(STDERR_FILENO, "Сервер не отвечает\n");
    }
    return result;
}
