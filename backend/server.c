#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <ctype.h>

#define SERVER_PORT 2384
#define MAX_REQUEST_SIZE 65536
#define MAX_DOC_SIZE 65536
#define MAX_USER_NAME 64
#define MAX_COLOR 16
#define MAX_ACTION 16
#define MAX_TEXT_CHUNK 4096
#define UPDATE_HISTORY 128


typedef struct {
    unsigned int version;
    size_t position;
    size_t length;
    char action[MAX_ACTION];
    char user[MAX_USER_NAME];
    char color[MAX_COLOR];
    char text[MAX_TEXT_CHUNK];
    char content[MAX_DOC_SIZE];
} UpdateEntry;

typedef struct {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    size_t doc_len;
    unsigned int version;
    unsigned long update_count;
    char document[MAX_DOC_SIZE];
    UpdateEntry updates[UPDATE_HISTORY];
    int initialized;
} SharedState;

typedef enum {
    EDIT_INSERT,
    EDIT_DELETE
} EditType;

typedef struct {
    SharedState *state;
    EditType type;
    size_t position;
    size_t length;
    char text[MAX_TEXT_CHUNK];
    char user[MAX_USER_NAME];
    char color[MAX_COLOR];
    int status;
    char message[128];
} EditTask;

static SharedState *g_state = NULL;

static void cleanup(void) {
    if (g_state && g_state != MAP_FAILED) {
        munmap(g_state, sizeof(SharedState));
        g_state = NULL;
    }
}

static void signal_handler(int signo) {
    (void)signo;
    exit(0);
}

static void url_decode(const char *src, char *dest, size_t dest_size) {
    size_t i = 0;
    size_t j = 0;
    while (src[i] != '\0' && j + 1 < dest_size) {
        if (src[i] == '%' && isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = {src[i + 1], src[i + 2], '\0'};
            dest[j++] = (char)strtol(hex, NULL, 16);
            i += 3;
        } else if (src[i] == '+') {
            dest[j++] = ' ';
            i++;
        } else {
            dest[j++] = src[i++];
        }
    }
    dest[j] = '\0';
}

static int get_param(const char *body, const char *key, char *dest, size_t dest_size) {
    size_t key_len = strlen(key);
    const char *cursor = body;
    while (cursor && *cursor) {
        const char *amp = strchr(cursor, '&');
        size_t token_len = amp ? (size_t)(amp - cursor) : strlen(cursor);
        if (token_len >= key_len + 1 && strncmp(cursor, key, key_len) == 0 && cursor[key_len] == '=') {
            size_t value_len = token_len - key_len - 1;
            size_t src_len = value_len < MAX_TEXT_CHUNK ? value_len : MAX_TEXT_CHUNK - 1;
            char buffer[MAX_TEXT_CHUNK];
            memcpy(buffer, cursor + key_len + 1, src_len);
            buffer[src_len] = '\0';
            url_decode(buffer, dest, dest_size);
            return 1;
        }
        if (!amp) {
            break;
        }
        cursor = amp + 1;
    }
    return 0;
}

static void json_escape(const char *src, char *dest, size_t dest_size) {
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dest_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\"' || c == '\\') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = (char)c;
        } else if (c == '\b') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = 'b';
        } else if (c == '\f') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = 'f';
        } else if (c == '\n') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = 'n';
        } else if (c == '\r') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = 'r';
        } else if (c == '\t') {
            if (j + 2 >= dest_size) break;
            dest[j++] = '\\';
            dest[j++] = 't';
        } else if (c < 0x20) {
            if (j + 6 >= dest_size) break;
            snprintf(dest + j, dest_size - j, "\\u%04x", c);
            j += 6;
        } else {
            dest[j++] = (char)c;
        }
    }
    dest[j] = '\0';
}

static void send_http_response(int fd, int status, const char *status_text, const char *content_type, const char *body) {
    size_t body_len = body ? strlen(body) : 0;
    char header[512];
    int header_len = snprintf(header, sizeof(header),
                              "HTTP/1.1 %d %s\r\n"
                              "Content-Type: %s\r\n"
                              "Content-Length: %zu\r\n"
                              "Access-Control-Allow-Origin: *\r\n"
                              "Access-Control-Allow-Headers: Content-Type\r\n"
                              "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
                              "Connection: close\r\n"
                              "\r\n",
                              status, status_text, content_type, body_len);
    if (header_len < 0) {
        return;
    }
    send(fd, header, (size_t)header_len, 0);
    if (body && body_len > 0) {
        send(fd, body, body_len, 0);
    }
}

