/*
 * cowchat.c
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <semaphore.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>

#define MAX_LINE_SIZE 4096
#define MAX_CLIENTS 4
#define MAX_TABLE_ENTRIES 10

/* poll() indeces */
#define STDIN_IDX 4
#define SOCK_IDX 5
#define PIPE_IDX 6
#define DOM_SOCK_IDX 7

typedef struct table_entry {
    unsigned short port;
    unsigned short num_connected;
} table_entry_t;

#define for_each_client(clients, i) \
    for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i] != -1)

volatile sig_atomic_t exit_signaled = 0;

void handle_sigint(int signo) {
    exit_signaled = 1;
}

void handle_sigchld(int signo) {
    pid_t pid;
    int save_errno;

    // Saving original value of errno because waitpid might change errno.
    save_errno = errno;

    // Keep picking up child return values until there are no more finished
    // children left or until waitpid returns an error.
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
        ;

    errno = save_errno;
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

static int create_server_domain_socket(char *name)
{
    struct sockaddr_un un;

    if (strlen(name) >= sizeof(un.sun_path)) {
        errno = ENAMETOOLONG;
        die("name too long");
    }

    int fd, len;

    // create a UNIX domain datagram socket
    if ((fd = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0)
        die("socket failed");

    // remove the socket file if exists already
    unlink(name);

    // fill in the socket address structure
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strcpy(un.sun_path, name);
    len = offsetof(struct sockaddr_un, sun_path) + strlen(name);

    // bind the name to the descriptor
    if (bind(fd, (struct sockaddr *)&un, len) < 0)
        die("bind failed");

    return fd;
}

static void send_connection(int clnt_sock, int dom_sock)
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
    *((int *) CMSG_DATA(cmptr)) = clnt_sock;

    msg.msg_name = NULL;
    msg.msg_namelen = 0;

    iov[0].iov_base = "FD";
    iov[0].iov_len = 2;
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;

    if (sendmsg(dom_sock, &msg, 0) != 2)
        perror("send_connection");
}

static int recv_connection(int dom_sock)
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
        n = recvmsg(dom_sock, &msg, 0);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            die("Error in recvmsg");
        }
        // Messages with client connections are always sent with
        // "FD" as the message. Silently skip unsupported messages.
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
 * A wrapper around accept(). Accepts a connection using serv_sock and returns
 * the client socket. Returns -1 on error.
 */
int do_accept(int serv_sock)
{
    struct sockaddr_in clnt_addr;
    unsigned int clnt_len = sizeof(struct sockaddr_in);
    return accept(serv_sock, (struct sockaddr *)&clnt_addr, &clnt_len);
}

void broadcast_message(table_entry_t *entry, sem_t *sem, int *clients,
                       char *msg, size_t msg_size, int idx_to_skip, int echo_to_stdout)
{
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
            sem_wait(sem);
            entry->num_connected--;
            sem_post(sem);
        }
    }

    if (echo_to_stdout) {
        write(STDOUT_FILENO, msg, msg_size);
    }
}

// Return the array index of the first empty slot
int find_free_slot(int *clients)
{
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i] == -1) {
            return i;
        }
    }
    return -1;
}

table_entry_t *find_table_entry(table_entry_t *table, int target_port) {
    if (target_port > 0) {
        for (int i = 0; i < MAX_TABLE_ENTRIES; i++) {
            if (table[i].port == target_port) {
                return &table[i];
            }
        }
    }
    return NULL;
}

