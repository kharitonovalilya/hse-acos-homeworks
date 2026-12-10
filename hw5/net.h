#ifndef NET_H
#define NET_H

#include <netinet/in.h>
#include <stddef.h>

#define LINE_SIZE 512
#define HEARTBEAT_MS 250
#define LEASE_MS 2000
#define SERVER_TIMEOUT_MS 3500
#define RETRY_MS 100
#define STOP_TIMEOUT_MS 1000

int make_address(struct sockaddr_in *address, const char *ip, const char *port);
int bind_udp(const struct sockaddr_in *address);
int connect_udp(const struct sockaddr_in *address);
int write_all(int fd, const char *data, size_t length);
int send_line(int fd, const struct sockaddr_in *address, const char *line);
int receive_line(int fd, struct sockaddr_in *address, char line[LINE_SIZE]);
long long milliseconds(void);
void setup_signals(void);

#endif