static void handle_options(int fd) {
    send_http_response(fd, 204, "No Content", "text/plain", "");
}

static void send_bad_request(int fd, const char *message) {
    char escaped[256];
    json_escape(message, escaped, sizeof(escaped));
    char body[512];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", escaped);
    send_http_response(fd, 400, "Bad Request", "application/json", body);
}

static void send_not_found(int fd) {
    send_http_response(fd, 404, "Not Found", "application/json", "{\"error\":\"Not found\"}");
}

static void send_internal_error(int fd, const char *message) {
    char escaped[256];
    json_escape(message, escaped, sizeof(escaped));
    char body[512];
    snprintf(body, sizeof(body), "{\"error\":\"%s\"}", escaped);
    send_http_response(fd, 500, "Internal Server Error", "application/json", body);
}

static void *perform_edit(void *arg) {
    EditTask *task = (EditTask *)arg;
    SharedState *state = task->state;

    if (pthread_mutex_lock(&state->mutex) != 0) {
        task->status = -1;
        snprintf(task->message, sizeof(task->message), "Failed to lock document mutex.");
        return NULL;
    }

    if (task->type == EDIT_INSERT) {
        size_t text_len = strnlen(task->text, MAX_TEXT_CHUNK);
        if (task->position > state->doc_len) {
            task->position = state->doc_len;
        }
        if (state->doc_len + text_len >= MAX_DOC_SIZE) {
            task->status = -1;
            snprintf(task->message, sizeof(task->message), "Document exceeds maximum size.");
            pthread_mutex_unlock(&state->mutex);
            return NULL;
        }
        memmove(state->document + task->position + text_len,
                state->document + task->position,
                state->doc_len - task->position + 1);
        memcpy(state->document + task->position, task->text, text_len);
        state->doc_len += text_len;

        UpdateEntry *entry = &state->updates[state->update_count % UPDATE_HISTORY];
        memset(entry, 0, sizeof(*entry));
        entry->version = ++state->version;
        entry->position = task->position;
        entry->length = text_len;
        strncpy(entry->action, "insert", sizeof(entry->action) - 1);
        strncpy(entry->user, task->user, sizeof(entry->user) - 1);
        strncpy(entry->color, task->color, sizeof(entry->color) - 1);
        strncpy(entry->text, task->text, sizeof(entry->text) - 1);
        memcpy(entry->content, state->document, state->doc_len + 1);
        state->update_count++;
    } else {
        if (task->position >= state->doc_len) {
            task->status = -1;
            snprintf(task->message, sizeof(task->message), "Position out of range.");
            pthread_mutex_unlock(&state->mutex);
            return NULL;
        }
        size_t max_length = state->doc_len - task->position;
        size_t actual_length = task->length > max_length ? max_length : task->length;
        char removed[MAX_TEXT_CHUNK];
        size_t copy_length = actual_length < sizeof(removed) - 1 ? actual_length : sizeof(removed) - 1;
        memcpy(removed, state->document + task->position, copy_length);
        removed[copy_length] = '\0';

        memmove(state->document + task->position,
                state->document + task->position + actual_length,
                state->doc_len - task->position - actual_length + 1);
        state->doc_len -= actual_length;

        UpdateEntry *entry = &state->updates[state->update_count % UPDATE_HISTORY];
        memset(entry, 0, sizeof(*entry));
        entry->version = ++state->version;
        entry->position = task->position;
        entry->length = actual_length;
        strncpy(entry->action, "delete", sizeof(entry->action) - 1);
        strncpy(entry->user, task->user, sizeof(entry->user) - 1);
        strncpy(entry->color, task->color, sizeof(entry->color) - 1);
        strncpy(entry->text, removed, sizeof(entry->text) - 1);
        memcpy(entry->content, state->document, state->doc_len + 1);
        state->update_count++;
    }

    task->status = 0;
    pthread_cond_broadcast(&state->cond);
    pthread_mutex_unlock(&state->mutex);
    return NULL;
}

