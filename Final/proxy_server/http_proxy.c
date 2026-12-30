#define _GNU_SOURCE

#include "http_proxy.h"

#include <errno.h>
#include <netdb.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "proc_status.h"

#define BUFFER_SIZE 8192              // relay buffer for the target's response
#define INITIAL_REQUEST_SIZE 1024     // request buffer starts here and doubles
#define MAX_REQUEST_SIZE (64 * 1024)  // header block larger than this gets 431
#define MAX_URL_SIZE 2048             // a URL that doesn't fit (with its NUL) gets 414
#define STATUS_PATH "/proxy-status"   // served by the proxy itself, not forwarded

// How long one recv/send/connect may block before the proxy gives up. Without
// this, a client or target that goes quiet pins a worker thread forever, and
// shutdown (which joins every worker) never finishes.
#define IO_TIMEOUT_SECONDS 10

// After an error response, how long to keep discarding what the client is
// still sending (see discard_unread_input).
#define DISCARD_SECONDS 2

/// @brief The parts of the client's request line the proxy needs.
struct http_request {
    char method[16];
    char host[256];
    char port[8];        // kept as a string for getaddrinfo
    char path[MAX_URL_SIZE];
    char protocol[16];
    const char* headers;  // first header line, just after the request line
    size_t headers_len;   // up to, not including, the blank line
    const char* body;     // body bytes that arrived with the headers, if any
    unsigned long long content_length;  // 0 when there is no body
    bool expect_continue;               // client waits for "100 Continue"
};

/// @brief How relaying the request body ended.
enum body_result {
    BODY_SENT,
    BODY_CLIENT_TIMEOUT,  // the client went quiet partway through
    BODY_CLIENT_GONE,     // the client disconnected partway through
    BODY_TARGET_FAILED    // the target stopped accepting the body
};

static void handle_client_request(int client_socket);
static char* receive_client_request(int client_socket, size_t* out_len, int* http_error);
static bool is_status_request(const char* buffer);
static void send_status_page(int client_socket);
static int parse_http_request(const char* buffer, struct http_request* req);
static int parse_request_line(const char* buffer, struct http_request* req, char* url);
static int parse_headers(struct http_request* req);
static bool parse_content_length(const char* line, size_t line_len, unsigned long long* value);
static void send_parse_error(int client_socket, int code);
static bool set_socket_timeouts(int fd);
static bool is_timeout(int err);
static int connect_to_target_server(const char* host, const char* port, bool* timed_out);
static bool is_header(const char* line, size_t line_len, const char* name);
static bool forward_request(int target_socket, const struct http_request* req);
static enum body_result relay_request_body(int client_socket, int target_socket,
                                           const struct http_request* req, size_t buffered);
static bool forward_response(int target_socket, int client_socket);
static bool send_all(int fd, const char* data, size_t len);
static void send_error_response(int client_socket, int code, const char* reason, const char* detail);
static void discard_unread_input(int client_socket);

/**
 * @brief The entry point to handle a client requests on a pthread.
 * @param arg heap-allocated client socket; freed here
 */
void handle_client_request_thread(void* arg) {
    int client_socket = *((int*)arg);
    free(arg);
    handle_client_request(client_socket);
    close(client_socket);  // closed on every path, success or failure
}

/**
 * @brief The main logic for handling a client request. Does not close
 * client_socket; the caller does.
 */