void moov_client_to_target(int clnt_sock, table_entry_t *target, char *barn_dir)
{
    struct sockaddr_un	un;

    char name[1024];
    snprintf(name, sizeof(name), "%s/cowchat-%d", barn_dir, target->port);

    if (strlen(name) >= sizeof(un.sun_path)) {
        errno = ENAMETOOLONG;
        die("name too long");
    }

    int fd, len;

    // create a UNIX domain datagram socket
    if ((fd = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0)
        die("socket failed");

    // fill in the socket address structure with server's address
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    strcpy(un.sun_path, name);
    len = offsetof(struct sockaddr_un, sun_path) + strlen(name);

    if (connect(fd, (struct sockaddr *)&un, len) < 0) {
        die("connect");
    }

    send_connection(clnt_sock, fd);

    close(fd);
}

int main(int argc, char *argv[])
{
    struct sigaction sa;
    unsigned short serv_port;
    int serv_sock, serv_dom_sock, server_table_fd, new_table_created, res;
    int clients[MAX_CLIENTS], cow_pipe[2];
    char *barn_dir, *sem_name, line[MAX_LINE_SIZE], dom_sock_name[100], server_table_path[1024];
    nfds_t nfds;
    struct pollfd pfds[MAX_CLIENTS + 4];

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        die("signal() failed");
    }

    sa.sa_handler = &handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        die("sigaction");
    }

    // Install a handler for SIGCHLD so that cowsay child processes are waited
    // on.
    sa.sa_handler = &handle_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    if (sigaction(SIGCHLD, &sa, NULL))
        die("sigaction");

    // sem_name: The semaphore name used to synchronize access to the registry.
    // barn_dir: Path to the directory in which the registry and named domain
    //           sockets are located.
    if (argc != 4 || argv[2][0] != '/') {
        fprintf(stderr, "usage: %s <server_port> </sem_name> <barn_dir>\n", argv[0]);
        exit(1);
    }

    serv_port = atoi(argv[1]);
    serv_sock = create_server_socket(serv_port);

    if (serv_port == 0) {
        fprintf(stderr, "initializing cowchat...\n");
        exit(0);
    }

    barn_dir = argv[3];
    // Create our named domain socket in the barn_dir. Use the serv_port to
    // name the domain socket so another server can easily locate it within the
    // barn_dir.
    snprintf(dom_sock_name, sizeof(dom_sock_name), "%s/cowchat-%d", barn_dir, serv_port);
    serv_dom_sock = create_server_domain_socket(dom_sock_name);

    // Open the named semaphore (and create it if it wasn't already there).
    sem_name = argv[2];
    sem_t *sem = sem_open(sem_name, O_CREAT, 0644, 1);
    if (sem == SEM_FAILED) {
        die("sem_open");
    }

#ifdef DEBUG
    int sem_val;
    assert(sem_getvalue(sem, &sem_val) == 0);
    fprintf(stderr, "current sem value: %d\n", sem_val);