static void handle_document_get(int fd) {
    if (pthread_mutex_lock(&g_state->mutex) != 0) {
        send_internal_error(fd, "Failed to lock document mutex.");
        return;
    }
    char escaped[MAX_DOC_SIZE * 2];
    json_escape(g_state->document, escaped, sizeof(escaped));
    unsigned int version = g_state->version;
    pthread_mutex_unlock(&g_state->mutex);

    char body[MAX_DOC_SIZE * 2 + 128];
    snprintf(body, sizeof(body), "{\"version\":%u,\"content\":\"%s\"}", version, escaped);
    send_http_response(fd, 200, "OK", "application/json", body);
}

static void handle_health(int fd) {
    send_http_response(fd, 200, "OK", "application/json", "{\"status\":\"ok\"}");
}

static void handle_edit_post(int fd, const char *body) {
    EditTask task;
    memset(&task, 0, sizeof(task));
    task.state = g_state;

    char type[MAX_ACTION];
    if (!get_param(body, "type", type, sizeof(type))) {
        send_bad_request(fd, "Missing type parameter.");
        return;
    }
    if (strcmp(type, "insert") == 0) {
        task.type = EDIT_INSERT;
    } else if (strcmp(type, "delete") == 0) {
        task.type = EDIT_DELETE;
    } else {
        send_bad_request(fd, "Unsupported edit type.");
        return;
    }

    char position_buffer[32];
    if (!get_param(body, "position", position_buffer, sizeof(position_buffer))) {
        send_bad_request(fd, "Missing position parameter.");
        return;
    }
    task.position = (size_t)strtoul(position_buffer, NULL, 10);

    if (task.type == EDIT_DELETE) {
        char length_buffer[32];
        if (!get_param(body, "length", length_buffer, sizeof(length_buffer))) {
            send_bad_request(fd, "Missing length parameter.");
            return;
        }
        task.length = (size_t)strtoul(length_buffer, NULL, 10);
    } else {
        if (!get_param(body, "text", task.text, sizeof(task.text))) {
            send_bad_request(fd, "Missing text parameter for insert.");
            return;
        }
    }

    if (!get_param(body, "user", task.user, sizeof(task.user))) {
        strncpy(task.user, "Anonymous", sizeof(task.user) - 1);
    }
    if (!get_param(body, "color", task.color, sizeof(task.color))) {
        strncpy(task.color, "#333333", sizeof(task.color) - 1);
    }

    pthread_t thread;
    if (pthread_create(&thread, NULL, perform_edit, &task) != 0) {
        send_internal_error(fd, "Failed to create edit thread.");
        return;
    }
    pthread_join(thread, NULL);

    if (task.status != 0) {
        send_bad_request(fd, task.message);
        return;
    }

    char body_json[256];
    snprintf(body_json, sizeof(body_json), "{\"status\":\"ok\",\"version\":%u}", g_state->version);
    send_http_response(fd, 200, "OK", "application/json", body_json);
}

