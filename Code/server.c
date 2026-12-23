#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 16
#define MAX_GAMES 8
#define MAX_PLAYERS 4
#define LINE_SIZE 256

typedef struct {
    int fd;
    int game;
    int id;
    char line[LINE_SIZE];
    size_t used;
    int dropping;
} Client;

typedef struct {
    int used;
    int started;
    char name[32];
    int required;
    int count;
    int players[MAX_PLAYERS];
    char secret[5];
} Game;

static Client clients[MAX_CLIENTS];
static Game games[MAX_GAMES];
static int next_id = 1;
static volatile sig_atomic_t stopped = 0;

static void stop_server(int sig) {
    (void)sig;
    stopped = 1;
}

static void tell(int slot, const char *format, ...) {
    if (slot < 0 || slot >= MAX_CLIENTS || clients[slot].fd < 0) return;
    char text[512];
    va_list args;
    va_start(args, format);
    int size = vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    if (size < 0) return;
    size_t n = (size_t)size < sizeof(text) ? (size_t)size : sizeof(text) - 1;
    size_t pos = 0;
    while (pos < n) {
        ssize_t sent = send(clients[slot].fd, text + pos, n - pos, MSG_NOSIGNAL);
        if (sent > 0) pos += (size_t)sent;
        else if (sent == -1 && errno == EINTR) continue;
        else break;
    }
}

static void tell_game(int game, const char *message) {
    for (int i = 0; i < games[game].count; i++)
        tell(games[game].players[i], "%s", message);
}

static void reset_game(int game) {
    for (int i = 0; i < games[game].count; i++)
        clients[games[game].players[i]].game = -1;
    memset(&games[game], 0, sizeof(games[game]));
}

static void cancel_game(int game) {
    tell_game(game, "GAME CANCELED: a player left. Return to lobby.\n");
    reset_game(game);
}

static void disconnect_client(int slot) {
    if (clients[slot].game >= 0)
        cancel_game(clients[slot].game);
    close(clients[slot].fd);
    clients[slot].fd = -1;
    clients[slot].game = -1;
    clients[slot].used = 0;
    clients[slot].dropping = 0;
}

static void make_secret(char result[5]) {
    char digits[] = "0123456789";
    for (int i = 9; i > 0; i--) {
        int j = rand() % (i + 1);
        char tmp = digits[i];
        digits[i] = digits[j];
        digits[j] = tmp;
    }
    if (digits[0] == '0') {
        char tmp = digits[0];
        digits[0] = digits[4];
        digits[4] = tmp;
    }
    memcpy(result, digits, 4);
    result[4] = '\0';
}

static int valid_guess(const char *s) {
    if (strlen(s) != 4 || s[0] == '0') return 0;
    for (int i = 0; i < 4; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        for (int j = 0; j < i; j++)
            if (s[i] == s[j]) return 0;
    }
    return 1;
}

static void start_game(int game) {
    games[game].started = 1;
    make_secret(games[game].secret);
    tell_game(game, "GAME STARTED: guess four distinct digits (first digit nonzero).\n");
}

static void join_game(int slot, int game) {
    Game *g = &games[game];
    g->players[g->count++] = slot;
    clients[slot].game = game;
    char message[128];
    snprintf(message, sizeof(message), "Player %d joined %s (%d/%d).\n",
             clients[slot].id, g->name, g->count, g->required);
    tell_game(game, message);
    if (g->count == g->required) start_game(game);
}

