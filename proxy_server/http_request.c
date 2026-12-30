#define _GNU_SOURCE

#include "http_request.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/// @brief A piece of the request buffer. Not NUL-terminated.
struct slice {
    const char* ptr;
    size_t len;
};

struct header {
    struct slice name;
    struct slice value;  // without surrounding spaces or tabs
};

static bool equals(struct slice s, const char* text) {
    return s.len == strlen(text) && strncasecmp(s.ptr, text, s.len) == 0;
}

static struct slice trim(struct slice s) {
    while (s.len > 0 && (s.ptr[0] == ' ' || s.ptr[0] == '\t')) {
        s.ptr++;
        s.len--;
    }
    while (s.len > 0 && (s.ptr[s.len - 1] == ' ' || s.ptr[s.len - 1] == '\t')) {
        s.len--;
    }
    return s;
}

/// @brief True if s is a "token" (RFC 9110 5.6.2), as methods and header
/// names must be. Spaces are not allowed, so "Content-Length : 5" isn't one.
static bool is_token(struct slice s) {
    static const char allowed[] =
        "!#$%&'*+-.^_`|~0123456789"
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] == '\0' || strchr(allowed, s.ptr[i]) == NULL) return false;
    }
    return s.len > 0;
}

/// @brief True if s holds a control character other than a tab.
static bool has_control_char(struct slice s) {
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if ((c < ' ' && c != '\t') || c == 0x7f) return true;
    }
    return false;
}

static bool parse_number(struct slice s, unsigned long long* value) {
    *value = 0;
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') return false;
        if (__builtin_mul_overflow(*value, 10ULL, value) ||
            __builtin_add_overflow(*value, (unsigned long long)(s.ptr[i] - '0'), value)) {
            return false;
        }
    }
    return s.len > 0;
}

/// @brief Takes the next "\r\n"-terminated line off the front of rest.
static bool next_line(struct slice* rest, struct slice* line) {
    if (rest->len == 0) return false;
    const char* end = memmem(rest->ptr, rest->len, "\r\n", 2);
    if (end == NULL) return false;
    line->ptr = rest->ptr;
    line->len = (size_t)(end - rest->ptr);
    rest->ptr += line->len + 2;
    rest->len -= line->len + 2;
    return true;
}

/// @brief Splits "Name: value". A folded (indented) line, a bare CR or LF
/// and a NUL are all rejected here.
static bool split_header(struct slice line, struct header* h) {
    const char* colon = memchr(line.ptr, ':', line.len);
    if (colon == NULL) return false;
    h->name.ptr = line.ptr;
    h->name.len = (size_t)(colon - line.ptr);
    h->value.ptr = colon + 1;
    h->value.len = line.len - h->name.len - 1;
    h->value = trim(h->value);
    return is_token(h->name) && !has_control_char(h->value);
}

/// @brief Splits "METHOD URL PROTOCOL" on its two spaces.
static int parse_request_line(struct slice line, struct http_request* req, struct slice* url) {
    const char* space1 = memchr(line.ptr, ' ', line.len);
    if (space1 == NULL) return 400;
    struct slice method = {line.ptr, (size_t)(space1 - line.ptr)};

    url->ptr = space1 + 1;
    size_t after_method = line.len - method.len - 1;
    const char* space2 = memchr(url->ptr, ' ', after_method);
    if (space2 == NULL) return 400;
    url->len = (size_t)(space2 - url->ptr);
    struct slice protocol = {space2 + 1, after_method - url->len - 1};

    if (url->len >= MAX_URL_SIZE) return 414;
    if (!is_token(method) || method.len >= sizeof(req->method)) return 400;
    if (has_control_char(*url) || memchr(url->ptr, '\t', url->len) != NULL) return 400;

    if (protocol.len != 8 || memcmp(protocol.ptr, "HTTP/", 5) != 0 || protocol.ptr[6] != '.') {
        return 400;
    }
    if (memcmp(protocol.ptr, "HTTP/1.0", 8) != 0 && memcmp(protocol.ptr, "HTTP/1.1", 8) != 0) {
        return 505;
    }
    memcpy(req->method, method.ptr, method.len);
    memcpy(req->protocol, protocol.ptr, protocol.len);
    return 0;
}

