#include "net.h"
#include "railway.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

volatile sig_atomic_t stop_requested = 0;

static void stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

void setup_signals(void) {
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
}

int make_address(struct sockaddr_in *address, const char *ip, const char *port) {
    int number;
    if (read_number(port, &number) == FAIL || number < 1 || number > 65535) {
        return -1;
    }
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_port = htons((unsigned short)number);
    return inet_pton(AF_INET, ip, &address->sin_addr) == 1 ? 0 : -1;
}

static int nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int open_udp(const struct sockaddr_in *address, int server) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;

    const struct sockaddr *peer = (const struct sockaddr *)address;
    int result = server ? bind(fd, peer, sizeof(*address)) :
                          connect(fd, peer, sizeof(*address));
    if (result == 0 && nonblocking(fd) == 0) return fd;

    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int bind_udp(const struct sockaddr_in *address) {
    return open_udp(address, 1);
}

int connect_udp(const struct sockaddr_in *address) {
    return open_udp(address, 0);
}

int write_all(int fd, const char *data, size_t length) {
    while (length > 0) {
        ssize_t count = write(fd, data, length);
        if (count < 0 && errno == EINTR && !stop_requested) continue;
        if (count <= 0) return -1;
        data += count;
        length -= (size_t)count;
    }
    return 0;
}

int send_line(int fd, const struct sockaddr_in *address, const char *line) {
    size_t length = strlen(line);
    ssize_t count = sendto(fd, line, length, 0, (const struct sockaddr *)address,
                           address ? sizeof(*address) : 0);
    return count == (ssize_t)length ? 0 : -1;
}

int receive_line(int fd, struct sockaddr_in *address, char line[LINE_SIZE]) {
    socklen_t address_size = sizeof(*address);
    ssize_t count = recvfrom(fd, line, LINE_SIZE, 0, (struct sockaddr *)address,
                             address ? &address_size : NULL);
    if (count < 0) {
        return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
    }
    if (count < 2 || count >= LINE_SIZE || line[count - 1] != '\n' ||
        memchr(line, '\0', (size_t)count) || memchr(line, '\n', (size_t)count - 1)) {
        return 0;
    }
    line[count - 1] = '\0';
    return 1;
}

long long milliseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
