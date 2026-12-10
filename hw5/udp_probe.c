#include "net.h"
#include "railway.h"

#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int local_socket(void) {
    struct sockaddr_in address;
    if (make_address(&address, "127.0.0.1", "1") < 0) return -1;
    address.sin_port = 0;
    int fd = bind_udp(&address);
    if (fd < 0) return -1;
    socklen_t size = sizeof(address);
    if (getsockname(fd, (struct sockaddr *)&address, &size) < 0) {
        close(fd);
        return -1;
    }
    printf("%u\n", (unsigned)ntohs(address.sin_port));
    fflush(stdout);
    return fd;
}

static int hold_permit(int fd) {
    send_line(fd, NULL, "TRA");
    send_line(fd, NULL, "IN 1");
    send_line(fd, NULL, "TRAIN 1\n");
    long long deadline = milliseconds() + 3000;
    struct pollfd input = {.fd = fd, .events = POLLIN};
    while (milliseconds() < deadline) {
        char line[LINE_SIZE];
        if (poll(&input, 1, 50) > 0 &&
            receive_line(fd, NULL, line) == 1 && strncmp(line, "GO ", 3) == 0) {
            puts(line);
            return 0;
        }
    }
    return 1;
}

static int should_drop(const char *line, int from_client) {
    static const char *prefixes[] = {"TRAIN ", "REGISTERED ", "GO ", "ENTER ", "STOP", "STOP_ACK"};
    static const int source[] = {1, 0, 0, 1, 0, 1};
    static int dropped[sizeof(prefixes) / sizeof(*prefixes)];
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        if (source[i] == from_client && !dropped[i] &&
            strncmp(line, prefixes[i], strlen(prefixes[i])) == 0) {
            dropped[i] = 1;
            printf("Dropped %s\n", prefixes[i]);
            fflush(stdout);
            return 1;
        }
    }
    return 0;
}

static int relay(int upstream) {
    int downstream = local_socket();
    if (downstream < 0) return 1;
    struct pollfd sockets[] = {{.fd = downstream, .events = POLLIN},
                               {.fd = upstream, .events = POLLIN}};
    struct sockaddr_in client = {0};
    while (!stop_requested) {
        if (poll(sockets, 2, 50) <= 0) continue;
        for (int i = 0; i < 2; i++) {
            if (!(sockets[i].revents & POLLIN)) continue;
            char line[LINE_SIZE];
            if (receive_line(sockets[i].fd, i == 0 ? &client : NULL, line) != 1) continue;
            if (should_drop(line, i == 0)) continue;
            size_t length = strlen(line);
            line[length] = '\n';
            line[length + 1] = '\0';
            if (i == 0) {
                send_line(upstream, NULL, line);
                if (strncmp(line, "ENTER ", 6) == 0) send_line(upstream, NULL, line);
            } else if (client.sin_port) {
                send_line(downstream, &client, line);
            }
        }
    }
    close(downstream);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "port") == 0) {
        int fd = local_socket();
        if (fd < 0) return 1;
        close(fd);
        return 0;
    }
    if (argc != 3 || (strcmp(argv[1], "hold") != 0 && strcmp(argv[1], "relay") != 0)) return 1;

    setup_signals();
    struct sockaddr_in address;
    if (make_address(&address, "127.0.0.1", argv[2]) < 0) return 1;
    int fd = connect_udp(&address);
    if (fd < 0) return 1;
    int result = strcmp(argv[1], "hold") == 0 ? hold_permit(fd) : relay(fd);
    close(fd);
    return result;
}