static void handle_command(int slot, const char *input) {
    char name[32], extra;
    int needed;
    if (strcmp(input, "HELP") == 0) {
        tell(slot, "CREATE name players(2..4) | JOIN name | FIND | GUESS 1234 | LEAVE | QUIT\n");
        return;
    }
    if (strcmp(input, "QUIT") == 0) {
        tell(slot, "Bye.\n");
        disconnect_client(slot);
        return;
    }
    if (strcmp(input, "LEAVE") == 0) {
        if (clients[slot].game < 0) tell(slot, "You are not in a game.\n");
        else cancel_game(clients[slot].game);
        return;
    }
    if (strncmp(input, "CREATE ", 7) == 0) {
        if (clients[slot].game >= 0) {
            tell(slot, "Leave your current game first.\n");
            return;
        }
        if (sscanf(input, "CREATE %31s %d %c", name, &needed, &extra) != 2 ||
            needed < 2 || needed > MAX_PLAYERS || strlen(name) > 31) {
            tell(slot, "Usage: CREATE name 2..4\n");
            return;
        }
        for (int i = 0; name[i]; i++) {
            char c = name[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-')) {
                tell(slot, "Game name: letters, digits, _ or - only.\n");
                return;
            }
        }
        int free_game = -1;
        for (int i = 0; i < MAX_GAMES; i++) {
            if (games[i].used && strcmp(games[i].name, name) == 0) {
                tell(slot, "Game name already exists.\n");
                return;
            }
            if (!games[i].used && free_game == -1) free_game = i;
        }
        if (free_game == -1) {
            tell(slot, "Server game limit reached.\n");
            return;
        }
        Game *g = &games[free_game];
        memset(g, 0, sizeof(*g));
        g->used = 1;
        g->required = needed;
        strcpy(g->name, name);
        join_game(slot, free_game);
        return;
    }
    if (strncmp(input, "JOIN ", 5) == 0 || strcmp(input, "FIND") == 0) {
        if (clients[slot].game >= 0) {
            tell(slot, "Leave your current game first.\n");
            return;
        }
        int find = strcmp(input, "FIND") == 0;
        if (!find && sscanf(input, "JOIN %31s %c", name, &extra) != 1) {
            tell(slot, "Usage: JOIN name\n");
            return;
        }
        for (int i = 0; i < MAX_GAMES; i++) {
            if (games[i].used && !games[i].started &&
                games[i].count < games[i].required &&
                (find || strcmp(games[i].name, name) == 0)) {
                join_game(slot, i);
                return;
            }
        }
        tell(slot, "No available game.\n");
        return;
    }
    if (strncmp(input, "GUESS ", 6) == 0) {
        if (clients[slot].game < 0) {
            tell(slot, "Join a game first.\n");
            return;
        }
        Game *g = &games[clients[slot].game];
        if (!g->started) {
            tell(slot, "Waiting for other players.\n");
            return;
        }
        if (sscanf(input, "GUESS %31s %c", name, &extra) != 1 || !valid_guess(name)) {
            tell(slot, "Usage: GUESS 1234 (four distinct digits, first nonzero)\n");
            return;
        }
        int bulls = 0, cows = 0;
        for (int i = 0; i < 4; i++) {
            if (name[i] == g->secret[i]) bulls++;
            else for (int j = 0; j < 4; j++)
                if (name[i] == g->secret[j]) cows++;
        }
        int game = clients[slot].game;
        char response[128];
        snprintf(response, sizeof(response), "Player %d: %s -> bulls %d, cows %d\n",
                 clients[slot].id, name, bulls, cows);
        tell_game(game, response);
        if (bulls == 4) {
            snprintf(response, sizeof(response), "WINNER: player %d! Secret: %s. Back to lobby.\n",
                     clients[slot].id, g->secret);
            tell_game(game, response);
            reset_game(game);
        }
        return;
    }
    tell(slot, "Unknown command. Type HELP.\n");
}

static void read_client(int slot) {
    char buffer[512];
    ssize_t n = recv(clients[slot].fd, buffer, sizeof(buffer), 0);
    if (n <= 0) {
        if (n == 0 || errno != EINTR) disconnect_client(slot);
        return;
    }
    for (ssize_t i = 0; i < n && clients[slot].fd >= 0; i++) {
        char ch = buffer[i];
        if (ch == '\n') {
            if (!clients[slot].dropping) {
                clients[slot].line[clients[slot].used] = '\0';
                size_t len = clients[slot].used;
                if (len && clients[slot].line[len - 1] == '\r')
                    clients[slot].line[len - 1] = '\0';
                handle_command(slot, clients[slot].line);
            }
            clients[slot].used = 0;
            clients[slot].dropping = 0;
        } else if (!clients[slot].dropping) {
            if (clients[slot].used + 1 >= sizeof(clients[slot].line)) {
                tell(slot, "Command too long.\n");
                clients[slot].dropping = 1;
                clients[slot].used = 0;
            } else {
                clients[slot].line[clients[slot].used++] = ch;
            }
        }
    }
}

static int parse_port(const char *text) {
    char *end;
    long value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < 1024 || value > 65535) return -1;
    return (int)value;
}

int main(int argc, char **argv) {
    int port = argc == 1 ? 5555 : argc == 2 ? parse_port(argv[1]) : -1;
    if (port < 0) {
        fprintf(stderr, "Usage: %s [port 1024..65535]\n", argv[0]);
        return 1;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;
        clients[i].game = -1;
    }
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    signal(SIGINT, stop_server);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == -1) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == -1 ||
        listen(listener, MAX_CLIENTS) == -1) {
        perror("bind/listen");
        close(listener);
        return 1;
    }
    printf("Server listening on TCP port %d. Ctrl+C to stop.\n", port);
    fflush(stdout);
    while (!stopped) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listener, &readfds);
        int highest = listener;
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i].fd >= 0) {
                FD_SET(clients[i].fd, &readfds);
                if (clients[i].fd > highest) highest = clients[i].fd;
            }
        }
        int ready = select(highest + 1, &readfds, NULL, NULL, NULL);
        if (ready == -1) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        if (FD_ISSET(listener, &readfds)) {
            int fd = accept(listener, NULL, NULL);
            if (fd >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++)
                    if (clients[i].fd < 0) { slot = i; break; }
                if (slot < 0 || fd >= FD_SETSIZE) {
                    const char *msg = "Server is full.\n";
                    send(fd, msg, strlen(msg), MSG_NOSIGNAL);
                    close(fd);
                } else {
                    clients[slot].fd = fd;
                    clients[slot].game = -1;
                    clients[slot].id = next_id++;
                    clients[slot].used = 0;
                    clients[slot].dropping = 0;
                    tell(slot, "Welcome, player %d! Type HELP.\n", clients[slot].id);
                }
            }
        }
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].fd >= 0 && FD_ISSET(clients[i].fd, &readfds))
                read_client(i);
    }
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0) close(clients[i].fd);
    close(listener);
    return 0;
}
