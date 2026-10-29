/*
 * cowchat.c
 */

#include <stdio.h>
#include <errno.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <assert.h>

#define MAX_LINE_SIZE 4096
#define MAX_CLIENTS 4

#define for_each_client(clients, i) \
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i] != -1)

volatile sig_atomic_t exit_signaled = 0;

void handle_sigint(int signo) {
    exit_signaled = 1;
}

static void die(const char *message)
{
    perror(message);
    exit(1);
}

/*
 * Create a listening socket bound to the given port.
 */
static int create_server_socket(unsigned short port)
{
    int serv_sock;
    struct sockaddr_in serv_addr;

    if ((serv_sock = socket(PF_INET, SOCK_STREAM, IPPROTO_TCP)) < 0)
        die("socket() failed");

    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    serv_addr.sin_port = htons(port);

    if (bind(serv_sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0)
        die("bind() failed");

    if (listen(serv_sock, 4) < 0)
        die("listen() failed");

    return serv_sock;
}

/*
 * A wrapper around accept(). Accepts a connection using serv_sock and returns
 * the client socket. Returns -1 on error.
 */
int do_accept(int serv_sock) {
    struct sockaddr_in clnt_addr;
    unsigned int clnt_len = sizeof(struct sockaddr_in);
    return accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_len);
}

void broadcast_message(int *clients, char *msg, size_t msg_size,
                       int idx_to_skip, int echo_to_stdout) {
    for_each_client(clients, j) {
        // Skip over idx_to_skip
        if (j == idx_to_skip) {
            continue;
        }

        if (send(clients[j], msg, msg_size, 0) != msg_size) {
            // Connection to clients[j] broke, close the socket and
            // mark the slot available
            perror("send");
            fprintf(stderr, "closing sock=%d\n", clients[j]);
            close(clients[j]);
            clients[j] = -1;
        }
    }

    if (echo_to_stdout) {
        write(STDOUT_FILENO, msg, msg_size);
    }
}

// Return the array index of the first empty slot
int find_free_slot(int *clients) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == -1) {
            return i;
        }
    }
    return -1;
}

int main(int argc, char *argv[])
{
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        die("signal() failed");
    }

    struct sigaction sa;
    sa.sa_handler = &handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        die("sigaction");
    }

    if (argc != 2) {
        fprintf(stderr, "usage: %s <server_port>\n", argv[0]);
        exit(1);
    }

    unsigned short serv_port = atoi(argv[1]);

    int serv_sock = create_server_socket(serv_port);

    char line[MAX_LINE_SIZE];
    int clients[MAX_CLIENTS];
    // Initialize client socket array. Empty slots are indicated by -1
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i] = -1;
    }

    for (;;) {
        fd_set read_set;
        FD_ZERO(&read_set);

        // Add STDIN to the read set
        FD_SET(STDIN_FILENO, &read_set);

        // Add connected clients to the read set.
        for_each_client(clients, i) {
            FD_SET(clients[i], &read_set);
        }

        // We add serv_sock to the read set to accept a new connection only if
        // there is a slot available.
        if (find_free_slot(clients) != -1) {
            FD_SET(serv_sock, &read_set);
        }

        if (select(FD_SETSIZE, &read_set, NULL, NULL, NULL) == -1) {
            if (exit_signaled) {
                assert(errno == EINTR);
                fprintf(stderr, "cowchat received SIGINT\n");
            } else {
                perror("select");
            }
            break;
        }

        // New client connection
        if (FD_ISSET(serv_sock, &read_set)) {
            int free_slot = find_free_slot(clients);
            assert(free_slot != -1);

            clients[free_slot] = do_accept(serv_sock);
            if (clients[free_slot] == -1) {
                // Accept failed, Disconnect all clients and shutdown
                perror("accept");
                break;
            }
            fprintf(stderr, "client connected (sock=%d)\n", clients[free_slot]);
        }

        // Forward STDIN to connected clients
        if (FD_ISSET(STDIN_FILENO, &read_set)) {
            if (fgets(line, sizeof(line), stdin) == NULL) {
                // Server admin typed Ctrl-D at the console. Disconnect all
                // clients and shutdown.
                fprintf(stderr, "EOF on stdin\n");
                assert(feof(stdin));
                break;
            }
            size_t n = strlen(line);
            broadcast_message(clients, line, n,
                              /*idx_to_skip=*/-1, /*echo_to_stdout=*/0);
        }

        // For each client that has sent a message, forward it to everyone else
        for_each_client(clients, i) {
            // Skip over clients that haven't sent anything
            if (!FD_ISSET(clients[i], &read_set)) {
                continue;
            }

            ssize_t r = recv(clients[i], line, sizeof(line), 0);
            if (r <= 0) {
                // Client disconnected or recv failed, close the socket and
                // mark the slot available
                if (r < 0) {
                    // recv failed
                    perror("recv");
                } else {
                    fprintf(stderr, "client disconnected\n");
                }
                fprintf(stderr, "closing sock=%d\n", clients[i]);
                close(clients[i]);
                clients[i] = -1;
                continue;
            }

            // Forward the message from client[i], but don't broadcast back to
            // client[i]
            broadcast_message(clients, line, r,
                              /*idx_to_skip=*/i, /*echo_to_stdout=*/1);
        }
    }  // for(;;)

    for_each_client(clients, i) close(clients[i]);
    close(serv_sock);
    return 0;
}