static void handle_client_request(int client_socket) {
    if (!set_socket_timeouts(client_socket)) {
        return;
    }

    size_t len;
    int http_error = 0;
    char* buffer = receive_client_request(client_socket, &len, &http_error);
    if (buffer == NULL) {
        if (http_error == 431) {
            send_error_response(client_socket, 431, "Request Header Fields Too Large",
                                "The request headers exceed the proxy's limit.");
        } else if (http_error == 408) {
            send_error_response(client_socket, 408, "Request Timeout",
                                "The client did not finish sending its request in time.");
        }
        return;
    }

    if (is_status_request(buffer)) {
        send_status_page(client_socket);
        free(buffer);
        return;
    }

    struct http_request req;
    http_error = parse_http_request(buffer, &req);
    if (http_error != 0) {
        send_parse_error(client_socket, http_error);
        free(buffer);
        return;
    }

    bool timed_out = false;
    int target_socket = connect_to_target_server(req.host, req.port, &timed_out);
    if (target_socket < 0) {
        if (timed_out) {
            send_error_response(client_socket, 504, "Gateway Timeout",
                                "The target server did not accept the connection in time.");
        } else {
            send_error_response(client_socket, 502, "Bad Gateway",
                                "The proxy could not connect to the target server.");
        }
        free(buffer);
        return;
    }

    enum body_result body_result = BODY_TARGET_FAILED;
    if (forward_request(target_socket, &req)) {
        size_t buffered = len - (size_t)(req.body - buffer);
        body_result = relay_request_body(client_socket, target_socket, &req, buffered);
    }

    if (body_result == BODY_CLIENT_TIMEOUT) {
        send_error_response(client_socket, 408, "Request Timeout",
                            "The client did not finish sending its request in time.");
    } else if (body_result == BODY_CLIENT_GONE) {
        fprintf(stderr, "Client disconnected before sending its whole request\n");
    } else if (forward_response(target_socket, client_socket)) {
        // Tried even after BODY_TARGET_FAILED: a target that rejects a body
        // early (e.g. 413) may have sent its response before closing.
        printf("Request completed: %s http://%s:%s%s\n", req.method, req.host, req.port, req.path);
    }

    close(target_socket);
    free(buffer);  // req.headers points into buffer, so free it last
}

/**
 * @brief Reads from the client until the end of the HTTP headers
 * ("\r\n\r\n") or EOF. A single recv() may return only part of the
 * request.
 *
 * The buffer starts small and doubles with realloc(3) as needed, up to
 * MAX_REQUEST_SIZE (ch 4: realloc may move the block, so the result goes
 * into a temporary; assigning it straight to buffer would leak the old
 * block if realloc failed).
 *
 * @param out_len set to the number of bytes read
 * @param http_error set to 431 when the headers exceed MAX_REQUEST_SIZE,
 * or 408 when the client goes quiet for IO_TIMEOUT_SECONDS
 * @return a malloc'd, NUL-terminated buffer the caller frees, or NULL
 */
static char* receive_client_request(int client_socket, size_t* out_len, int* http_error) {
    size_t cap = INITIAL_REQUEST_SIZE;
    size_t total = 0;
    char* buffer = malloc(cap);
    if (buffer == NULL) {
        perror("malloc request buffer");
        return NULL;
    }
    buffer[0] = '\0';

    for (;;) {
        if (total == cap - 1) {  // full: room only for the NUL
            if (cap >= MAX_REQUEST_SIZE) {
                fprintf(stderr, "Request headers exceed %d bytes\n", MAX_REQUEST_SIZE);
                *http_error = 431;
                free(buffer);
                return NULL;
            }
            char* bigger = realloc(buffer, cap * 2);
            if (bigger == NULL) {
                perror("realloc request buffer");
                free(buffer);
                return NULL;
            }
            buffer = bigger;
            cap *= 2;
        }

        ssize_t n = recv(client_socket, buffer + total, cap - 1 - total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (is_timeout(errno)) {
                fprintf(stderr, "Client sent nothing for %d s; giving up\n", IO_TIMEOUT_SECONDS);
                *http_error = 408;
                free(buffer);
                return NULL;
            }
            perror("Failed to receive data from client");
            free(buffer);
            return NULL;
        }
        if (n == 0) {
            break;  // client closed its side
        }

        // Only the new bytes (plus 3 before them, in case "\r\n\r\n" was
        // split across two reads) need searching.
        size_t search_from = total >= 3 ? total - 3 : 0;
        total += (size_t)n;
        buffer[total] = '\0';
        if (strstr(buffer + search_from, "\r\n\r\n") != NULL) {
            break;  // got the full header block
        }
    }

    if (total == 0) {
        fprintf(stderr, "Client sent no data\n");
        free(buffer);
        return NULL;
    }
    *out_len = total;
    return buffer;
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
        send_error_response(client_socket, 500, "Internal Server Error",
                            "Could not build the status page.");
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
    if (send_all(client_socket, header, (size_t)n)) {
        send_all(client_socket, body, body_len);
    }
    free(body);
    printf("Served %s\n", STATUS_PATH);
}

