// Standard libraries for I/O, threading, signals, and system calls
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <inttypes.h>
#include <ctype.h>
#include <time.h>

// Application-specific headers for markdown operations
#include "markdown.h"
#include "document.h"

// Constants
#define MAX_USERNAME 64
#define FIFO_NAME_LEN 128
#define MAX_DOC_SIZE 4096
#define MAX_LOG 1024
#define MAX_PENDING 1024
#define MAX_CLIENTS 64

// Signal numbers for real-time signal-based communication
#define SIGNAL_CLIENT_REQUEST  SIGRTMIN
#define SIGNAL_CLIENT_ACK      (SIGRTMIN+1)

// Structure for command logging
typedef struct {
    char user[MAX_USERNAME];
    char raw_command[256];
    char result[64];
} CommandLog;

// Arguments passed to each client thread
typedef struct {
    pid_t client_pid;
} ClientArgs;

// Structure to hold queued (pending) client commands
typedef struct {
    char username[MAX_USERNAME];
    char original_cmd[256];
    uint64_t client_version;
    char role[16];
} QueuedCommand;

// Output descriptor per client for broadcasting
typedef struct {
    pid_t pid;
    int fd_write;
} ClientOutput;

// Global state for pending/committed commands and synchronization
static QueuedCommand pending_commands[MAX_PENDING];
static int pending_count = 0;
static pthread_mutex_t pending_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static ClientOutput client_outputs[MAX_CLIENTS];
static int client_output_count = 0;
static pthread_mutex_t client_output_lock = PTHREAD_MUTEX_INITIALIZER;

static int time_interval_ms = 0;

static document *global_doc = NULL;
static CommandLog command_log[MAX_LOG];
static int log_count = 0;
static int pending_log_count = 0;
static int client_count = 0;
static pthread_mutex_t client_lock = PTHREAD_MUTEX_INITIALIZER;

static QueuedCommand committed_commands[MAX_PENDING];
static int committed_count = 0;

// Forward declaration
static void *handle_client(void *arg);

// Save the current document content to a file
static void save_document_to_file(const char *filename) {
    FILE *f = fopen(filename, "w");
    if (!f) return;
    pthread_mutex_lock(&global_doc->lock);
    chunk *cur = global_doc->head;
    while (cur) {
        fprintf(f, "%s", cur->text);
        cur = cur->next;
    }
    pthread_mutex_unlock(&global_doc->lock);
    fclose(f);
}

// Signal handler to respond to client connection requests
static void sig_handler(int sig, siginfo_t *info, void *ctx) {
    printf("[server] ENTER sig_handler: received signal %d from pid %d\n", sig, info->si_pid);
    fflush(stdout);
    if (sig == SIGNAL_CLIENT_REQUEST) {
        ClientArgs *cargs = malloc(sizeof(ClientArgs));
        cargs->client_pid = info->si_pid;

        pthread_t tid;
        if (pthread_create(&tid, NULL, handle_client, cargs) != 0) {
            free(cargs);
        } else {
            pthread_detach(tid);
            pthread_mutex_lock(&client_lock);
            client_count++;
            pthread_mutex_unlock(&client_lock);
        }
    }
}

