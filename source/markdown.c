#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <ctype.h>
#include "markdown.h"
#include "document.h"

#define MAX_DOC_SIZE 4096

// Used to track offset changes during version increments
size_t offset_shift = 0;

int markdown_code(document *doc, uint64_t version, size_t start, size_t end);

// Replaces the entire content of the document with a new single chunk
static void rebuild_document(document *doc, const char *content) {
    chunk *cur = doc->head;
    while (cur) {
        chunk *next = cur->next;
        free(cur->text);
        free(cur);
        cur = next;
    }
    doc->head = NULL;

    if (!content || *content == '\0') return;

    chunk *new_chunk = malloc(sizeof(chunk));
    if (!new_chunk) return;
    new_chunk->text = strdup(content);
    new_chunk->next = NULL;
    doc->head = new_chunk;
}

// Applies inline markdown formatting (e.g., **bold**, *italic*, etc.)
static int apply_formatting(document *doc, uint64_t version, size_t start, size_t end,
                            const char *open_tag, const char *close_tag) {
    if (!doc || !open_tag || !close_tag || start >= end) return -1;

    //pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    char *flat = markdown_flatten(doc);
    if (!flat) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    size_t flat_len = strlen(flat);
    if (end > flat_len) {
        free(flat);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    size_t new_len = flat_len + strlen(open_tag) + strlen(close_tag) + 1;
    char *formatted = malloc(new_len);
    if (!formatted) {
        free(flat);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    snprintf(formatted, new_len, "%.*s%s%.*s%s%s",
             (int)start, flat,
             open_tag,
             (int)(end - start), flat + start,
             close_tag,
             flat + end);

    rebuild_document(doc, formatted);

    free(flat);
    free(formatted);
    //pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Creates and initializes an empty document
document *markdown_init(void) {
    document *doc = malloc(sizeof(document));
    if (!doc) return NULL;
    doc->head = NULL;
    doc->version = 0;
    doc->pending_ops = NULL;
    pthread_mutex_init(&doc->lock, NULL);
    return doc;
}

// Frees memory associated with a document and its chunks
void markdown_free(document *doc) {
    if (!doc) return;

    pthread_mutex_lock(&doc->lock);
    chunk *current = doc->head;
    while (current) {
        chunk *next = current->next;
        free(current->text);
        free(current);
        current = next;
    }
    pthread_mutex_unlock(&doc->lock);
    pthread_mutex_destroy(&doc->lock);
    free(doc);
}

// Internal function to insert text into the document at the specified position
static int markdown_insert_internal(document *doc, size_t pos, const char *text) {
    if (!doc || !text) return -1;
    if (doc->head == NULL) {
        chunk *new_chunk = malloc(sizeof(chunk));
        if (!new_chunk) return -1;
        new_chunk->text = strdup(text);
        new_chunk->next = NULL;
        doc->head = new_chunk;
        return 0;
    }
    size_t offset = 0;
    chunk *cur = doc->head;
    chunk *prev = NULL;
    while (cur) {
        size_t len = strlen(cur->text);
        if (offset + len >= pos) {
            size_t insert_pos = pos - offset;
            char *new_text = malloc(len + strlen(text) + 1);
            if (!new_text) return -1;
            strncpy(new_text, cur->text, insert_pos);
            new_text[insert_pos] = '\0';
            strcat(new_text, text);
            strcat(new_text, cur->text + insert_pos);
            free(cur->text);
            cur->text = new_text;
            return 0;
        }
        offset += len + 1;
        prev = cur;
        cur = cur->next;
    }
    chunk *new_chunk = malloc(sizeof(chunk));
    if (!new_chunk) return -1;
    new_chunk->text = strdup(text);
    new_chunk->next = NULL;
    if (prev) {
        prev->next = new_chunk;
    } else {
        doc->head = new_chunk;
    }
    return 0;
}

// Logs an insert operation to be committed later
int markdown_insert(document *doc, uint64_t version, size_t pos, const char *content) {
    if (!doc || !content) return -1;

    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "INSERT %zu %s", pos, content);

    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    op->next = NULL;

    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }

    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Concatenates all chunks into a single string representation of the document
char *markdown_flatten(const document *doc) {
    if (!doc) return NULL;
    char *buf = malloc(MAX_DOC_SIZE);
    if (!buf) return NULL;
    buf[0] = '\0';

    chunk *cur = doc->head;
    while (cur) {
        strncat(buf, cur->text, MAX_DOC_SIZE - strlen(buf) - 1);
        cur = cur->next;
    }
    return buf;
}

// Prints the document to the given output stream
void markdown_print(const document *doc, FILE *stream) {
    if (!doc || !stream) return;
    pthread_mutex_lock(&doc->lock);
    chunk *cur = doc->head;
    while (cur) {
        fprintf(stream, "%s", cur->text);
        cur = cur->next;
    }
    pthread_mutex_unlock(&doc->lock);
}

// Adds a code span (`...`) to the selected range
int markdown_code(document *doc, uint64_t version, size_t start, size_t end) {
    return apply_formatting(doc, version, start, end, "`", "`");
}

// Logs a delete operation to be committed later
int markdown_delete(document *doc, uint64_t version, size_t pos, size_t len) {
    if (!doc) return -1;

    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }

    char buf[256];
    snprintf(buf, sizeof(buf), "DEL %zu %zu", pos, len);
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->command = strdup(buf);
    op->next = NULL;

    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }

    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Internal function to delete a range of characters from the document
int markdown_delete_internal(document *doc, size_t pos, size_t len) {
    if (!doc || len == 0) return -1;

    size_t offset = 0;
    chunk *current = doc->head;
    chunk *prev = NULL;

    while (current) {
        size_t chunk_len = strlen(current->text);
        if (offset + chunk_len >= pos) {
            size_t del_pos = pos - offset;
            if (del_pos > chunk_len) return -1;

            size_t actual_len = len;
            if (del_pos + len > chunk_len) {
                actual_len = chunk_len - del_pos;
            }

            memmove(current->text + del_pos,
                    current->text + del_pos + actual_len,
                    chunk_len - del_pos - actual_len + 1);

            if (strlen(current->text) == 0) {
                if (prev) {
                    prev->next = current->next;
                } else {
                    doc->head = current->next;
                }
                free(current->text);
                free(current);
            }

            return 0;
        }
        offset += chunk_len + 1;
        prev = current;
        current = current->next;
    }

    return -1;
}

// Logs bold formatting (**...**) to be applied later
int markdown_bold(document *doc, uint64_t version, size_t start, size_t end) {
    if (!doc || start >= end) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "BOLD %zu %zu", start, end);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Logs italic formatting (*...*) to be applied later
int markdown_italic(document *doc, uint64_t version, size_t start, size_t end) {
    if (!doc || start >= end) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "ITALIC %zu %zu", start, end);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Logs a newline character insertion
int markdown_newline(document *doc, uint64_t version, size_t pos) {
    if (!doc) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "NEWLINE %zu", pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Internal logic to insert a newline at the specified position
int markdown_newline_internal(document *doc, size_t pos) {
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t flat_len = strlen(flat);
    if (pos > flat_len) {
        free(flat);
        return -1;
    }
    char *new_content = malloc(flat_len + 2);
    if (!new_content) {
        free(flat);
        return -1;
    }
    snprintf(new_content, flat_len + 2, "%.*s\n%s", (int)pos, flat, flat + pos);
    rebuild_document(doc, new_content);
    free(flat);
    free(new_content);
    return 0;
}

// Logs a heading (e.g., "# Title") to be applied at the given position
int markdown_heading(document *doc, uint64_t version, int level, size_t pos) {
    if (!doc || level < 1 || level > 3) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "HEADING %d %zu", level, pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies heading formatting inline
int markdown_heading_internal(document *doc, int level, size_t pos) {
    if (level < 1 || level > 3) return -1;
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t len = strlen(flat);
    if (pos > len) { free(flat); return -1; }

    const char *prefix = (level == 1) ? "# " : (level == 2) ? "## " : "### ";
    int need_pre = (pos > 0 && flat[pos - 1] != '\n');
    size_t prefix_len = strlen(prefix);

    char *out = malloc(len + prefix_len + (need_pre ? 1 : 0) + 1);
    if (!out) { free(flat); return -1; }

    char *p = out;
    memcpy(p, flat, pos); p += pos;
    if (need_pre) *p++ = '\n';
    memcpy(p, prefix, prefix_len); p += prefix_len;
    memcpy(p, flat + pos, len - pos); p += len - pos;
    *p = '\0';

    rebuild_document(doc, out);
    free(flat);
    free(out);
    return 0;
}

// Logs a blockquote prefix (> ...)
int markdown_blockquote(document *doc, uint64_t version, size_t pos) {
    if (!doc) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "BLOCKQUOTE %zu", pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies blockquote formatting inline
int markdown_blockquote_internal(document *doc, size_t pos) {
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t len = strlen(flat);
    if (pos > len) { free(flat); return -1; }

    int need_pre = (pos > 0 && flat[pos - 1] != '\n');
    const char *prefix = "> ";
    size_t prefix_len = strlen(prefix);

    char *out = malloc(len + prefix_len + (need_pre ? 1 : 0) + 1);
    if (!out) { free(flat); return -1; }

    char *p = out;
    memcpy(p, flat, pos); p += pos;
    if (need_pre) *p++ = '\n';
    memcpy(p, prefix, prefix_len); p += prefix_len;
    memcpy(p, flat + pos, len - pos); p += len - pos;
    *p = '\0';

    rebuild_document(doc, out);
    free(flat);
    free(out);
    return 0;
}

// Logs an ordered list prefix (1., 2., etc.)
int markdown_ordered_list(document *doc, uint64_t version, size_t pos) {
    if (!doc) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "ORDERED_LIST %zu", pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies ordered list formatting inline
int markdown_ordered_list_internal(document *doc, size_t pos) {
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t len = strlen(flat);
    if (pos > len) { free(flat); return -1; }

    int chunk_start = 0;
    for (size_t i = 0; i < pos; ++i)
        if (flat[i] == '\n') chunk_start = i + 1;

    int list_num = 1;
    for (int scan = chunk_start - 2; scan >= 0; --scan) {
        if (scan == 0 || flat[scan - 1] == '\n') {
            int num = 0, i = scan;
            while (isdigit(flat[i])) num = num * 10 + (flat[i++] - '0');
            if (flat[i] == '.' && flat[i + 1] == ' ') {
                list_num = num + 1;
                break;
            }
        }
    }

    char prefix[16];
    snprintf(prefix, sizeof(prefix), "%d. ", list_num);
    int need_pre = (chunk_start > 0 && flat[chunk_start - 1] != '\n');
    size_t prefix_len = strlen(prefix);

    char *out = malloc(len + prefix_len + (need_pre ? 1 : 0) + 1);
    if (!out) { free(flat); return -1; }

    char *p = out;
    memcpy(p, flat, chunk_start); p += chunk_start;
    if (need_pre) *p++ = '\n';
    memcpy(p, prefix, prefix_len); p += prefix_len;
    memcpy(p, flat + chunk_start, len - chunk_start); p += len - chunk_start;
    *p = '\0';

    rebuild_document(doc, out);
    free(flat);
    free(out);
    return 0;
}

// Logs an unordered list prefix (- ...)
int markdown_unordered_list(document *doc, uint64_t version, size_t pos) {
    if (!doc) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "UNORDERED_LIST %zu", pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies unordered list formatting inline
int markdown_unordered_list_internal(document *doc, size_t pos) {
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t len = strlen(flat);
    if (pos > len) { free(flat); return -1; }

    int need_pre = (pos > 0 && flat[pos - 1] != '\n');
    const char *prefix = "- ";
    size_t prefix_len = strlen(prefix);

    size_t out_len = len + (need_pre ? 1 : 0) + prefix_len + 1;
    char *out = malloc(out_len);
    if (!out) { free(flat); return -1; }

    char *p = out;
    memcpy(p, flat, pos); p += pos;
    if (need_pre) *p++ = '\n';
    memcpy(p, prefix, prefix_len); p += prefix_len;
    memcpy(p, flat + pos, len - pos); p += len - pos;
    *p = '\0';

    rebuild_document(doc, out);
    free(flat);
    free(out);
    return 0;
}

// Logs a horizontal rule (---)
int markdown_horizontal_rule(document *doc, uint64_t version, size_t pos) {
    if (!doc) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "HORIZONTAL_RULE %zu", pos);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies a horizontal rule inline
int markdown_horizontal_rule_internal(document *doc, size_t pos) {
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t len = strlen(flat);
    if (pos > len) { free(flat); return -1; }

    int need_pre = (pos > 0 && flat[pos - 1] != '\n');
    int need_post = (pos == len || flat[pos] != '\n');

    const char *hr = "---";
    size_t hr_len = strlen(hr);
    size_t out_len = len + hr_len + (need_pre ? 1 : 0) + (need_post ? 1 : 0) + 1;

    char *out = malloc(out_len);
    if (!out) { free(flat); return -1; }

    char *p = out;
    memcpy(p, flat, pos); p += pos;
    if (need_pre) *p++ = '\n';
    memcpy(p, hr, hr_len); p += hr_len;
    if (need_post) *p++ = '\n';
    memcpy(p, flat + pos, len - pos); p += len - pos;
    *p = '\0';

    rebuild_document(doc, out);
    free(flat);
    free(out);
    return 0;
}

// Logs a markdown link insertion ([text](url))
int markdown_link(document *doc, uint64_t version, size_t start, size_t end, const char *url) {
    if (!doc || !url || end <= start) return -1;
    pthread_mutex_lock(&doc->lock);
    if (doc->version != version) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    edit_op *op = malloc(sizeof(edit_op));
    if (!op) {
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    char buf[512];
    snprintf(buf, sizeof(buf), "LINK %zu %zu %s", start, end, url);
    op->command = strdup(buf);
    if (!op->command) {
        free(op);
        pthread_mutex_unlock(&doc->lock);
        return -1;
    }
    op->next = NULL;
    if (!doc->pending_ops) {
        doc->pending_ops = op;
    } else {
        edit_op *cur = doc->pending_ops;
        while (cur->next) cur = cur->next;
        cur->next = op;
    }
    pthread_mutex_unlock(&doc->lock);
    return 0;
}

// Applies markdown link formatting inline
int markdown_link_internal(document *doc, size_t start, size_t end, const char *url) {
    if (!doc || !url || end <= start) return -1;
    char *flat = markdown_flatten(doc);
    if (!flat) return -1;
    size_t flat_len = strlen(flat);
    if (end > flat_len) {
        free(flat);
        return -1;
    }
    size_t new_len = flat_len + strlen(url) + 10;
    char *formatted = malloc(new_len);
    if (!formatted) {
        free(flat);
        return -1;
    }
    snprintf(formatted, new_len, "%.*s[%.*s](%s)%s",
             (int)start, flat, (int)(end - start), flat + start,
             url, flat + end);
    rebuild_document(doc, formatted);
    free(flat);
    free(formatted);
    return 0;
}

// Commits and applies all pending operations, incrementing the document version
void markdown_increment_version(document *doc) {
    offset_shift = 0;
    pthread_mutex_lock(&doc->lock);
    size_t del_starts[128], del_lens[128];
    int del_count = 0;
    edit_op *cur = doc->pending_ops;
    while (cur) {
        char *copy = strdup(cur->command);
        if (!copy) {
            cur = cur->next;
            continue;
        }
        char *cmd = strtok(copy, " ");
        if (cmd) {
            if (strcmp(cmd, "INSERT") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    for (int i = 0; i < del_count; ++i) {
                        size_t start = del_starts[i], end = start + del_lens[i];
                        if (pos >= start && pos < end) {
                            pos = start;
                            break;
                        }
                    }
                    char *command = cur->command;
                    char *after_cmd = command + strlen("INSERT ");
                    after_cmd += strlen(pos_str);
                    if (*after_cmd == ' ') after_cmd++;
                    markdown_insert_internal(doc, pos, after_cmd);
                }
            } else if (strcmp(cmd, "DEL") == 0) {
                char *pos_str = strtok(NULL, " ");
                char *len_str = strtok(NULL, " ");
                if (pos_str && len_str) {
                    size_t pos = atoi(pos_str);
                    size_t len = atoi(len_str);
                    del_starts[del_count] = pos;
                    del_lens[del_count] = len;
                    del_count++;
                    markdown_delete_internal(doc, pos, len);
                }
            } else if (strcmp(cmd, "BOLD") == 0) {
                char *start_str = strtok(NULL, " ");
                char *end_str = strtok(NULL, " ");
                if (start_str && end_str) {
                    size_t start = atoi(start_str);
                    size_t end = atoi(end_str);
                    apply_formatting(doc, doc->version, start, end, "**", "**");
                }
            } else if (strcmp(cmd, "ITALIC") == 0) {
                char *start_str = strtok(NULL, " ");
                char *end_str = strtok(NULL, " ");
                if (start_str && end_str) {
                    size_t start = atoi(start_str);
                    size_t end = atoi(end_str);
                    apply_formatting(doc, doc->version, start, end, "*", "*");
                }
            } else if (strcmp(cmd, "NEWLINE") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    pos += offset_shift;
                    char *base = markdown_flatten(doc);
                    size_t len = strlen(base);
                    if (pos <= len) {
                        char *new_text = malloc(len + 3);
                        if (new_text) {
                            snprintf(new_text, len + 3, "%.*s\n%s", (int)pos, base, base + pos);
                            rebuild_document(doc, new_text);
                            offset_shift += 1; 
                            free(new_text);
                            free(base);
                            base = markdown_flatten(doc);
                            free(base);
                        }
                    } else {
                        free(base);
                    }
                }
            } else if (strcmp(cmd, "HEADING") == 0) {
                char *level_str = strtok(NULL, " ");
                char *pos_str = strtok(NULL, " ");
                if (level_str && pos_str) {
                    int level = atoi(level_str);
                    size_t pos = atoi(pos_str);
                    markdown_heading_internal(doc, level, pos);
                    char prefix[5];
                    snprintf(prefix, sizeof(prefix), "%.*s ", level, "###");
                    offset_shift += strlen(prefix);

                }
            } else if (strcmp(cmd, "BLOCKQUOTE") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    markdown_blockquote_internal(doc, pos);
                }
            } else if (strcmp(cmd, "ORDERED_LIST") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    markdown_ordered_list_internal(doc, pos);
                }
            } else if (strcmp(cmd, "UNORDERED_LIST") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    pos += offset_shift;

                    char *before = markdown_flatten(doc);
                    size_t before_len = strlen(before);
                    free(before);

                    markdown_unordered_list_internal(doc, pos);

                    char *after = markdown_flatten(doc);
                    size_t after_len = strlen(after);
                    offset_shift += (after_len - before_len);
                    free(after);
                }
            } else if (strcmp(cmd, "HORIZONTAL_RULE") == 0) {
                char *pos_str = strtok(NULL, " ");
                if (pos_str) {
                    size_t pos = atoi(pos_str);
                    markdown_horizontal_rule_internal(doc, pos);
                }
            } else if (strcmp(cmd, "LINK") == 0) {
                char *start_str = strtok(NULL, " ");
                char *end_str = strtok(NULL, " ");
                char *url = strtok(NULL, "");
                if (start_str && end_str && url) {
                    size_t start = atoi(start_str);
                    size_t end = atoi(end_str);
                    markdown_link_internal(doc, start, end, url);
                }
            }
        }
        free(copy);
        edit_op *next = cur->next;
        free(cur->command);
        free(cur);
        cur = next;
    }
    doc->pending_ops = NULL;
    doc->version++;
    pthread_mutex_unlock(&doc->lock);
}