static void handle_stream(int fd) {
    char entry_msg[64];
    int entry_len = snprintf(entry_msg, sizeof(entry_msg), "[stream] entering handler (fd=%d)\n", fd);
    if (entry_len > 0) {
        ssize_t wrote = write(STDOUT_FILENO, entry_msg, (size_t)entry_len);
        if (wrote < 0) {
            char err_msg[128];
            int err_len = snprintf(err_msg, sizeof(err_msg), "[stream] log write failed: %s\n", strerror(errno));
            if (err_len > 0) {
                write(STDERR_FILENO, err_msg, (size_t)err_len);
            }
        }
    }
    fprintf(stdout, "[stream] entering handler\n");
    fflush(stdout);
    int nosig = 1;
#ifdef SO_NOSIGPIPE
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
#endif

    int header_len = dprintf(fd,
                             "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/event-stream\r\n"
                             "Cache-Control: no-cache\r\n"
                             "Connection: keep-alive\r\n"
                             "Access-Control-Allow-Origin: *\r\n"
                             "\r\n");
    if (header_len < 0) {
        fprintf(stderr, "[stream] header write error: %s\n", strerror(errno));
        return;
    }
    fprintf(stdout, "[stream] connection established\n");
    fflush(stdout);

    unsigned long last_seen = 0;
    unsigned long current_count = 0;
    unsigned int current_version = 0;
    char *content_snapshot = calloc(MAX_DOC_SIZE, sizeof(char));
    if (!content_snapshot) {
        fprintf(stderr, "[stream] failed to allocate snapshot buffer\n");
        return;
    }

    if (pthread_mutex_lock(&g_state->mutex) == 0) {
        current_count = g_state->update_count;
        current_version = g_state->version;
        memcpy(content_snapshot, g_state->document, g_state->doc_len + 1);
        pthread_mutex_unlock(&g_state->mutex);
    } else {
        fprintf(stderr, "[stream] initial mutex lock failed: %s\n", strerror(errno));
        free(content_snapshot);
        return;
    }

    char *escaped_content = calloc(MAX_DOC_SIZE * 2, sizeof(char));
    if (!escaped_content) {
        fprintf(stderr, "[stream] failed to allocate escaped content buffer\n");
        free(content_snapshot);
        return;
    }
    json_escape(content_snapshot, escaped_content, MAX_DOC_SIZE * 2);
    char init_event[MAX_DOC_SIZE * 2 + 128];
    int init_len = snprintf(init_event, sizeof(init_event),
                            "data: {\"version\":%u,\"action\":\"snapshot\",\"position\":0,"
                            "\"length\":0,\"user\":\"system\",\"color\":\"#64748b\",\"text\":\"\","
                            "\"content\":\"%s\"}\n\n",
                            current_version, escaped_content);
    if (init_len > 0) {
        if (write(fd, init_event, (size_t)init_len) < 0) {
            fprintf(stderr, "[stream] snapshot write error: %s\n", strerror(errno));
            free(content_snapshot);
            free(escaped_content);
            return;
        }
    }
    last_seen = current_count;
    free(content_snapshot);
    free(escaped_content);
    content_snapshot = NULL;
    escaped_content = NULL;

    int idle_ticks = 0;
    while (1) {
        usleep(100000);

        UpdateEntry *local_updates = NULL;
        size_t to_send = 0;

        if (pthread_mutex_lock(&g_state->mutex) != 0) {
            fprintf(stderr, "[stream] mutex lock failed: %s\n", strerror(errno));
            free(content_snapshot);
            free(escaped_content);
            return;
        }
        current_count = g_state->update_count;
        if (current_count != last_seen) {
            unsigned long start = last_seen + 1;
            if (current_count >= UPDATE_HISTORY && current_count - last_seen > UPDATE_HISTORY) {
                start = current_count - UPDATE_HISTORY + 1;
            }
            size_t max_updates = (size_t)(current_count - start + 1);
            if (max_updates > UPDATE_HISTORY) {
                max_updates = UPDATE_HISTORY;
            }
            local_updates = malloc(max_updates * sizeof(UpdateEntry));
            if (!local_updates) {
                fprintf(stderr, "[stream] failed to allocate updates buffer\n");
                pthread_mutex_unlock(&g_state->mutex);
                free(content_snapshot);
                free(escaped_content);
                return;
            }
            for (unsigned long idx = start; idx <= current_count && to_send < max_updates; ++idx) {
                UpdateEntry *entry = &g_state->updates[(idx - 1) % UPDATE_HISTORY];
                local_updates[to_send++] = *entry;
            }
            last_seen = current_count;
            idle_ticks = 0;
        }
        pthread_mutex_unlock(&g_state->mutex);

        if (to_send > 0) {
            size_t escaped_text_size = MAX_TEXT_CHUNK * 2;
            size_t escaped_content_size = MAX_DOC_SIZE * 2;
            size_t escaped_user_size = MAX_USER_NAME * 2;
            size_t event_size = MAX_DOC_SIZE * 2 + MAX_TEXT_CHUNK * 2 + 256;
            char *escaped_text = malloc(escaped_text_size);
            char *escaped_content_event = malloc(escaped_content_size);
            char *escaped_user = malloc(escaped_user_size);
            char *event = malloc(event_size);
            if (!escaped_text || !escaped_content_event || !escaped_user || !event) {
                fprintf(stderr, "[stream] failed to allocate event buffers\n");
                free(escaped_text);
                free(escaped_content_event);
                free(escaped_user);
                free(event);
                free(local_updates);
                free(content_snapshot);
                free(escaped_content);
                return;
            }

            for (size_t i = 0; i < to_send; ++i) {
                json_escape(local_updates[i].text, escaped_text, escaped_text_size);
                json_escape(local_updates[i].content, escaped_content_event, escaped_content_size);
                json_escape(local_updates[i].user, escaped_user, escaped_user_size);

                int len = snprintf(event, event_size,
                                   "data: {\"version\":%u,\"action\":\"%s\",\"position\":%zu,"
                                   "\"length\":%zu,\"user\":\"%s\",\"color\":\"%s\",\"text\":\"%s\","
                                   "\"content\":\"%s\"}\n\n",
                                   local_updates[i].version,
                                   local_updates[i].action,
                                   local_updates[i].position,
                                   local_updates[i].length,
                                   escaped_user,
                                   local_updates[i].color,
                                   escaped_text,
                                   escaped_content_event);
                if (len < 0) {
                    continue;
                }
                if (write(fd, event, (size_t)len) < 0) {
                    fprintf(stderr, "[stream] update write error: %s\n", strerror(errno));
                    free(escaped_text);
                    free(escaped_content_event);
                    free(escaped_user);
                    free(event);
                    free(local_updates);
                    free(content_snapshot);
                    free(escaped_content);
                    return;
                }
            }
            free(escaped_text);
            free(escaped_content_event);
            free(escaped_user);
            free(event);
            free(local_updates);
        } else {
            free(local_updates);
            idle_ticks++;
            if (idle_ticks >= 50) {
                const char heartbeat[] = ": keep-alive\n\n";
                if (write(fd, heartbeat, sizeof(heartbeat) - 1) < 0) {
                    fprintf(stderr, "[stream] heartbeat write error: %s\n", strerror(errno));
                    free(content_snapshot);
                    free(escaped_content);
                    return;
                }
                idle_ticks = 0;
            }
        }
    }

    free(content_snapshot);
    free(escaped_content);
}