/// @brief Tells the client why parse_http_request rejected its request.
static void send_parse_error(int client_socket, int code) {
    switch (code) {
        case 501:
            send_error_response(client_socket, 501, "Not Implemented",
                                "The proxy does not support Transfer-Encoding on requests.");
            break;
        case 414:
            send_error_response(client_socket, 414, "URI Too Long",
                                "The request URL exceeds the proxy's limit.");
            break;
        default:
            send_error_response(client_socket, 400, "Bad Request",
                                "The proxy expects a valid request for an absolute http:// URL.");
            break;
    }
}

/**
 * @brief Splits "METHOD URL PROTOCOL\r\n" on its two spaces. Each part's
 * length is checked before it is copied, so nothing is ever truncated.
 * @param url buffer of MAX_URL_SIZE bytes for the URL
 * @return 0, or the HTTP status code to reject the request with
 */
static int parse_request_line(const char* buffer, struct http_request* req, char* url) {
    size_t line_len = strcspn(buffer, "\r\n");

    const char* url_start = memchr(buffer, ' ', line_len);
    if (url_start == NULL) {
        fprintf(stderr, "Malformed request line\n");
        return 400;
    }
    size_t method_len = (size_t)(url_start - buffer);
    url_start++;

    size_t after_method = line_len - method_len - 1;
    const char* protocol = memchr(url_start, ' ', after_method);
    if (protocol == NULL) {
        fprintf(stderr, "Malformed request line\n");
        return 400;
    }
    size_t url_len = (size_t)(protocol - url_start);
    protocol++;
    size_t protocol_len = after_method - url_len - 1;

    if (url_len >= MAX_URL_SIZE) {
        fprintf(stderr, "Request URL is %zu bytes; the limit is %d\n", url_len, MAX_URL_SIZE - 1);
        return 414;
    }
    if (method_len == 0 || method_len >= sizeof(req->method) ||
        protocol_len >= sizeof(req->protocol) ||
        strncmp(protocol, "HTTP/", 5) != 0 ||
        memchr(protocol, ' ', protocol_len) != NULL) {
        fprintf(stderr, "Malformed request line\n");
        return 400;
    }

    memcpy(req->method, buffer, method_len);
    memcpy(url, url_start, url_len);
    url[url_len] = '\0';
    memcpy(req->protocol, protocol, protocol_len);
    return 0;
}

/**
 * @brief Parses the request line, e.g. "GET http://host:port/path HTTP/1.1",
 * into req. Only absolute http:// URLs are supported.
 * @return 0, or the HTTP status code to reject the request with
 */
