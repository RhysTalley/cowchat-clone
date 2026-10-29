/*
 * netchat.c
 */

#include <stdio.h>      /* for printf() and fprintf() */
#include <sys/socket.h> /* for socket(), bind(), and connect() */
#include <arpa/inet.h>  /* for sockaddr_in and inet_ntoa() */
#include <stdlib.h>     /* for atoi() and exit() */
#include <stddef.h>
#include <string.h>     /* for memset() */
#include <unistd.h>     /* for close() */
#include <signal.h>     /* for signal() */
#include <assert.h>     /* for assert() */
#include <errno.h>
#include <semaphore.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <sys/mman.h>

#define MAX_LINE_SIZE 4096
#define MAX_CLIENTS 4

typedef struct table_entry {
    char nickname[50];
    char domsock_path[256];
    // -1 -> inactive
    int num_connected;
} table_entry_t;

#define MAX_TABLE_ENTRIES 10

static void die(const char *message)
{
    perror(message);
    exit(1);
}

static void send_connection(table_entry_t *target, int fd)
{
    // Create a fucking socket here
    int sock;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));

    if ((sock = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0)
        die("send_connection::socket");

    un.sun_family = AF_UNIX;
    strcpy(un.sun_path, target->domsock_path);

    int addr_sz = offsetof(struct sockaddr_un, sun_path) + strlen(un.sun_path);
    // if (bind(sock, (struct sockaddr *)&un, addr_sz) < 0)
    //     die("send_connection::bind");
    // printf("before conn\n");
    if (connect(sock, (struct sockaddr *)&un, addr_sz) < 0)
        die("send_connection::connect");
    // printf("after conn\n");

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

    if (sendmsg(sock, &msg, 0) != 2)
        die("Failed to send connection to netchat peer");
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

static int create_server_domain_socket(unsigned short port)
{
    char buf[15];
    snprintf(buf, sizeof(buf), "netchat-%d", port);

    int serv_sock, serv_addr_sz;

    if ((serv_sock = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0)
        die("socket() failed");

    struct sockaddr_un serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sun_family = AF_UNIX;
    strcpy(serv_addr.sun_path, buf);

    serv_addr_sz = offsetof(struct sockaddr_un, sun_path) + strlen(serv_addr.sun_path);

    if (bind(serv_sock, (struct sockaddr *)&serv_addr, serv_addr_sz) < 0)
        die("bind() failed");

    // No listen() since we're doing connectionless datagram?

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
        die("send_line::send");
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


int main(int argc, char *argv[])
{
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        die("signal() failed");
    }

    if (argc != 4) {
        fprintf(stderr, "usage: %s <server_port> <nickname> <table_dir>\n", argv[0]);
        exit(1);
    }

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

    int serv_dom_sock = create_server_domain_socket(serv_port);

    char server_table_path[1024];
    sprintf(server_table_path, "%s/server_table", argv[3]);
    // TODO: dont hardcode this
    char *server_table_sem_path = "/server_table.sem";

    sem_t *server_table_sem = sem_open(server_table_sem_path, O_CREAT | O_RDWR, 0644, 1);
    if (server_table_sem == SEM_FAILED) {
        die("sem_open");
    }

    sem_wait(server_table_sem);

    int server_table_fd = open(server_table_path, O_CREAT | O_RDWR, 0644);
    assert(server_table_fd);

    struct stat statbuf;
    // If we created the file, zero it out and initialize
    int new_table = 0;
    assert(fstat(server_table_fd, &statbuf) == 0);
    if (statbuf.st_size == 0) {
        new_table = 1;
        ftruncate(server_table_fd, sizeof(table_entry_t) * MAX_TABLE_ENTRIES);
    }
    printf("new table: %d\n", new_table);

    table_entry_t *server_table = mmap(NULL, sizeof(table_entry_t) * MAX_TABLE_ENTRIES, PROT_READ | PROT_WRITE, MAP_SHARED, server_table_fd, 0);
    assert(server_table != MAP_FAILED);


    if (new_table) {
        // initialize
        for (int i = 0; i < MAX_TABLE_ENTRIES; i++) {
            server_table[i].num_connected = -1;
        }
    }

    table_entry_t *entry = NULL;
    for (int i = 0; i < MAX_TABLE_ENTRIES; i++) {
        // Find open entry
        if (server_table[i].num_connected == -1) {
            entry = &server_table[i];
            break;
        }
    }
    assert(entry != NULL);
    strcpy(entry->nickname, argv[2]);
    // TODO: this needs to be abs path
    sprintf(entry->domsock_path, "netchat-%d", serv_port);
    entry->num_connected = 0;

    sem_post(server_table_sem);

    char line[MAX_LINE_SIZE];
    int clients[MAX_CLIENTS];
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i] = -1;
    }


    for (;;) {

        fd_set read;
        FD_ZERO(&read);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i] != -1)
                FD_SET(clients[i], &read);
        }
        FD_SET(serv_sock, &read);
        FD_SET(STDIN_FILENO, &read);
        FD_SET(worker_process_fd, &read);
        FD_SET(serv_dom_sock, &read);

        printf("sel\n");
        select(FD_SETSIZE, &read, NULL, NULL, NULL);

        // New client connection
        if (FD_ISSET(serv_sock, &read)) {
            printf("serv_sock\n");
            int clnt_sock = do_accept(serv_sock);

            int can_accept = 0;
            sem_wait(server_table_sem);
            if (entry->num_connected < MAX_CLIENTS) {
                entry->num_connected++;
                can_accept = 1;
            }
            sem_post(server_table_sem);

            if (!can_accept) {
                close(clnt_sock);
                continue;
            }

            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i] == -1) {
                    clients[i] = clnt_sock;
                    printf("got\n");
                    break;
                }
            }
        }

        // Forward stdin to clients
        if (FD_ISSET(STDIN_FILENO, &read)) {
            printf("stdin\n");
            read_line(STDIN_FILENO, line);

            for (int j = 0; j < MAX_CLIENTS; j++) {
                if (clients[j] != -1)
                    send_line(clients[j], line);
            }
        }

        if (FD_ISSET(worker_process_fd, &read)) {
            printf("worker\n");
            int r = 0; char buf[4096];
            if ((r = recv(worker_process_fd, buf, sizeof(buf), 0)) < 0) {
                die("recv");
            }

            for (int j = 0; j < MAX_CLIENTS; j++) {
                if (clients[j] != -1 && send(clients[j], buf, r, 0) != r) {
                    die("send");
                }
            }
        }

        if (FD_ISSET(serv_dom_sock, &read)) {
            printf("dom\n");
            int clnt_sock = recv_connection(serv_dom_sock);
            // protocol: the sender already reserved, so we must have space
            for (int i = 0; i < MAX_CLIENTS; i++) {
                if (clients[i] == -1) {
                    clients[i] = clnt_sock;
                    break;
                }
            }
        }

        // Forward one client message to everyone else
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clients[i] == -1 || !FD_ISSET(clients[i], &read)) {
                continue;
            }

            printf("client %d\n", i);
            read_line(clients[i], line);
            printf("%s", line);

            // Special command, only forward to worker process.
            // TODO: all of this code sucks, im so sorry
            if (line[0] == '/') {
                // TODO: search by nickname, not by index
                if (line[1] == 'j') { // /j <index>
                    // Insanely cringe
                    int chatroom_index = line[3] - '0';
                    int can_send = 0;
                    table_entry_t *target = &server_table[chatroom_index];
                    sem_wait(server_table_sem);
                    if (target->num_connected != -1 && target->num_connected < MAX_CLIENTS) {
                        can_send = 1;
                        // reserve
                        target->num_connected++;
                        // release
                        entry->num_connected--;
                    }
                    sem_post(server_table_sem);
                    if (!can_send) {
                        // TODO: maybe send error msg to this client..
                        send_line(clients[i], "<it's full dude>\n");
                        // just continue i guess
                        continue;
                    }
                    send_connection(target, clients[i]);
                    clients[i] = -1;
                    continue;
                }
                if (line[1] == 'l') { // /l(ist)
                    // TODO: maybe don't send one line at a time here.
                    // Maybe print which one you're connected to with a *
                    sem_wait(server_table_sem);
                    char listbuf[4096];
                    for (int j = 0; j < MAX_TABLE_ENTRIES; j++) {
                        if (server_table[j].num_connected != -1) {
                            sprintf(listbuf, "server: %s | num_connected: %d\n", server_table[j].nickname, server_table[j].num_connected);
                            send_line(clients[i], listbuf);
                        }
                    }
                    // It's def not safe to hold the sem this long.. should
                    // really print everything into a buffer, release sem,
                    // then send
                    sem_post(server_table_sem);
                    continue;
                }
                // some other /command, send to worker process
                if (send(worker_process_fd, line, strlen(line) + 1, 0)
                        != strlen(line) + 1) {
                    die("send");
                }
                continue;
            }

            // Normal message
            for (int j = 0; j < MAX_CLIENTS; j++) {
                if (j == i || clients[j] == -1) {
                    continue;
                }

                send_line(clients[j], line);
            }

        }

    }

    return 0;
}