// Monitors stdin for admin command "QUIT"
static void *stdin_monitor_thread(void *arg) {
    char chunk[128];
    while (fgets(chunk, sizeof(chunk), stdin)) {
        chunk[strcspn(chunk, "\n")] = '\0';

        if (strcmp(chunk, "QUIT") == 0) {
            pthread_mutex_lock(&client_lock);
            int count = client_count;
            pthread_mutex_unlock(&client_lock);

            if (count > 0) {
                printf("QUIT rejected, %d clients still connected.\n", count);
            } else {
                printf("Shutting down server...\n");
                save_document_to_file("doc.md");
                markdown_free(global_doc);
                exit(EXIT_SUCCESS);
            }

        } else if (strcmp(chunk, "DOC?") == 0) {
            pthread_mutex_lock(&global_doc->lock);
            char *flat = markdown_flatten(global_doc);
            printf("Document (v%" PRIu64 "):\n%s\n", global_doc->version, flat);
            free(flat);
            pthread_mutex_unlock(&global_doc->lock);

        } else if (strcmp(chunk, "LOG?") == 0) {
            pthread_mutex_lock(&log_lock);
            if (log_count == 0) {
                printf("(no commands logged)\n");
            } else {
                for (int i = 0; i < log_count; i++) {
                    printf("[%s] %s -> %s\n",
                        command_log[i].user,
                        command_log[i].raw_command,
                        command_log[i].result);
                }
            }
            pthread_mutex_unlock(&log_lock);
        }
    }
    return NULL;
}

// Logs executed client command and result
static void record_log(const char *user, const char *cmd, const char *result) {
    pthread_mutex_lock(&log_lock);
    if (log_count < MAX_LOG) {
        strncpy(command_log[log_count].user, user, MAX_USERNAME);
        strncpy(command_log[log_count].raw_command, cmd, 256);
        strncpy(command_log[log_count].result,   result, 64);
        log_count++;
        pending_log_count++;
    }
    pthread_mutex_unlock(&log_lock);
}

// Sends ACK signal to client to confirm connection
void *notify_client(void *arg) {
    pid_t pid = *(pid_t *)arg;
    usleep(10000);  // 10ms delay to ensure client is ready
    int r = kill(pid, SIGNAL_CLIENT_ACK);
    printf("[notify_client] sent SIGNAL_CLIENT_ACK to %d: %s\n", pid, (r == 0 ? "ok" : strerror(errno)));
    fflush(stdout);
    free(arg);
    return NULL;
}

