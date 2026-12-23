#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

static int send_all(int fd, const char *text, size_t n) {
    size_t done = 0;
    while (done < n) {
        ssize_t sent = send(fd, text + done, n - done, MSG_NOSIGNAL);
        if (sent > 0) done += (size_t)sent;
        else if (sent == -1 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s IPv4 port\n", argv[0]);
        return 1;
    }
    char *end;
    long port = strtol(argv[2], &end, 10);
    if (*end || port < 1024 || port > 65535) {
        fprintf(stderr, "Invalid port.\n");
        return 1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return 1; }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, argv[1], &addr.sin_addr) != 1) {
        fprintf(stderr, "Invalid IPv4 address.\n");
        close(fd);
        return 1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1) {
        perror("connect");
        close(fd);
        return 1;
    }
    puts("Commands: CREATE name 2 | JOIN name | FIND | GUESS 1234 | LEAVE | QUIT");
    int input_open = 1;
    for (;;) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);
        if (input_open) FD_SET(STDIN_FILENO, &readfds);
        int maxfd = fd > STDIN_FILENO ? fd : STDIN_FILENO;
        int ready = select(maxfd + 1, &readfds, NULL, NULL, NULL);
        if (ready == -1) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (FD_ISSET(fd, &readfds)) {
            char text[1024];
            ssize_t n = recv(fd, text, sizeof(text), 0);
            if (n == 0) { puts("Disconnected from server."); break; }
            if (n < 0) { if (errno == EINTR) continue; perror("recv"); break; }
            fwrite(text, 1, (size_t)n, stdout);
            fflush(stdout);
        }
        if (input_open && FD_ISSET(STDIN_FILENO, &readfds)) {
            char command[256];
            if (!fgets(command, sizeof(command), stdin)) {
                shutdown(fd, SHUT_WR);
                input_open = 0;
            } else if (send_all(fd, command, strlen(command)) < 0) {
                perror("send");
                break;
            }
        }
    }
    close(fd);
    return 0;
}