#endif

    sem_wait(sem);

    // If this is the first cowchat server, the registry won't be there yet.
    // Open it in O_EXCL so we know if we just created it (and proceed to
    // initialize it if so).
    snprintf(server_table_path, sizeof(server_table_path), "%s/server_table", barn_dir);
    server_table_fd = open(server_table_path, O_CREAT | O_EXCL | O_RDWR, 0644);
    new_table_created = (server_table_fd != -1);

    if (new_table_created) {
        // Extend the file to the size of the table
        res = ftruncate(server_table_fd, sizeof(table_entry_t) * MAX_TABLE_ENTRIES);
    } else {
        // File already exists, reopen without O_CREAT and O_EXCL
        res = server_table_fd = open(server_table_path, O_RDWR);
    }
    if (res == -1) {
        sem_post(sem);
        sem_close(sem);
        die("server table initialization failed");
    }

    table_entry_t *server_table = mmap(NULL, sizeof(table_entry_t) * MAX_TABLE_ENTRIES,
                                       PROT_READ | PROT_WRITE, MAP_SHARED, server_table_fd, 0);
    if (server_table == MAP_FAILED) {
        sem_post(sem);
        sem_close(sem);
        die("mmap");
    }
    close(server_table_fd);

    // Initialize the registry, which is just an array of table_entry_t. Each
    // entry represents a registered cowchat server (its port number and how
    // many clients are connected to it). We use port=0 to denote a free entry.
    if (new_table_created) {
        memset(server_table, 0, sizeof(table_entry_t) * MAX_TABLE_ENTRIES);
    }

    table_entry_t *entry = NULL;
    for (int i = 0; i < MAX_TABLE_ENTRIES; i++) {
        // Find a free entry for this cowchat server.
        if (server_table[i].port == 0) {
            entry = &server_table[i];
            break;
        }
    }
    if (entry == NULL) {
        sem_post(sem);
        sem_close(sem);
        fprintf(stderr, "no free stable in the barn\n");
        exit(1);
    }
    entry->port = serv_port;
    entry->num_connected = 0;

    sem_post(sem);

    // Initialize client socket array. Empty slots are indicated by -1
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i] = -1;
    }

    pipe(cow_pipe);

    for (;;) {
        // pfds = { clients, stdin, serv_sock, cow_pipe[0], serv_dom_sock }
        nfds = 3;

        // Add STDIN, the read end of the cowchat pipe, and the server's domain
        // socket to the read set
        pfds[STDIN_IDX].fd = STDIN_FILENO;
        pfds[PIPE_IDX].fd = cow_pipe[0];
        pfds[DOM_SOCK_IDX].fd = serv_dom_sock;
        pfds[STDIN_IDX].events = pfds[PIPE_IDX].events = pfds[DOM_SOCK_IDX].events = POLLIN;

        // Add connected clients to the read set.
        for (int i = 0; i < MAX_CLIENTS; i++) {
            pfds[i].fd = clients[i];
            pfds[i].events = POLLIN;
            nfds++;
        }

        // We add serv_sock to the read set to accept a new connection only if
        // there is a slot available.
        sem_wait(sem);
        if (entry->num_connected < MAX_CLIENTS) {
            pfds[SOCK_IDX].fd = serv_sock;
            pfds[SOCK_IDX].events = POLLIN;
        } else {
            pfds[MAX_CLIENTS + 1].fd = -1;
            pfds[MAX_CLIENTS + 1].events = 0;
        }
        nfds++;
        sem_post(sem);

        if (poll(pfds, nfds, -1) == -1) {
            if (exit_signaled) {
                assert(errno == EINTR);
                fprintf(stderr, "cowchat received SIGINT\n");
            } else if (errno == EINTR) {
                // Interrupted by SIGCHLD
                continue;
            } else {
                perror("select");
            }
            break;
        }

        int stdin_poll = pfds[STDIN_IDX].revents & POLLIN;
        int sock_poll = pfds[SOCK_IDX].revents & POLLIN;
        int pipe_poll = pfds[PIPE_IDX].revents & POLLIN;
        int domain_sock_poll = pfds[DOM_SOCK_IDX].revents & POLLIN;

        // New client connection
        if (sock_poll) {
            int can_accept;

            sem_wait(sem);
            if (entry->num_connected < MAX_CLIENTS) {
                entry->num_connected++;
                can_accept = 1;
            } else {
                // We may have been sent a connection while we were monitoring
                // serv_sock and now we don't have the room for the new client
                // connection on our serv_sock. Leave the new client enqueued
                // and move on.
                can_accept = 0;
            }
            sem_post(sem);

            if (can_accept) {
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
        }

        // Forward STDIN to connected clients
        if (stdin_poll) {
            if (fgets(line, sizeof(line), stdin) == NULL) {
                // Server admin typed Ctrl-D at the console. Disconnect all
                // clients and shutdown.
                fprintf(stderr, "EOF on stdin\n");
                assert(feof(stdin));
                break;
            }
            size_t n = strlen(line);
            broadcast_message(entry, sem, clients, line, n,
                              /*idx_to_skip=*/-1, /*echo_to_stdout=*/0);
        }

        // Forward output from cowsay to connected clients and echo to stdout
        if (pipe_poll) {
            char buf[4096];
            ssize_t r;
            r = read(cow_pipe[0], buf, sizeof(buf));
            assert(r > 0);
            broadcast_message(entry, sem, clients, buf, r,
                              /*idx_to_skip=*/-1, /*echo_to_stdout=*/1);
        }

        // Receive a moov'd client connection
        if (domain_sock_poll) {
            int free_slot = find_free_slot(clients);
	    // The source server "reserves" a slot by incrementing our
	    // num_connected before sending the connection. Therefore, if we
	    // are just now receiving a connection, there must be a free slot.
            assert(free_slot != -1);

            clients[free_slot] = recv_connection(serv_dom_sock);
            fprintf(stderr, "client moov'd in (sock=%d)\n", clients[free_slot]);
        }

        // For each client that has sent a message, forward it to everyone else
        for_each_client(clients, i) {
            int client_poll = pfds[i].revents & POLLIN;
            // Skip over clients that haven't sent anything
            if (!client_poll) {
                continue;
            }

            // Receive `sizeof(line) - 1` bytes to leave room for a
            // null-terminator. This is needed since this string may be passed
            // to execlp() or atoi()
            ssize_t r = recv(clients[i], line, sizeof(line) - 1, 0);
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
                sem_wait(sem);
                entry->num_connected--;
                sem_post(sem);

            }
            line[r] = '\0';

            const char *cow_command = "/cowsay ";
            const size_t cow_len = strlen(cow_command);
            const char *moov_command ="/moovme ";
            const size_t moov_len = strlen(moov_command);

            if (strncmp(line, moov_command, moov_len) == 0) {
                char *err_msg = NULL;
                int target_port = atoi(line + moov_len);
                table_entry_t *target_entry = find_table_entry(server_table, target_port);
                if (target_entry == NULL) {
                    err_msg = "invalid port number\n";
                } else {
                    sem_wait(sem);
                    if (target_entry->num_connected < MAX_CLIENTS) {
                        // Reserve a slot on the target server.
                        target_entry->num_connected++;
                        // Release a slot on this server.
                        entry->num_connected--;
                    } else {
                        err_msg = "target server is full\n";
                    }
                    sem_post(sem);
                }

                if (err_msg == NULL) {
                    moov_client_to_target(clients[i], target_entry, barn_dir);
                    fprintf(stderr, "client moov'd out (sock=%d)\n", clients[i]);
                    close(clients[i]);
                    clients[i] = -1;
                } else {
                    size_t err_msg_len = strlen(err_msg);
                    if (send(clients[i], err_msg, err_msg_len, 0) != err_msg_len) {
                        // Connection to clients[i] broke, close the socket and
                        // mark the slot available
                        perror("send");
                        fprintf(stderr, "closing sock=%d\n", clients[i]);
                        close(clients[i]);
                        clients[i] = -1;
                        sem_wait(sem);
                        entry->num_connected--;
                        sem_post(sem);
                    }
                }
            } else if (strncmp(line, cow_command, cow_len) == 0) {

	        if (line[strlen(line) - 1] == '\n')
		    line[strlen(line) - 1] = 0; /* replace newline with null */

                char *arg = line + cow_len;
                pid_t pid = fork();
                if (pid == 0) {
                    dup2(cow_pipe[1], STDOUT_FILENO);
                    close(cow_pipe[0]);
                    close(cow_pipe[1]);
                    for_each_client(clients, i) close(clients[i]);
                    close(serv_sock);
                    close(serv_dom_sock);
                    munmap(server_table, sizeof(table_entry_t) * MAX_TABLE_ENTRIES);
                    sem_close(sem);
                    execlp("cowsay", "cowsay", arg, (char *)0);
                    die("execl");
                } else if (pid > 0) {
                    continue;
                } else {
                    die("fork");
                }
            } else {
                // Forward the message from client[i], but don't broadcast back
                // to client[i]
                broadcast_message(entry, sem, clients, line, r,
                                  /*idx_to_skip=*/i, /*echo_to_stdout=*/1);
            }
        }
    }  // for(;;)

    // Attempt graceful exit. Note that this is imperfect -- e.g., it assumes
    // no moov'd clients are inflight to this server.
    sem_wait(sem);
    entry->port = 0;
    entry->num_connected = 0;
    sem_post(sem);
    for_each_client(clients, i) close(clients[i]);
    close(serv_sock);
    close(serv_dom_sock);
    unlink(dom_sock_name);
    munmap(server_table, sizeof(table_entry_t) * MAX_TABLE_ENTRIES);
    sem_close(sem);
    return 0;
}
