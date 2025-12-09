#ifndef DOCUMENT_H
#define DOCUMENT_H

/**
 * This file is the header for all document-related data structures.
 * You will be tested on the functions declared in markdown.h.
 *
 * You are allowed and encouraged to define helper structures and functions here.
 * Do NOT change the name of the `document` struct.
 */

#include <stdint.h>
#include <pthread.h>

/**
 * Represents a single chunk of text in the document.
 * Chunks are organized as a singly linked list.
 */
typedef struct chunk {
    char *text;             // Text content of the chunk
    struct chunk *next;     // Pointer to the next chunk
} chunk;

/**
 * Represents a single pending editing operation.
 * These are stored and applied during a version increment.
 */
typedef struct edit_op {
    char *command;          // Raw command string (e.g., "INSERT 5 hello")
    struct edit_op *next;   // Next operation in the pending list
} edit_op;

/**
 * Main structure representing a collaborative document.
 * It holds the document content, version number, mutex for concurrency,
 * and a list of pending edit operations.
 */
typedef struct document {
    chunk *head;                // Head of the linked list of chunks
    uint64_t version;           // Current version number of the document
    pthread_mutex_t lock;       // Mutex lock to protect concurrent access
    edit_op *pending_ops;       // Linked list of pending operations
} document;

#endif
