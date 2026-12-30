/**
 * Handles one client connection: read the request, forward it to the origin
 * server, relay the response. Runs on a worker thread.
 */
#define _GNU_SOURCE

#include "http_proxy.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "http_request.h"
#include "net_io.h"
#include "proc_status.h"

#define BUFFER_SIZE 8192              // relay buffer
#define INITIAL_REQUEST_SIZE 1024     // request buffer starts here and doubles
#define MAX_REQUEST_SIZE (64 * 1024)  // header block larger than this gets 431
#define STATUS_PATH "/proxy-status"   // served by the proxy itself, not forwarded

// After an error response, how long to keep discarding what the client is
// still sending (see discard_unread_input).
#define DISCARD_MS 2000

/// @brief How relaying the request body ended.
enum body_result {
    BODY_SENT,
    BODY_CLIENT_TIMEOUT,  // the client went quiet, or was far too slow
    BODY_CLIENT_GONE,     // the client disconnected partway through
    BODY_TARGET_FAILED    // the target stopped accepting the body
};

static bool status_page_enabled = false;  // fixed before threads start

static void handle_client_request(int client_socket);
static char* receive_client_request(int client_socket, size_t* out_len, int* http_error);
static bool is_status_request(const char* buffer);
static void send_status_page(int client_socket);
static void proxy_request(int client_socket, const struct http_request* req);
static bool forward_request(int target_socket, const struct http_request* req);
static enum body_result relay_request_body(int client_socket, int target_socket,
                                           const struct http_request* req);
static bool forward_response(int target_socket, int client_socket);
static void send_error_response(int client_socket, int code);
static void discard_unread_input(int client_socket);

void http_proxy_enable_status_page(bool enabled) {
    status_page_enabled = enabled;
}

void handle_client_request_thread(void* arg) {
    int client_socket = *((int*)arg);
    free(arg);
    handle_client_request(client_socket);
    close(client_socket);  // closed on every path, success or failure
}