static int parse_request_line(const char *request, char *method, size_t method_size, char *path, size_t path_size) {
    const char *space = strchr(request, ' ');
    if (!space) return -1;
    size_t method_len = (size_t)(space - request);
    if (method_len >= method_size) return -1;
    memcpy(method, request, method_len);
    method[method_len] = '\0';

    const char *path_start = space + 1;
    const char *path_end = strchr(path_start, ' ');
    if (!path_end) return -1;
    size_t path_len = (size_t)(path_end - path_start);
    if (path_len >= path_size) return -1;
    memcpy(path, path_start, path_len);
    path[path_len] = '\0';
    return 0;
}

static ssize_t read_full_request(int fd, char *buffer, size_t buffer_size, size_t *header_len) {
    ssize_t total = 0;
    ssize_t n;
    size_t header_end = 0;
    while (total < (ssize_t)(buffer_size - 1)) {
        n = recv(fd, buffer + total, buffer_size - 1 - (size_t)total, 0);
        if (n <= 0) {
            if (n == 0) {
                fprintf(stderr, "[client] recv returned 0 (peer closed)\n");
            } else {
                fprintf(stderr, "[client] recv error: %s\n", strerror(errno));
            }
            return -1;
        }
        total += n;
        buffer[total] = '\0';
        char *pos = strstr(buffer, "\r\n\r\n");
        if (pos != NULL) {
            header_end = (size_t)(pos - buffer) + 4;
            break;
        }
    }
    if (header_end == 0) {
        return -1;
    }
    *header_len = header_end;
    return total;
}

static size_t parse_content_length(const char *headers) {
    const char *needle = "Content-Length";
    size_t needle_len = strlen(needle);
    const char *line = headers;
    while (*line) {
        const char *next = strstr(line, "\r\n");
        size_t line_len = next ? (size_t)(next - line) : strlen(line);
        if (line_len >= needle_len + 1 && strncasecmp(line, needle, needle_len) == 0 && line[needle_len] == ':') {
            const char *value = line + needle_len + 1;
            while (*value == ' ') {
                value++;
            }
            return (size_t)strtoul(value, NULL, 10);
        }
        if (!next) {
            break;
        }
        line = next + 2;
    }
    return 0;
}