// Main client handling thread
static void *handle_client(void *arg) {
    ClientArgs *cargs = (ClientArgs *)arg;
    pid_t pid = cargs->client_pid;
    char fifo_c2s[FIFO_NAME_LEN], fifo_s2c[FIFO_NAME_LEN];

    // Setup named pipes
    snprintf(fifo_c2s, sizeof(fifo_c2s), "FIFO_C2S_%d", pid);
    snprintf(fifo_s2c, sizeof(fifo_s2c), "FIFO_S2C_%d", pid);
    unlink(fifo_c2s);
    unlink(fifo_s2c);
    if (mkfifo(fifo_c2s, 0666) < 0) goto cleanup_args;
    if (mkfifo(fifo_s2c, 0666) < 0) { unlink(fifo_c2s); goto cleanup_args; }

    // Notify client
    pid_t *pid_copy = malloc(sizeof(pid_t));
    *pid_copy = pid;
    pthread_t notify_thread;
    pthread_create(&notify_thread, NULL, notify_client, pid_copy);
    pthread_detach(notify_thread);

    int fd_read  = open(fifo_c2s, O_RDONLY);
    int fd_write = open(fifo_s2c, O_WRONLY);
    if (fd_read < 0 || fd_write < 0) goto cleanup_fifos;

    // Read username
    char username[MAX_USERNAME];
    ssize_t r = read(fd_read, username, sizeof(username)-1);
    if (r <= 0) goto cleanup_fds;
    username[r] = '\0';
    username[strcspn(username, "\n")] = '\0';

    // Role check from roles.txt
    FILE *rf = fopen("roles.txt", "r");
    if (!rf) goto cleanup_fds;
    char line[128], role[16] = "none";
    while (fgets(line, sizeof(line), rf)) {
        char u[64], rl[16];
        if (sscanf(line, "%63s %15s", u, rl) == 2 && strcmp(u, username) == 0) {
            strncpy(role, rl, sizeof(role)-1);
            break;
        }
    }
    fclose(rf);

    // Reject if role not authorized
    if (strcmp(role, "write") != 0 && strcmp(role, "read") != 0) {
        dprintf(fd_write, "Reject UNAUTHORISED.\n");
        sleep(1);
        goto cleanup_fds;
    }

    // Begin handshake: send role, version, and full document
    pthread_mutex_lock(&client_output_lock);
    pthread_mutex_lock(&global_doc->lock);
    char *text = markdown_flatten(global_doc);
    size_t len = strlen(text);
    uint64_t curr_version = global_doc->version;
    pthread_mutex_unlock(&global_doc->lock);

    dprintf(fd_write, "%s\n%llu\n%u\n", role, (unsigned long long)curr_version, (unsigned)len);
    write(fd_write, text, len);
    free(text);


    // Register client for version updates
    client_outputs[client_output_count].pid = pid;
    client_outputs[client_output_count].fd_write = fd_write;
    client_output_count++;
    pthread_mutex_unlock(&client_output_lock);

    // Client command loop
    char buf[512];
    while (1) {
        ssize_t n = read(fd_read, buf, sizeof(buf)-1);
        if (n <= 0) break;
        buf[n] = '\0';
        buf[strcspn(buf, "\n")] = '\0';

        if (strcmp(buf, "DISCONNECT") == 0) {
            kill(pid, SIGTERM);
            break;
        }

        char original[512];
        strncpy(original, buf, sizeof(original));

        char *op = strtok(buf, " ");
        if (!op) continue;

        // Authorization check
        bool write_op = strcmp(op, "INSERT")==0 || strcmp(op, "DEL")==0 || strcmp(op, "HEADING")==0 ||
                        strcmp(op, "BOLD")==0 || strcmp(op, "ITALIC")==0 || strcmp(op, "BLOCKQUOTE")==0 ||
                        strcmp(op, "CODE")==0 || strcmp(op, "HORIZONTAL_RULE")==0 || strcmp(op, "LINK")==0 ||
                        strcmp(op, "ORDERED_LIST")==0 || strcmp(op, "UNORDERED_LIST")==0 || strcmp(op, "NEWLINE")==0;
        if (write_op && strcmp(role, "write") != 0) {
            dprintf(fd_write, "Reject UNAUTHORISED;\n");
            record_log(username, original, "Reject UNAUTHORISED;");
            continue;
        }

        // Command execution
        int ret = -1;
        if (strcmp(op, "INSERT") == 0) {
            size_t pos = atoi(strtok(NULL, " "));
            char *text = strtok(NULL, "");
            ret = markdown_insert(global_doc, global_doc->version, pos, text);
        } else if (strcmp(op, "DEL") == 0) {
            size_t pos = atoi(strtok(NULL, " "));
            size_t l   = atoi(strtok(NULL, " "));
            ret = markdown_delete(global_doc, global_doc->version, pos, l);
        } else if (strcmp(op, "HEADING") == 0) {
            int lvl = atoi(strtok(NULL, " "));
            size_t pos = atoi(strtok(NULL, " "));
            ret = markdown_heading(global_doc, global_doc->version, lvl, pos);
        } else if (strcmp(op, "BOLD") == 0) {
            size_t s = atoi(strtok(NULL, " "));
            size_t e = atoi(strtok(NULL, " "));
            ret = markdown_bold(global_doc, global_doc->version, s, e);
        } else if (strcmp(op, "ITALIC") == 0) {
            size_t s = atoi(strtok(NULL, " "));
            size_t e = atoi(strtok(NULL, " "));
            ret = markdown_italic(global_doc, global_doc->version, s, e);
        } else if (strcmp(op, "BLOCKQUOTE") == 0) {
            size_t p = atoi(strtok(NULL, " "));
            ret = markdown_blockquote(global_doc, global_doc->version, p);
        } else if (strcmp(op, "CODE") == 0) {
            size_t s = atoi(strtok(NULL, " "));
            size_t e = atoi(strtok(NULL, " "));
            ret = markdown_code(global_doc, global_doc->version, s, e);
        } else if (strcmp(op, "HORIZONTAL_RULE") == 0) {
            size_t p = atoi(strtok(NULL, " "));
            ret = markdown_horizontal_rule(global_doc, global_doc->version, p);
        } else if (strcmp(op, "LINK") == 0) {
            size_t s = atoi(strtok(NULL, " "));
            size_t e = atoi(strtok(NULL, " "));
            char *url = strtok(NULL, "");
            ret = markdown_link(global_doc, global_doc->version, s, e, url);
        } else if (strcmp(op, "ORDERED_LIST") == 0) {
            size_t p = atoi(strtok(NULL, " "));
            ret = markdown_ordered_list(global_doc, global_doc->version, p);
        } else if (strcmp(op, "UNORDERED_LIST") == 0) {
            size_t p = atoi(strtok(NULL, " "));
            ret = markdown_unordered_list(global_doc, global_doc->version, p);
        } else if (strcmp(op, "NEWLINE") == 0) {
            size_t p = atoi(strtok(NULL, " "));
            ret = markdown_newline(global_doc, global_doc->version, p);
        }

        if (ret == 0) {
            dprintf(fd_write, "SUCCESS;\n");
            record_log(username, original, "SUCCESS;");
        } else {
            dprintf(fd_write, "Reject INVALID_PARAMETERS;\n");
            record_log(username, original, "Reject INVALID_PARAMETERS;");
        }
    }

cleanup_fds:
    close(fd_read);
    close(fd_write);
cleanup_fifos:
    unlink(fifo_c2s);
    unlink(fifo_s2c);
    pthread_mutex_lock(&client_lock);
    client_count--;
    pthread_mutex_unlock(&client_lock);
cleanup_args:
    free(cargs);
    return NULL;
}

