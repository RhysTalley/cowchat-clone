/*
 * netchat.c
 */

#include <stdio.h>      /* for printf() and fprintf() */
#include <sys/socket.h> /* for socket(), bind(), and connect() */
#include <arpa/inet.h>  /* for sockaddr_in and inet_ntoa() */
#include <stdlib.h>     /* for atoi() and exit() */
#include <string.h>     /* for memset() */
#include <unistd.h>     /* for close() */
#include <signal.h>     /* for signal() */
#include <assert.h>     /* for assert() */

#define MAX_LINE_SIZE 4096
#define MAX_CLIENTS 4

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
 * A wrapper around send(). Sends a null-terminated line through a socket.
 * Terminates the program on socket failure/disconnection.
 */
void send_line(int sock, const char *buf)
{
    int len = strlen(buf);
    if (send(sock, buf, len, 0) != len) {
        exit(1);
    }
}

/*
 * A wrapper around read(). Retrieves a line of input from fd and
 * null-terminates it.
 *
 * Note that this is also works for reading from sockets.
 * Terminates the program on fd/socket failure/disconnection.
 */
void read_line(int fd, char *buf)
{
    int len = read(fd, buf, MAX_LINE_SIZE - 1);
    if (len <= 0) {
        exit(1);
    }

    buf[len] = 0;
}

/*
 * A wrapper around accept().
 * Accepts a connection using serv_sock and returns the clnt_sock.
 */
int do_accept(int serv_sock) {
    struct sockaddr_in clnt_addr;
    unsigned int clnt_len = sizeof(struct sockaddr_in);
    int clnt_sock = accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_len);
    if (clnt_sock < 0) {
        die("accept() failed");
    }

    return clnt_sock;
}


int main(int argc, char *argv[])
{
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        die("signal() failed");
    }

    if (argc != 2) {
        fprintf(stderr, "usage: %s <server_port>\n", argv[0]);
        exit(1);
    }

    unsigned short serv_port = atoi(argv[1]);

    int serv_sock = create_server_socket(serv_port);

    char line[MAX_LINE_SIZE];
    int num_clients = 0;
    int clients[MAX_CLIENTS];

    for (;;) {

        fd_set read;
        FD_ZERO(&read);
        for (int i = 0; i < num_clients; i++) {
            FD_SET(clients[i], &read);
        }
        FD_SET(serv_sock, &read);
        FD_SET(STDIN_FILENO, &read);

        select(FD_SETSIZE, &read, NULL, NULL, NULL);

        // New client connection
        if (FD_ISSET(serv_sock, &read)) {
            assert(num_clients < MAX_CLIENTS);
            int clnt_sock = do_accept(serv_sock);
            clients[num_clients++] = clnt_sock;
        }

        // Forward stdin to clients
        if (FD_ISSET(STDIN_FILENO, &read)) {
            read_line(STDIN_FILENO, line);

            for (int j = 0; j < num_clients; j++) {
                send_line(clients[j], line);
            }
        }

        // Forward one client message to everyone else
        for (int i = 0; i < num_clients; i++) {
            if (!FD_ISSET(clients[i], &read)) {
                continue;
            }

            read_line(clients[i], line);

            for (int j = 0; j < num_clients; j++) {
                if (j == i) {
                    continue;
                }

                send_line(clients[j], line);
            }

            printf("%s", line);
        }

    }

    return 0;
}
