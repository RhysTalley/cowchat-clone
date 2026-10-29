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
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/mman.h>

#define MAX_LINE_SIZE 4096
#define MAX_CLIENTS 4
#define NUM_ROOMS 2

typedef struct {
    // TODO: Use semaphore to synchronize num_connected, add notion of
    // chatroom being full..
    // sem_t sem;
    int sockets[NUM_ROOMS];
    // int num_connected[5];
} chatrooms_t;

chatrooms_t *chatrooms = NULL;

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
        die("send");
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
        die("read");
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

void handle_sigchld(int signo) {
    pid_t pid;
    int save_errno;

    // Saving original value of errno because waitpid might change errno.
    save_errno = errno;

    // Keep picking up child return values until there are no more finished
    // children left or until waitpid returns an error.
    while(1) {
        pid = waitpid(-1, NULL, WNOHANG);
        if (pid <= 0)
            break;
    }

    errno = save_errno;
}

void worker_process(int main_fd) {
     struct sigaction sa;
    sa.sa_handler = &handle_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    assert(sigaction(SIGCHLD, &sa, NULL) == 0);

    while (1) {
        char buf[4096];
        int r = 0;

        if ((r = recv(main_fd, buf, 4096, 0)) < 0) {
            die("recv");
        }

        // TODO(hans): Parse better
        if (strcmp(buf, "/fortune\n") == 0) {
            if (fork() == 0) {
                dup2(main_fd, STDOUT_FILENO);
                close(main_fd);

                execl("/usr/games/fortune", "fortune", (char *) 0);
                die("execl");
            }
        } else if (strcmp(buf, "/fortune-cow\n") == 0) {
            int fd[2];
            pipe(fd);

            if (fork() == 0) {
                close(fd[0]);
                close(main_fd);
                dup2(fd[1], STDOUT_FILENO);
                close(fd[1]);
                execl("/usr/games/fortune", "fortune", (char *) 0);
                die("execl");
            }

            if (fork() == 0) {
                close(fd[1]);
                dup2(main_fd, STDOUT_FILENO);
                close(main_fd);
                dup2(fd[0], STDIN_FILENO);
                close(fd[0]);
                execl("/usr/games/cowsay", "cowsay", (char *) 0);
                die("execl");
            }

            close(fd[0]);
            close(fd[1]);

        } else {
            char buf2[4096];
            int n = snprintf(buf2, sizeof(buf2), "Unknown command: %s\n", buf);
            if (send(main_fd, buf2, n, 0) != n) {
                die("send");
            }
        }

    }
}

static void send_connection(int target, int fd)
{
    struct msghdr msg;
    struct iovec iov[1];

    union {
      struct cmsghdr cm;
      char control[CMSG_SPACE(sizeof(int))];
    } ctrl_un = {0};
    struct cmsghdr *cmptr;


    msg.msg_control = ctrl_un.control;
    msg.msg_controllen = sizeof(ctrl_un.control);

    cmptr = CMSG_FIRSTHDR(&msg);
    cmptr->cmsg_len = CMSG_LEN(sizeof(int));
    cmptr->cmsg_level = SOL_SOCKET;
    cmptr->cmsg_type = SCM_RIGHTS;
    *((int *) CMSG_DATA(cmptr)) = fd;

    msg.msg_name = NULL;
    msg.msg_namelen = 0;

    iov[0].iov_base = "FD";
    iov[0].iov_len = 2;
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;

    if (sendmsg(target, &msg, 0) != 2)
        die("Failed to send connection to child");
}