static int parse_http_request(const char* buffer, struct http_request* req) {
    memset(req, 0, sizeof(*req));

    char url[MAX_URL_SIZE];
    int http_error = parse_request_line(buffer, req, url);
    if (http_error != 0) {
        return http_error;
    }

    if (strncmp(url, "https://", 8) == 0) {
        fprintf(stderr, "Only HTTP requests are supported\n");
        return 400;
    }
    if (strncmp(url, "http://", 7) != 0) {
        fprintf(stderr, "Unexpected URL '%s': proxy requires an absolute http:// URL\n", url);
        return 400;
    }

    // Split "host[:port][/path]".
    const char* authority = url + 7;
    const char* path = strchr(authority, '/');
    size_t auth_len = path ? (size_t)(path - authority) : strlen(authority);

    const char* colon = memchr(authority, ':', auth_len);
    size_t host_len = colon ? (size_t)(colon - authority) : auth_len;
    if (host_len == 0 || host_len >= sizeof(req->host)) {
        fprintf(stderr, "Invalid host in URL '%s'\n", url);
        return 400;
    }
    memcpy(req->host, authority, host_len);

    if (colon) {
        size_t port_len = auth_len - host_len - 1;
        if (port_len == 0 || port_len >= sizeof(req->port)) {
            fprintf(stderr, "Invalid port in URL '%s'\n", url);
            return 400;
        }
        memcpy(req->port, colon + 1, port_len);
    } else {
        strcpy(req->port, "80");
    }

    snprintf(req->path, sizeof(req->path), "%s", path ? path : "/");

    // The blank line is missing if the client hung up mid-request.
    const char* end = strstr(buffer, "\r\n\r\n");
    if (end == NULL) {
        fprintf(stderr, "Request headers are incomplete\n");
        return 400;
    }
    req->headers = strstr(buffer, "\r\n") + 2;
    const char* blank_line = end + 2;
    req->headers_len = (size_t)(blank_line - req->headers);
    req->body = end + 4;
    http_error = parse_headers(req);
    if (http_error != 0) {
        return http_error;
    }

    printf("Parsed request: %s host=%s port=%s path=%s\n", req->method, req->host, req->port, req->path);
    return 0;
}

/**
 * @brief Finds the headers that say whether a body follows and how long it is.
 * @return 0, or the HTTP status code to reject the request with
 */
static int parse_headers(struct http_request* req) {
    bool have_length = false;
    const char* line = req->headers;
    const char* end = req->headers + req->headers_len;

    while (line < end) {
        const char* next = strstr(line, "\r\n") + 2;  // every line ends in \r\n
        size_t line_len = (size_t)(next - line);

        if (line[0] == ' ' || line[0] == '\t') {
            // Obsolete line folding (RFC 9112 5.2 says a proxy may reject it).
            fprintf(stderr, "Folded header lines are not supported\n");
            return 400;
        }
        if (is_header(line, line_len, "Transfer-Encoding")) {
            fprintf(stderr, "Transfer-Encoding is not supported on requests\n");
            return 501;
        }
        if (is_header(line, line_len, "Content-Length")) {
            unsigned long long value = 0;
            if (!parse_content_length(line, line_len, &value) ||
                (have_length && value != req->content_length)) {
                fprintf(stderr, "Invalid Content-Length\n");
                return 400;
            }
            have_length = true;
            req->content_length = value;
        }
        if (is_header(line, line_len, "Expect")) {
            req->expect_continue = true;
        }
        line = next;
    }
    return 0;
}

/// @brief Parses "Content-Length: 123\r\n". Only digits are allowed, since
/// strtoull alone would also accept a sign.
static bool parse_content_length(const char* line, size_t line_len, unsigned long long* value) {
    const char* start = line + strlen("Content-Length:");
    start += strspn(start, " \t");
    size_t digits = strspn(start, "0123456789");
    const char* after = start + digits;
    after += strspn(after, " \t");
    if (digits == 0 || after != line + line_len - 2) {
        return false;
    }

    errno = 0;
    *value = strtoull(start, NULL, 10);
    return errno == 0;
}

/**
 * @brief Connects to the target server. Uses getaddrinfo, which (unlike
 * gethostbyname) is safe to call from multiple threads.
 * @param timed_out set to true if a connect attempt timed out (504, not 502)
 * @return the connected socket, or -1 on failure
 */