/// @brief Splits "host", "host:port", "[ipv6]" or "[ipv6]:port".
static bool parse_authority(struct slice authority, struct http_request* req) {
    // "user:password@host" is obsolete, and useful mostly for disguising
    // which host a URL really names.
    if (memchr(authority.ptr, '@', authority.len) != NULL) return false;

    struct slice host, rest;
    bool ipv6 = authority.len > 0 && authority.ptr[0] == '[';
    if (ipv6) {
        const char* close = memchr(authority.ptr, ']', authority.len);
        if (close == NULL) return false;
        host.ptr = authority.ptr + 1;
        host.len = (size_t)(close - host.ptr);
        rest.ptr = close + 1;
        rest.len = authority.len - host.len - 2;
        for (size_t i = 0; i < host.len; i++) {
            if (strchr("0123456789abcdefABCDEF:.", host.ptr[i]) == NULL) return false;
        }
    } else {
        const char* colon = memchr(authority.ptr, ':', authority.len);
        host.ptr = authority.ptr;
        host.len = colon ? (size_t)(colon - authority.ptr) : authority.len;
        rest.ptr = authority.ptr + host.len;
        rest.len = authority.len - host.len;
    }
    if (host.len == 0 || host.len >= sizeof(req->host)) return false;
    memcpy(req->host, host.ptr, host.len);

    unsigned long long port = 80;
    if (rest.len > 0) {
        struct slice digits = {rest.ptr + 1, rest.len - 1};
        if (rest.ptr[0] != ':' || !parse_number(digits, &port) || port < 1 || port > 65535) {
            return false;
        }
    }
    snprintf(req->port, sizeof(req->port), "%u", (unsigned)port);
    snprintf(req->authority, sizeof(req->authority), ipv6 ? "[%s]" : "%s", req->host);
    if (port != 80) {
        size_t used = strlen(req->authority);
        snprintf(req->authority + used, sizeof(req->authority) - used, ":%s", req->port);
    }
    return true;
}

/// @brief Splits "http://authority[/path][?query][#fragment]".
static bool parse_url(struct slice url, struct http_request* req) {
    static const char scheme[] = "http://";
    size_t scheme_len = sizeof(scheme) - 1;
    if (url.len < scheme_len || strncasecmp(url.ptr, scheme, scheme_len) != 0) return false;
    url.ptr += scheme_len;
    url.len -= scheme_len;

    // A fragment is for the browser; it is never sent to a server.
    const char* hash = memchr(url.ptr, '#', url.len);
    if (hash != NULL) {
        url.len = (size_t)(hash - url.ptr);
    }

    struct slice authority = {url.ptr, 0};
    while (authority.len < url.len && url.ptr[authority.len] != '/' &&
           url.ptr[authority.len] != '?') {
        authority.len++;
    }
    struct slice path = {url.ptr + authority.len, url.len - authority.len};

    size_t used = 0;
    if (path.len == 0 || path.ptr[0] != '/') {
        req->path[used++] = '/';  // "http://host?q" means "/?q"
    }
    memcpy(req->path + used, path.ptr, path.len);  // fits: url.len < MAX_URL_SIZE
    return parse_authority(authority, req);
}