static int recv_connection(int sock)
{
    struct msghdr msg;
    struct iovec iov[1];
    ssize_t n;
    char buf[64];

    union {
      struct cmsghdr cm;
      char control[CMSG_SPACE(sizeof(int))];
    } ctrl_un;
    struct cmsghdr *cmptr;

    msg.msg_control = ctrl_un.control;
    msg.msg_controllen = sizeof(ctrl_un.control);

    msg.msg_name = NULL;
    msg.msg_namelen = 0;

    iov[0].iov_base = buf;
    iov[0].iov_len = sizeof(buf);
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;

    for (;;) {
        n = recvmsg(sock, &msg, 0);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            die("Error in recvmsg");
        }
        // Messages with client connections are always sent with "FD" as the
        // message. Silently skip unsupported messages.
        if (n != 2 || buf[0] != 'F' || buf[1] != 'D')
            continue;

        if ((cmptr = CMSG_FIRSTHDR(&msg)) != NULL
            && cmptr->cmsg_len == CMSG_LEN(sizeof(int))
            && cmptr->cmsg_level == SOL_SOCKET
            && cmptr->cmsg_type == SCM_RIGHTS)
            return *((int *) CMSG_DATA(cmptr));
    }
}

void chatroom_loop(int id, int chatroom_socket) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)
            die("socketpair");
    if (fork() == 0) {
        close(pair[0]);
        worker_process(pair[1]);
        return;
    }

    int worker_process_fd = pair[0];
    close(pair[1]);

    char line[MAX_LINE_SIZE];
    int num_clients = 0;
    int clients[MAX_CLIENTS];

    for (;;) {

        fd_set read;
        FD_ZERO(&read);
        for (int i = 0; i < num_clients; i++) {
            // TODO: make clients array circular
            if (clients[i] != -1)
                FD_SET(clients[i], &read);
        }
        // Only main chatroom accepts new connections
        // FD_SET(serv_sock, &read);
        // IDK, only main chatroom reads from STDIN
        // TODO: let server attach to any chat session?
        // FD_SET(STDIN_FILENO, &read);
        FD_SET(worker_process_fd, &read);
        FD_SET(chatroom_socket, &read);

        select(FD_SETSIZE, &read, NULL, NULL, NULL);

        // New client connection
        // if (FD_ISSET(serv_sock, &read)) {
        //     assert(num_clients < MAX_CLIENTS);
        //     int clnt_sock = do_accept(serv_sock);
        //     clients[num_clients++] = clnt_sock;
        // }

        // // Forward stdin to clients
        // if (FD_ISSET(STDIN_FILENO, &read)) {
        //     read_line(STDIN_FILENO, line);

        //     for (int j = 0; j < num_clients; j++) {
        //         send_line(clients[j], line);
        //     }
        // }
        //
        //
        if (FD_ISSET(chatroom_socket, &read)) {
            assert(num_clients < MAX_CLIENTS);
            int clnt_sock = recv_connection(chatroom_socket);
            clients[num_clients++] = clnt_sock;
        }

        if (FD_ISSET(worker_process_fd, &read)) {
            int r = 0; char buf[4096];
            if ((r = recv(worker_process_fd, buf, sizeof(buf), 0)) < 0) {
                die("recv");
            }

            for (int j = 0; j < num_clients; j++) {
                if (send(clients[j], buf, r, 0) != r) {
                    die("send");
                }
            }
        }

        // Forward one client message to everyone else
        for (int i = 0; i < num_clients; i++) {
            if (clients[i] == -1 || !FD_ISSET(clients[i], &read)) {
                continue;
            }

            read_line(clients[i], line);
            printf("%s", line);

            // Special command, only forward to worker process.
            // TODO(hans): Make this not garbage.
            if (line[0] == '/') {
                 // TODO: Make this not garbage..
                char *match;
                if ((match = strstr(line, "/join"))) {
                    // Insanely cringe
                    int chatroom_id = line[6] - '0';
                    assert(chatroom_id != id);
                    send_connection(chatrooms->sockets[chatroom_id], clients[i]);
                    clients[i] = -1;
                    continue;
                }
                if (send(worker_process_fd, line, strlen(line) + 1, 0)
                        != strlen(line) + 1) {
                    die("send");
                }
                continue;
            }

            // Normal message
            for (int j = 0; j < num_clients; j++) {
                if (j == i || clients[j] == -1) {
                    continue;
                }

                send_line(clients[j], line);
            }

        }

    }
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

    // Fork off chatrooms
    chatrooms = mmap(NULL, sizeof(chatrooms_t), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (chatrooms == MAP_FAILED)
        die("mmap");
    int chatroom_sockets[NUM_ROOMS][2];
    for (int i = 0; i < NUM_ROOMS; i++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, chatroom_sockets[i]) != 0)
            die("socketpair");
        // Send fd
        chatrooms->sockets[i] = chatroom_sockets[i][0];
    }

    for (int i = 1; i < NUM_ROOMS; i++) {
        if (fork()) continue;

        for (int j = 0; j < NUM_ROOMS; j++) {
            // Close all receiving end except our own. Also close our own send socket
            if (j != i)
                close(chatroom_sockets[j][1]);
            if (j == i)
                close(chatroom_sockets[j][0]);
        }

        chatroom_loop(i, chatroom_sockets[i][1]);
        return 0;
    }

    int chatroom_socket = chatroom_sockets[0][1];
    close(chatroom_sockets[0][0]);
    for (int i = 1; i < NUM_ROOMS; i++) {
        close(chatroom_sockets[i][1]);
    }


    // Main chatroom setup
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)
            die("socketpair");
    if (fork() == 0) {
        close(pair[0]);
        worker_process(pair[1]);
        return 0;
    }

    int worker_process_fd = pair[0];
    close(pair[1]);

    unsigned short serv_port = atoi(argv[1]);

    int serv_sock = create_server_socket(serv_port);

    char line[MAX_LINE_SIZE];
    int num_clients = 0;
    int clients[MAX_CLIENTS];

    for (;;) {

        fd_set read;
        FD_ZERO(&read);
        for (int i = 0; i < num_clients; i++) {
            // TODO: make clients array circular
            if (clients[i] != -1)
                FD_SET(clients[i], &read);
        }
        FD_SET(serv_sock, &read);
        FD_SET(STDIN_FILENO, &read);
        FD_SET(worker_process_fd, &read);
        FD_SET(chatroom_socket, &read);

        select(FD_SETSIZE, &read, NULL, NULL, NULL);

        // New client connection
        if (FD_ISSET(serv_sock, &read)) {
            assert(num_clients < MAX_CLIENTS);
            int clnt_sock = do_accept(serv_sock);
            clients[num_clients++] = clnt_sock;
        }

        if (FD_ISSET(chatroom_socket, &read)) {
            assert(num_clients < MAX_CLIENTS);
            int clnt_sock = recv_connection(chatroom_socket);
            clients[num_clients++] = clnt_sock;
        }

        // Forward stdin to clients
        if (FD_ISSET(STDIN_FILENO, &read)) {
            read_line(STDIN_FILENO, line);

            for (int j = 0; j < num_clients; j++) {
                if (clients[j] != -1) send_line(clients[j], line);
            }
        }

        if (FD_ISSET(worker_process_fd, &read)) {
            int r = 0; char buf[4096];
            if ((r = recv(worker_process_fd, buf, sizeof(buf), 0)) < 0) {
                die("recv");
            }

            for (int j = 0; j < num_clients; j++) {
                if (clients[j] == -1) continue;
                if (send(clients[j], buf, r, 0) != r) {
                    die("send");
                }
            }
        }

        // Forward one client message to everyone else
        for (int i = 0; i < num_clients; i++) {
            if (clients[i] == -1 || !FD_ISSET(clients[i], &read)) {
                continue;
            }

            read_line(clients[i], line);
            printf("%s", line);

            // Special command, only forward to worker process.
            // TODO(hans): Make this not garbage.
            if (line[0] == '/') {
                // TODO: Make this not garbage..
                char *match = strstr(line, "/join");
                if (match) {
                    // Insanely cringe
                    int chatroom_id = line[6] - '0';
                    assert(chatroom_id != 0);
                    send_connection(chatrooms->sockets[chatroom_id], clients[i]);
                    clients[i] = -1;
                    continue;
                }
                if (send(worker_process_fd, line, strlen(line) + 1, 0)
                        != strlen(line) + 1) {
                    die("send");
                }
                continue;
            }

            // Normal message
            for (int j = 0; j < num_clients; j++) {
                if (j == i || clients[j] == -1) {
                    continue;
                }

                send_line(clients[j], line);
            }

        }

    }

    return 0;
}
