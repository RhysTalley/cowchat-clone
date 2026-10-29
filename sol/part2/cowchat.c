/*
 * cowchat.c
 */

#include <stdio.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <assert.h>
#include <sys/types.h>
#include <sys/wait.h>

#define MAX_LINE_SIZE 4096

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

void handle_stdin(int client_sock) {
    char line[MAX_LINE_SIZE];
    size_t n;

    while (fgets(line, sizeof(line), stdin) != NULL) {
        n = strlen(line);
        if (send(client_sock, line, n, 0) != n) {
            perror("send");
            return;
        }
    }

    if (exit_signaled) {
        fprintf(stderr, "parent received SIGINT\n");
    } else if (ferror(stdin)) {
        perror("fgets");
    } else {
        assert(feof(stdin));
        fprintf(stderr, "EOF on stdin\n");
    }
}

void handle_client(int client_sock) {
    char line[MAX_LINE_SIZE];
    ssize_t r;

    while ((r = recv(client_sock, line, sizeof(line), 0)) > 0) {
        fwrite(line, r, 1, stdout);
    }

    if (exit_signaled) {
        fprintf(stderr, "child received SIGINT\n");
    } else if (r < 0) {
        perror("recv");
    } else {
        assert(r == 0);
        fprintf(stderr, "client_sock closed\n");
    }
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

    int clnt_sock = do_accept(serv_sock);
    if (clnt_sock == -1) {
        close(serv_sock);
        if (exit_signaled) {
            fprintf(stderr, "SIGINT during accept()\n");
            exit(1);
        } else {
            die("accept");
        }
    }

    pid_t pid = fork();
    if (pid > 0) {
        handle_stdin(clnt_sock);
        kill(pid, SIGINT);
        close(clnt_sock);
        close(serv_sock);
    } else if (pid == 0) {
        close(serv_sock);
        handle_client(clnt_sock);
        kill(getppid(), SIGINT);
        close(clnt_sock);
        exit(0);
    } else {
        close(clnt_sock);
        close(serv_sock);
        die("fork");
    }

    waitpid(pid, NULL, 0);
    return 0;
}