/// @brief Checks every header line and picks out those the proxy acts on.
static int parse_headers(struct http_request* req) {
    struct slice rest = {req->headers, req->headers_len};
    struct slice line;
    struct header h;
    int hosts = 0;

    while (next_line(&rest, &line)) {
        if (!split_header(line, &h)) return 400;

        if (equals(h.name, "Transfer-Encoding")) {
            return 501;
        } else if (equals(h.name, "Content-Length")) {
            unsigned long long value;
            if (!parse_number(h.value, &value) ||
                (req->has_content_length && value != req->content_length)) {
                return 400;
            }
            req->has_content_length = true;
            req->content_length = value;
        } else if (equals(h.name, "Expect")) {
            if (!equals(h.value, "100-continue")) return 417;
            req->expect_continue = true;
        } else if (equals(h.name, "Host")) {
            hosts++;
        }
    }
    if (hosts > 1 || (hosts == 0 && strcmp(req->protocol, "HTTP/1.1") == 0)) {
        return 400;  // RFC 9112 3.2
    }
    return 0;
}

int parse_http_request(const char* buffer, size_t len, struct http_request* req) {
    memset(req, 0, sizeof(*req));

    // Missing if the client hung up partway through its headers.
    const char* end = memmem(buffer, len, "\r\n\r\n", 4);
    if (end == NULL) return 400;
    req->body = end + 4;
    req->body_len = len - (size_t)(req->body - buffer);

    struct slice rest = {buffer, (size_t)(end + 2 - buffer)};
    struct slice line, url;
    if (!next_line(&rest, &line)) return 400;
    int http_error = parse_request_line(line, req, &url);
    if (http_error != 0) return http_error;
    if (!parse_url(url, req)) return 400;

    req->headers = rest.ptr;
    req->headers_len = rest.len;
    return parse_headers(req);
}

/// @brief True if a "Connection: a, b" header lists name, which makes it a
/// header for this connection only.
static bool listed_in_connection(const struct http_request* req, struct slice name) {
    struct slice rest = {req->headers, req->headers_len};
    struct slice line;
    struct header h;
    while (next_line(&rest, &line)) {
        if (!split_header(line, &h) || !equals(h.name, "Connection")) continue;
        while (h.value.len > 0) {
            const char* comma = memchr(h.value.ptr, ',', h.value.len);
            size_t item_len = comma ? (size_t)(comma - h.value.ptr) : h.value.len;
            struct slice item = trim((struct slice){h.value.ptr, item_len});
            if (item.len == name.len && strncasecmp(item.ptr, name.ptr, name.len) == 0) {
                return true;
            }
            size_t skip = comma ? item_len + 1 : item_len;
            h.value.ptr += skip;
            h.value.len -= skip;
        }
    }
    return false;
}

static bool is_forwarded(const struct http_request* req, struct slice name) {
    // Host and Content-Length are written by the proxy itself, and it
    // answers Expect. The rest describe a single connection (RFC 9110 7.6.1).
    static const char* const dropped[] = {
        "Host", "Content-Length", "Expect", "Connection", "Proxy-Connection",
        "Keep-Alive", "Proxy-Authorization", "TE", "Trailer", "Upgrade"};
    for (size_t i = 0; i < sizeof(dropped) / sizeof(dropped[0]); i++) {
        if (equals(name, dropped[i])) return false;
    }
    return !listed_in_connection(req, name);
}

char* build_origin_request(const struct http_request* req, size_t* out_len) {
    char* buffer = NULL;
    FILE* out = open_memstream(&buffer, out_len);
    if (out == NULL) return NULL;

    fprintf(out, "%s %s %s\r\nHost: %s\r\n", req->method, req->path, req->protocol,
            req->authority);
    if (req->has_content_length) {
        fprintf(out, "Content-Length: %llu\r\n", req->content_length);
    }

    struct slice rest = {req->headers, req->headers_len};
    struct slice line;
    struct header h;
    while (next_line(&rest, &line)) {
        if (split_header(line, &h) && is_forwarded(req, h.name)) {
            fwrite(line.ptr, 1, line.len, out);
            fputs("\r\n", out);
        }
    }
    fputs("Connection: close\r\n\r\n", out);

    bool failed = ferror(out) != 0;
    if (fclose(out) != 0 || failed) {
        free(buffer);
        return NULL;
    }
    return buffer;
}