void http_proxy_reject_overloaded(int client_socket) {
    static const char response[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Content-Type: text/plain\r\n"
        "Content-Length: 24\r\n"
        "Retry-After: 1\r\n"
        "Connection: close\r\n"
        "\r\n"
        "503 Service Unavailable\n";
    // Best effort: waiting here would let one client stall every other.
    if (send(client_socket, response, sizeof(response) - 1, MSG_NOSIGNAL | MSG_DONTWAIT) > 0) {
        shutdown(client_socket, SHUT_WR);
        char buffer[BUFFER_SIZE];
        (void)recv(client_socket, buffer, sizeof(buffer), MSG_DONTWAIT);
    }
    close(client_socket);
}

/// @brief The main logic for one request. The caller closes client_socket.
static void handle_client_request(int client_socket) {
    size_t len;
    int http_error = 0;
    char* buffer = receive_client_request(client_socket, &len, &http_error);
    if (buffer == NULL) {
        if (http_error != 0) {
            send_error_response(client_socket, http_error);
        }
        return;
    }

    if (is_status_request(buffer)) {
        if (status_page_enabled) {
            send_status_page(client_socket);
        } else {
            send_error_response(client_socket, 403);
        }
    } else {
        struct http_request req;
        http_error = parse_http_request(buffer, len, &req);
        if (http_error != 0) {
            fprintf(stderr, "Rejected a request with status %d\n", http_error);
            send_error_response(client_socket, http_error);
        } else {
            proxy_request(client_socket, &req);
        }
    }
    free(buffer);  // req points into buffer, so free it last
}

/// @brief Connects to the origin and relays the request and its response.
static void proxy_request(int client_socket, const struct http_request* req) {
    bool timed_out = false;
    int target_socket = io_connect(req->host, req->port, deadline_start(), &timed_out);
    if (target_socket < 0) {
        send_error_response(client_socket, timed_out ? 504 : 502);
        return;
    }

    enum body_result body_result = BODY_TARGET_FAILED;
    if (forward_request(target_socket, req)) {
        body_result = relay_request_body(client_socket, target_socket, req);
    }

    if (body_result == BODY_CLIENT_TIMEOUT) {
        send_error_response(client_socket, 408);
    } else if (body_result == BODY_CLIENT_GONE) {
        fprintf(stderr, "Client disconnected before sending its whole request\n");
    } else if (forward_response(target_socket, client_socket)) {
        // Tried even after BODY_TARGET_FAILED: a target that rejects a body
        // early (e.g. 413) may have sent its response before closing.
        printf("Request completed: %s http://%s%s\n", req->method, req->authority, req->path);
    }
    close(target_socket);
}

/**
 * @brief Reads from the client until the end of the HTTP headers
 * ("\r\n\r\n") or EOF. A single recv() may return only part of the
 * request. The deadline covers all of it and is never extended, so sending
 * the headers a byte at a time doesn't buy any time.
 *
 * The buffer starts small and doubles with realloc(3) as needed, up to
 * MAX_REQUEST_SIZE (ch 4: realloc may move the block, so the result goes
 * into a temporary; assigning it straight to buffer would leak the old
 * block if realloc failed).
 *
 * @param out_len set to the number of bytes read
 * @param http_error set to the status code to answer with, if any
 * @return a malloc'd, NUL-terminated buffer the caller frees, or NULL
 */
static char* receive_client_request(int client_socket, size_t* out_len, int* http_error) {
    deadline_t deadline = deadline_start();
    size_t cap = INITIAL_REQUEST_SIZE;
    size_t total = 0;
    char* buffer = malloc(cap);
    if (buffer == NULL) {
        *http_error = 500;
        return NULL;
    }

    for (;;) {
        if (total == cap - 1) {  // full: room only for the NUL
            if (cap >= MAX_REQUEST_SIZE) {
                *http_error = 431;
                break;
            }
            char* bigger = realloc(buffer, cap * 2);
            if (bigger == NULL) {
                *http_error = 500;
                break;
            }
            buffer = bigger;
            cap *= 2;
        }

        ssize_t n = io_recv(client_socket, buffer + total, cap - 1 - total, deadline);
        if (n < 0) {
            if (errno == ETIMEDOUT) {
                fprintf(stderr, "Client did not send its headers in time\n");
                *http_error = 408;
            } else {
                perror("Failed to receive data from client");
            }
            break;
        }

        // Only the new bytes (plus 3 before them, in case "\r\n\r\n" was
        // split across two reads) need searching. memmem, unlike strstr,
        // isn't stopped by a NUL byte.
        size_t search_from = total >= 3 ? total - 3 : 0;
        total += (size_t)n;
        bool complete = memmem(buffer + search_from, total - search_from, "\r\n\r\n", 4) != NULL;
        if (complete || (n == 0 && total > 0)) {
            buffer[total] = '\0';
            *out_len = total;
            return buffer;
        }
        if (n == 0) {
            fprintf(stderr, "Client sent no data\n");
            break;
        }
    }
    free(buffer);
    return NULL;
}

/// @brief True for "GET /proxy-status", sent straight to the proxy (an
/// origin-form URL) rather than through it (an absolute http:// URL).
static bool is_status_request(const char* buffer) {
    const char prefix[] = "GET " STATUS_PATH;
    size_t n = sizeof(prefix) - 1;
    return strncmp(buffer, prefix, n) == 0 && (buffer[n] == ' ' || buffer[n] == '?');
}

/// @brief Serves the proxy's own status page (see proc_status.c).
static void send_status_page(int client_socket) {
    size_t body_len;
    char* body = build_status_page(&body_len);
    if (body == NULL) {
        send_error_response(client_socket, 500);
        return;
    }

    char header[256];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: text/plain; charset=utf-8\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     body_len);
    deadline_t deadline = deadline_start();
    if (io_send_all(client_socket, header, (size_t)n, deadline) &&
        io_send_all(client_socket, body, body_len, deadline)) {
        printf("Served %s\n", STATUS_PATH);
    }
    free(body);
}

/// @brief Sends the rewritten request line and headers to the target.
static bool forward_request(int target_socket, const struct http_request* req) {
    size_t len;
    char* head = build_origin_request(req, &len);
    if (head == NULL) {
        perror("build_origin_request");
        return false;
    }
    bool sent = io_send_all(target_socket, head, len, deadline_start());
    if (!sent) {
        perror("Send to target server failed");
    }
    free(head);
    return sent;
}

/**
 * @brief Relays exactly content_length body bytes from the client to the
 * target: first what arrived along with the headers, then the rest as it
 * comes in, so a body of any size needs only a fixed buffer.
 */
