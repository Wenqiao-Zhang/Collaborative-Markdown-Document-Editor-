#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>

// Constants
#define MAX_LINE 1024
#define MAX_LOCAL_LOG 1024

// Global variables
static FILE *fr_reader = NULL;                      // Duplicate stream for broadcast reader thread
static char *local_doc = NULL;                      // Latest version of the document
static uint64_t local_version = 0;                  // Latest version number
static char *local_log[MAX_LOCAL_LOG];              // Log of updates received
static int local_log_count = 0;                     // Number of log entries

// Thread function to continuously read document broadcast updates
void *reader_func(void *arg) {
    char line[MAX_LINE];
    char *pending_doc = NULL;
    int in_version_block = 0;

    while (fgets(line, sizeof(line), fr_reader)) {
        if (strncmp(line, "VERSION", 7) == 0) {
            // Start of a versioned update
            in_version_block = 1;
            local_version = strtoull(line + 8, NULL, 10);
            if (local_log_count < MAX_LOCAL_LOG)
                local_log[local_log_count++] = strdup(line);
        } else if (strncmp(line, "DOC ", 4) == 0 && in_version_block) {
            // Receive document content
            size_t new_len = strtoull(line + 4, NULL, 10);
            free(pending_doc);
            pending_doc = malloc(new_len + 1);
            if (!pending_doc) continue;
            size_t got = fread(pending_doc, 1, new_len, fr_reader);
            pending_doc[got] = '\0';
            if (local_log_count < MAX_LOCAL_LOG)
                local_log[local_log_count++] = strdup("[DOC BROADCAST RECEIVED]\n");
        } else if (strncmp(line, "END", 3) == 0 && in_version_block) {
            // End of broadcast block: commit document
            in_version_block = 0;
            free(local_doc);
            local_doc = pending_doc;
            pending_doc = NULL;
            if (local_log_count < MAX_LOCAL_LOG)
                local_log[local_log_count++] = strdup("END\n");
        } else {
            // Log other intermediate lines (if inside broadcast)
            if (in_version_block && local_log_count < MAX_LOCAL_LOG)
                local_log[local_log_count++] = strdup(line);
        }
    }

    free(pending_doc);
    return NULL;
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <server_pid> <username>\n", argv[0]);
        return EXIT_FAILURE;
    }

    // Parse server PID and username
    pid_t server_pid = atoi(argv[1]);
    const char *username = argv[2];
    pid_t client_pid = getpid();

    // Block SIGRTMIN+1 so we can wait for it explicitly via sigwait
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGRTMIN + 1);
    pthread_sigmask(SIG_BLOCK, &mask, NULL);

    // Send connection request signal to server
    if (kill(server_pid, SIGRTMIN) < 0) {
        perror("kill");
        return EXIT_FAILURE;
    }

    // Wait for acknowledgement signal from server
    int sig;
    if (sigwait(&mask, &sig) != 0 || sig != SIGRTMIN + 1) {
        fprintf(stderr, "Failed to receive SIGRTMIN+1\n");
        return EXIT_FAILURE;
    }

    // Prepare FIFO names based on client PID
    char fifo_c2s[64], fifo_s2c[64];
    snprintf(fifo_c2s, sizeof(fifo_c2s), "FIFO_C2S_%d", client_pid);
    snprintf(fifo_s2c, sizeof(fifo_s2c), "FIFO_S2C_%d", client_pid);

    // Open write FIFO (client -> server)
    int fd_write = open(fifo_c2s, O_WRONLY);
    if (fd_write < 0) {
        perror("open write FIFO");
        return EXIT_FAILURE;
    }

    // Open read FIFO (server -> client)
    int fd_read = open(fifo_s2c, O_RDONLY);
    if (fd_read < 0) {
        perror("open read FIFO");
        close(fd_write);
        return EXIT_FAILURE;
    }

    // Convert read FD to FILE* for easier line handling
    FILE *fr = fdopen(fd_read, "r");
    if (!fr) {
        perror("fdopen");
        close(fd_write);
        close(fd_read);
        return EXIT_FAILURE;
    }

    // Send username to server
    dprintf(fd_write, "%s\n", username);

    // Receive handshake: role
    char line[MAX_LINE];
    if (!fgets(line, sizeof(line), fr)) {
        fprintf(stderr, "Handshake failed: no role\n");
        fclose(fr);
        close(fd_write);
        return EXIT_FAILURE;
    }
    line[strcspn(line, "\n")] = '\0';
    char role_line[MAX_LINE];
    strncpy(role_line, line, sizeof(role_line));
    role_line[sizeof(role_line) - 1] = '\0';
    printf("[client] Role: %s\n", role_line);

    // Receive version and document length
    if (!fgets(line, sizeof(line), fr)) {
        fprintf(stderr, "Handshake failed: no version\n");
        fclose(fr);
        close(fd_write);
        return EXIT_FAILURE;
    }

    if (!fgets(line, sizeof(line), fr)) {
        fprintf(stderr, "Handshake failed: no length\n");
        fclose(fr);
        close(fd_write);
        return EXIT_FAILURE;
    }

    // Read and discard initial full document content
    size_t len = strtoull(line, NULL, 10);
    char *skip_doc = malloc(len + 1);
    if (!skip_doc) {
        fclose(fr);
        close(fd_write);
        return EXIT_FAILURE;
    }
    size_t got = fread(skip_doc, 1, len, fr);
    skip_doc[got] = '\0';
    free(skip_doc);

    // Duplicate stream for broadcast reading
    int fd_read_dup = dup(fileno(fr));
    fr_reader = fdopen(fd_read_dup, "r");

    // Start thread to listen to document broadcast updates
    pthread_t reader;
    pthread_create(&reader, NULL, reader_func, NULL);

    // Main input loop for user commands
    char cmd[256];
    while (1) {
        printf("> ");
        fflush(stdout);
        if (!fgets(cmd, sizeof(cmd), stdin)) {
            break;
        }
        cmd[strcspn(cmd, "\n")] = '\0';

        if (strcmp(cmd, "DISCONNECT") == 0) {
            // Notify server and exit loop
            dprintf(fd_write, "%s\n", cmd);
            break;
        } else if (strcmp(cmd, "PERM?") == 0) {
            // Show current role
            printf("Your role: %s\n", role_line);
        } else if (strcmp(cmd, "DOC?") == 0) {
            // Show latest version of the document
            if (local_doc) {
                printf("Document (v%" PRIu64 "):\n%s\n[END]\n", local_version, local_doc);
            } else {
                printf("Document not available\n[END]\n");
            }
        } else if (strcmp(cmd, "LOG?") == 0) {
            // Print local log of received updates
            for (int i = 0; i < local_log_count; i++) {
                printf("%s", local_log[i]);
            }
            printf("[END]\n");
        } else {
            // Send any other command to server
            dprintf(fd_write, "%s\n", cmd);
        }
    }

    // Clean up
    pthread_cancel(reader);
    pthread_join(reader, NULL);
    for (int i = 0; i < local_log_count; i++) {
        free(local_log[i]);
    }
    free(local_doc);
    fclose(fr);
    fclose(fr_reader);
    close(fd_write);
    return EXIT_SUCCESS;
}