static int connect_to_target_server(const char* host, const char* port, bool* timed_out) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;      // IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo* results;
    int rc = getaddrinfo(host, port, &hints, &results);
    if (rc != 0) {
        fprintf(stderr, "Cannot resolve '%s:%s': %s\n", host, port, gai_strerror(rc));
        return -1;
    }

    int sock = -1;
    for (struct addrinfo* ai = results; ai != NULL; ai = ai->ai_next) {
        sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (sock < 0) continue;
        // Set before connect(): on Linux SO_SNDTIMEO also bounds connect(),
        // which then fails with EINPROGRESS (see socket(7)).
        if (set_socket_timeouts(sock) && connect(sock, ai->ai_addr, ai->ai_addrlen) == 0) break;
        if (is_timeout(errno)) {
            *timed_out = true;
        }
        close(sock);
        sock = -1;
    }
    freeaddrinfo(results);

    if (sock < 0) {
        fprintf(stderr, "Error connecting to target server %s:%s\n", host, port);
        return -1;
    }

    printf("Connected to target server %s:%s\n", host, port);
    return sock;
}

/// @brief True if a header line is "name: ...". Names are case-insensitive.
static bool is_header(const char* line, size_t line_len, const char* name) {
    size_t name_len = strlen(name);
    return line_len > name_len && line[name_len] == ':' &&
           strncasecmp(line, name, name_len) == 0;
}

/**
 * @brief Sends the request to the target, rewriting the absolute URL in
 * the request line to just the path (origin servers expect "GET /path").
 *
 * The client's connection headers describe its connection to the proxy, so
 * they are replaced with "Connection: close". The proxy reads the response
 * until the target closes, and a target that kept the connection open would
 * hold this worker until the timeout. Expect is dropped because
 * relay_request_body answers it.
 */
static bool forward_request(int target_socket, const struct http_request* req) {
    static const char ending[] = "Connection: close\r\n\r\n";
    size_t cap = strlen(req->method) + strlen(req->path) + strlen(req->protocol) +
                 req->headers_len + sizeof(ending) + 8;
    char* out = malloc(cap);
    if (out == NULL) {
        perror("malloc forwarded headers");
        return false;
    }
    size_t used = (size_t)snprintf(out, cap, "%s %s %s\r\n", req->method, req->path, req->protocol);

    const char* line = req->headers;
    const char* end = req->headers + req->headers_len;
    while (line < end) {
        const char* next = strstr(line, "\r\n") + 2;  // every line ends in \r\n
        size_t line_len = (size_t)(next - line);
        if (!is_header(line, line_len, "Connection") &&
            !is_header(line, line_len, "Proxy-Connection") &&
            !is_header(line, line_len, "Keep-Alive") &&
            !is_header(line, line_len, "Expect")) {
            memcpy(out + used, line, line_len);
            used += line_len;
        }
        line = next;
    }
    memcpy(out + used, ending, sizeof(ending) - 1);
    used += sizeof(ending) - 1;

    bool sent = send_all(target_socket, out, used);
    if (!sent) {
        perror("Send to target server failed");
    }
    free(out);
    return sent;
}

/**
 * @brief Relays exactly content_length body bytes from the client to the
 * target: first what arrived along with the headers, then the rest as it
 * comes in, so a body of any size needs only a fixed buffer.
 * @param buffered number of bytes available at req->body
 */
static enum body_result relay_request_body(int client_socket, int target_socket,
                                           const struct http_request* req, size_t buffered) {
    unsigned long long remaining = req->content_length;

    // Skipped when the client already started sending without waiting.
    if (req->expect_continue && remaining > 0 && buffered == 0) {
        static const char interim[] = "HTTP/1.1 100 Continue\r\n\r\n";
        if (!send_all(client_socket, interim, sizeof(interim) - 1)) {
            return BODY_CLIENT_GONE;
        }
    }

    if (buffered > remaining) {
        buffered = (size_t)remaining;
    }
    if (!send_all(target_socket, req->body, buffered)) {
        perror("Send to target server failed");
        return BODY_TARGET_FAILED;
    }
    remaining -= buffered;

    char buffer[BUFFER_SIZE];
    while (remaining > 0) {
        size_t want = sizeof(buffer);
        if (remaining < want) {
            want = (size_t)remaining;
        }
        ssize_t n = recv(client_socket, buffer, want, 0);
        if (n == 0) {
            return BODY_CLIENT_GONE;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (is_timeout(errno)) {
                return BODY_CLIENT_TIMEOUT;
            }
            perror("Failed to receive body from client");
            return BODY_CLIENT_GONE;
        }
        if (!send_all(target_socket, buffer, (size_t)n)) {
            perror("Send to target server failed");
            return BODY_TARGET_FAILED;
        }
        remaining -= (unsigned long long)n;
    }
    return BODY_SENT;
}