static enum body_result relay_request_body(int client_socket, int target_socket,
                                           const struct http_request* req) {
    unsigned long long remaining = req->content_length;
    deadline_t deadline = deadline_start();

    // Skipped when the client already started sending without waiting.
    if (req->expect_continue && remaining > 0 && req->body_len == 0) {
        static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!io_send_all(client_socket, interim, sizeof(interim) - 1, deadline)) {
            return BODY_CLIENT_GONE;
        }
    }

    size_t buffered = req->body_len < remaining ? req->body_len : (size_t)remaining;
    if (!io_send_all(target_socket, req->body, buffered, deadline)) {
        perror("Send to target server failed");
        return BODY_TARGET_FAILED;
    }
    remaining -= buffered;

    char buffer[BUFFER_SIZE];
    while (remaining > 0) {
        size_t want = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        ssize_t n = io_recv(client_socket, buffer, want, deadline);
        if (n == 0) {
            return BODY_CLIENT_GONE;
        }
        if (n < 0) {
            return errno == ETIMEDOUT ? BODY_CLIENT_TIMEOUT : BODY_CLIENT_GONE;
        }
        deadline = deadline_extend(deadline, (size_t)n);
        if (!io_send_all(target_socket, buffer, (size_t)n, deadline)) {
            perror("Send to target server failed");
            return BODY_TARGET_FAILED;
        }
        remaining -= (unsigned long long)n;
    }
    return BODY_SENT;
}

/**
 * @brief Relays the target's response to the client until the target
 * closes the connection. If the target sends nothing at all, the client
 * gets a 504 (too slow) or 502 (closed or failed). Once part of the
 * response has been relayed a status line can't be sent any more, so the
 * connection is just closed.
 * @return true if the whole response was relayed
 */
static bool forward_response(int target_socket, int client_socket) {
    char buffer[BUFFER_SIZE];
    bool relayed = false;
    deadline_t deadline = deadline_start();

    for (;;) {
        ssize_t n = io_recv(target_socket, buffer, sizeof(buffer), deadline);
        if (n == 0 && relayed) {
            return true;
        }
        if (n <= 0) {
            bool timed_out = n < 0 && errno == ETIMEDOUT;
            fprintf(stderr, "Target server %s\n",
                    timed_out ? "was too slow; giving up"
                    : n == 0  ? "closed the connection without responding"
                              : "connection failed");
            if (!relayed) {
                send_error_response(client_socket, timed_out ? 504 : 502);
            }
            return false;
        }
        deadline = deadline_extend(deadline, (size_t)n);
        if (!io_send_all(client_socket, buffer, (size_t)n, deadline)) {
            perror("Error sending data to client");
            return false;
        }
        relayed = true;
    }
}

/// @brief Sends a small error response, so the client sees why its request
/// failed instead of an empty reply.
static void send_error_response(int client_socket, int code) {
    static const struct {
        int code;
        const char* reason;
        const char* detail;
    } errors[] = {
        {400, "Bad Request", "The proxy expects a valid request for an absolute http:// URL."},
        {403, "Forbidden", "The status page is off while the proxy accepts remote clients."},
        {408, "Request Timeout", "The client did not finish sending its request in time."},
        {414, "URI Too Long", "The request URL exceeds the proxy's limit."},
        {417, "Expectation Failed", "The only expectation supported is 100-continue."},
        {431, "Request Header Fields Too Large", "The request headers exceed the proxy's limit."},
        {501, "Not Implemented", "The proxy does not support Transfer-Encoding on requests."},
        {502, "Bad Gateway", "The target server could not be reached or did not respond."},
        {504, "Gateway Timeout", "The target server did not respond in time."},
        {505, "HTTP Version Not Supported", "The proxy speaks HTTP/1.0 and HTTP/1.1."},
    };
    const char* reason = "Internal Server Error";
    const char* detail = "The proxy ran into a problem.";
    bool known = false;
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        if (errors[i].code == code) {
            reason = errors[i].reason;
            detail = errors[i].detail;
            known = true;
        }
    }
    if (!known) {
        code = 500;
    }

    char body[256];
    int body_len = snprintf(body, sizeof(body), "%d %s\n%s\n", code, reason, detail);
    char response[512];
    int n = snprintf(response, sizeof(response),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: text/plain\r\n"
                     "Content-Length: %d\r\n"
                     "Connection: close\r\n"
                     "\r\n"
                     "%s",
                     code, reason, body_len, body);
    if (io_send_all(client_socket, response, (size_t)n, deadline_after_ms(DISCARD_MS))) {
        discard_unread_input(client_socket);
    }
}

/**
 * @brief Reads and drops what the client is still sending, for at most
 * DISCARD_MS. Closing a socket with unread input makes the kernel send a
 * reset, which can destroy the error response before the client reads it.
 */
static void discard_unread_input(int client_socket) {
    shutdown(client_socket, SHUT_WR);  // tells the client the response is complete
    deadline_t deadline = deadline_after_ms(DISCARD_MS);
    char buffer[BUFFER_SIZE];
    while (io_recv(client_socket, buffer, sizeof(buffer), deadline) > 0) {
    }
}
