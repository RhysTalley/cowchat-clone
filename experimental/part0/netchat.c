/*
 * netchat.c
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
#include <errno.h>

int exit_signalled = 0;
int print_stats = 0;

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
 * A wrapper around accept().
 * Accepts a connection using serv_sock and returns the clnt_sock.
 */
int do_accept(int serv_sock) {
    struct sockaddr_in clnt_addr;
    unsigned int clnt_len = sizeof(struct sockaddr_in);
    int clnt_sock = 0;
    if ((clnt_sock = accept(serv_sock, (struct sockaddr *)&clnt_addr,
                            &clnt_len)) == -1) {
        if (exit_signalled == 1) {
            printf("%d: SIGINT\n", getpid());
            return -1;
        } else {
            die("accept");
        }
    }

    return clnt_sock;
}

void handle_sigint(int signo) {
    exit_signalled = 1;
}

void handle_sigusr1(int signo) {
    print_stats = 1;
}

void handle_stdin(int client_sock) {
    char buf[4096];
    int n = 0;
    int lines_sent = 0;

loop1:
    while (fgets(buf, sizeof(buf), stdin) != NULL) {
        n = strlen(buf);
        if (send(client_sock, buf, n, 0) != n)
            die("send failed");
        lines_sent++;
    }

    if (ferror(stdin)) { // TODO: delete
        if (print_stats) {
            printf("[ lines sent: %d ]\n", lines_sent);
            print_stats = 0;
            goto loop1;
        } else if (errno == EINTR) {
            printf("%d: SIGINT\n", getpid());
        } else {
            die("fgets");
        }
    }

    close(client_sock);
}

void handle_client_sock(int client_sock) {
    char buf[4096];
    int r = 0;
    int lines_received = 0;

loop2:
    // TODO: use fgets
    while ((r = recv(client_sock, buf, sizeof(buf), 0)) > 0) {
        lines_received++;
        fwrite(buf, r, 1, stdout);
    }

    if (r < 0) { // TODO: remove
        if (print_stats) {
            printf("[ lines received: %d ]\n", lines_received);
            print_stats = 0;
            goto loop2;
        } else if (errno == EINTR) {
            printf("%d: SIGINT\n", getpid());
        } else {
            die("recv");
        }
    }

    close(client_sock);
}

int main(int argc, char **argv)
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


    struct sigaction sa;
    sa.sa_handler = &handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    assert(sigaction(SIGINT, &sa, NULL) == 0);
    sa.sa_handler = &handle_sigusr1;
    assert(sigaction(SIGUSR1, &sa, NULL) == 0);

    int client_sock = do_accept(serv_sock);
    if (client_sock == -1) {
        goto exit;
    }

    pid_t pid = fork();
    assert(pid >= 0);

    if (pid > 0) {
        handle_stdin(client_sock);
        kill(pid, SIGINT);
        waitpid(pid, NULL, 0);
    } else {
        handle_client_sock(client_sock);
        kill(getppid(), SIGINT);
    }

exit:
    close(serv_sock);

    return 0;
}