/**
 * @brief Relays the target's response to the client until the target
 * closes the connection. If the target goes quiet before sending
 * anything, the client gets a 504, and if it closes without sending
 * anything, a 502; once part of the response has been
 * relayed, a status line can't be sent any more, so the connection is
 * just closed.
 * @return true if the whole response was relayed
 */
static bool forward_response(int target_socket, int client_socket) {
    char buffer[BUFFER_SIZE];
    size_t relayed = 0;
    ssize_t n;

    while ((n = recv(target_socket, buffer, sizeof(buffer), 0)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            if (is_timeout(errno)) {
                fprintf(stderr, "Target server silent for %d s; giving up\n", IO_TIMEOUT_SECONDS);
                if (relayed == 0) {
                    send_error_response(client_socket, 504, "Gateway Timeout",
                                        "The target server did not respond in time.");
                }
                return false;
            }
            perror("Error receiving data from target server");
            if (relayed == 0) {
                send_error_response(client_socket, 502, "Bad Gateway",
                                    "The target server closed the connection without responding.");
            }
            return false;
        }
        if (!send_all(client_socket, buffer, (size_t)n)) {
            perror("Error sending data to client");
            return false;
        }
        relayed += (size_t)n;
    }
    if (relayed == 0) {
        fprintf(stderr, "Target server closed the connection without responding\n");
        send_error_response(client_socket, 502, "Bad Gateway",
                            "The target server closed the connection without responding.");
        return false;
    }
    return true;
}

/**
 * @brief Bounds every blocking recv/send/connect on fd to
 * IO_TIMEOUT_SECONDS. A timed-out call fails with EAGAIN/EWOULDBLOCK
 * (EINPROGRESS for connect) instead of blocking forever.
 */
static bool set_socket_timeouts(int fd) {
    struct timeval tv = {.tv_sec = IO_TIMEOUT_SECONDS, .tv_usec = 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
        perror("setsockopt timeout");
        return false;
    }
    return true;
}

/// @brief True if err is what a socket call sets when its timeout expires.
static bool is_timeout(int err) {
    return err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS;
}

/**
 * @brief Sends a minimal HTTP error response so the client sees why the
 * request failed (e.g. 502) instead of an empty reply.
 */
static void send_error_response(int client_socket, int code, const char* reason, const char* detail) {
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
    if (send_all(client_socket, response, (size_t)n)) {
        discard_unread_input(client_socket);
    }
}

/**
 * @brief Reads and drops what the client is still sending, for at most about
 * DISCARD_SECONDS. Closing a socket with unread input makes the kernel send
 * a reset, which can destroy the error response before the client reads it.
 */
static void discard_unread_input(int client_socket) {
    shutdown(client_socket, SHUT_WR);  // tells the client the response is complete

    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    if (setsockopt(client_socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        return;
    }

    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    char buffer[BUFFER_SIZE];
    do {
        if (recv(client_socket, buffer, sizeof(buffer), 0) <= 0) {
            return;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while (now.tv_sec - start.tv_sec < DISCARD_SECONDS);
}

/// @brief send() may write fewer bytes than asked; loop until all are sent.
static bool send_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        data += n;
        len -= (size_t)n;
    }
    return true;
}