static void handle_client(int fd) {
    char buffer[MAX_REQUEST_SIZE];
    size_t header_len = 0;
    ssize_t total = read_full_request(fd, buffer, sizeof(buffer), &header_len);
    if (total < 0) {
        fprintf(stderr, "[client] failed to read request\n");
        send_internal_error(fd, "Failed to read request.");
        return;
    }

    char method[8];
    char path[256];
    if (parse_request_line(buffer, method, sizeof(method), path, sizeof(path)) != 0) {
        fprintf(stderr, "[client] malformed request line: %.*s\n", (int)strcspn(buffer, "\r\n"), buffer);
        send_bad_request(fd, "Malformed request line.");
        return;
    }

    size_t content_length = parse_content_length(buffer);
    size_t body_len = (size_t)total - header_len;

    while (body_len < content_length && (size_t)total < sizeof(buffer) - 1) {
        ssize_t n = recv(fd, buffer + total, sizeof(buffer) - 1 - (size_t)total, 0);
        if (n <= 0) {
            break;
        }
        total += n;
        body_len += (size_t)n;
    }
    buffer[total] = '\0';

    char *body = buffer + header_len;
    if (body_len < content_length) {
        fprintf(stderr, "[client] body_len (%zu) < content_length (%zu)\n", body_len, content_length);
        send_bad_request(fd, "Incomplete request body.");
        return;
    }

    char *query = strchr(path, '?');
    if (query) {
        *query = '\0';
    }

    fprintf(stdout, "[client] %s %s\n", method, path);
    fflush(stdout);

    if (strcmp(method, "OPTIONS") == 0) {
        handle_options(fd);
    } else if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/document") == 0) {
            handle_document_get(fd);
        } else if (strcmp(path, "/stream") == 0) {
            fprintf(stdout, "[client] routing to stream handler\n");
            fflush(stdout);
            handle_stream(fd);
        } else if (strcmp(path, "/health") == 0) {
            handle_health(fd);
        } else {
            send_not_found(fd);
        }
    } else if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/edit") == 0) {
            handle_edit_post(fd, body);
        } else {
            send_not_found(fd);
        }
    } else {
        send_http_response(fd, 405, "Method Not Allowed", "application/json", "{\"error\":\"Method not allowed\"}");
    }
}

static void initialize_shared_state(void) {
    int flags = MAP_SHARED;
#ifdef MAP_ANONYMOUS
    flags |= MAP_ANONYMOUS;
#elif defined(MAP_ANON)
    flags |= MAP_ANON;
#else
#error "Anonymous shared memory not available on this platform."
#endif

    g_state = mmap(NULL, sizeof(SharedState), PROT_READ | PROT_WRITE, flags, -1, 0);
    if (g_state == MAP_FAILED) {
        perror("mmap");
        exit(EXIT_FAILURE);
    }
    memset(g_state, 0, sizeof(SharedState));

    if (pthread_mutex_init(&g_state->mutex, NULL) != 0) {
        perror("pthread_mutex_init");
        exit(EXIT_FAILURE);
    }

    if (pthread_cond_init(&g_state->cond, NULL) != 0) {
        perror("pthread_cond_init");
        exit(EXIT_FAILURE);
    }

    g_state->doc_len = 0;
    g_state->document[0] = '\0';
    g_state->version = 0;
    g_state->update_count = 0;
    g_state->initialized = 1;
}

static void *client_thread_main(void *arg) {
    int fd = *(int *)arg;
    free(arg);
    handle_client(fd);
    close(fd);
    return NULL;
}

int main(void) {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    fprintf(stdout, "[init] starting server main\n");
    fflush(stdout);
    atexit(cleanup);
    fprintf(stdout, "[init] calling initialize_shared_state\n");
    fflush(stdout);
    initialize_shared_state();
    fprintf(stdout, "[init] shared state ready\n");
    fflush(stdout);

    const char *db_url = getenv("DATABASE_URL");
    if (db_url && *db_url) {
        fprintf(stdout, "[info] DATABASE_URL=%s\n", db_url);
    }

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        exit(EXIT_FAILURE);
    }

    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt");
        exit(EXIT_FAILURE);
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(SERVER_PORT);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        exit(EXIT_FAILURE);
    }

    if (listen(server_fd, 16) < 0) {
        perror("listen");
        exit(EXIT_FAILURE);
    }

    printf("[info] Server listening on port %d\n", SERVER_PORT);
    fflush(stdout);

    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            break;
        }

        int *fd_ptr = malloc(sizeof(int));
        if (!fd_ptr) {
            perror("malloc");
            close(client_fd);
            continue;
        }
        *fd_ptr = client_fd;
        pthread_t client_thread;
        if (pthread_create(&client_thread, NULL, client_thread_main, fd_ptr) != 0) {
            perror("pthread_create");
            close(client_fd);
            free(fd_ptr);
            continue;
        }
        pthread_detach(client_thread);
    }

    close(server_fd);
    return 0;
}