// Broadcasts document version updates to all connected clients
static void *version_broadcast_loop(void *arg) {
    while (1) {
        usleep(time_interval_ms * 1000);
        if (pending_log_count == 0) {
            continue;
        }
        markdown_increment_version(global_doc);

        pthread_mutex_lock(&global_doc->lock);
        char *flat = markdown_flatten(global_doc);
        size_t len = strlen(flat);
        uint64_t v = global_doc->version;
        pthread_mutex_unlock(&global_doc->lock);

        pthread_mutex_lock(&client_output_lock);
        for (int i = 0; i < client_output_count; ++i) {
            int fd = client_outputs[i].fd_write;
            dprintf(fd, "VERSION %" PRIu64 "\nDOC %zu\n", v, len);
            write(fd, flat, len);
            dprintf(fd, "\nEND\n");
        }
        pthread_mutex_unlock(&client_output_lock);
        free(flat);
        pending_log_count = 0;
    }
    return NULL;
}

// Main function: setup, register signal handler, start threads
int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <TIME_INTERVAL(ms)>\n", argv[0]);
        return EXIT_FAILURE;
    }

    time_interval_ms = atoi(argv[1]);
    if (time_interval_ms <= 0) {
        fprintf(stderr, "Invalid TIME_INTERVAL\n");
        return EXIT_FAILURE;
    }

    global_doc = markdown_init();
    if (!global_doc) {
        fprintf(stderr, "Failed to initialize document.\n");
        return EXIT_FAILURE;
    }

    printf("Server PID: %d\n", getpid());

    struct sigaction sa = {0};
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = sig_handler;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGNAL_CLIENT_REQUEST, &sa, NULL) == -1) {
        perror("sigaction");
        return EXIT_FAILURE;
    } else {
        printf("[server] Registered signal handler for %d\n", SIGNAL_CLIENT_REQUEST);
    }

    pthread_t stdin_thread;
    pthread_create(&stdin_thread, NULL, stdin_monitor_thread, NULL);
    pthread_detach(stdin_thread);

    pthread_t version_thread;
    pthread_create(&version_thread, NULL, version_broadcast_loop, NULL);
    pthread_detach(version_thread);

    while (1) pause();
    return EXIT_SUCCESS;
}
