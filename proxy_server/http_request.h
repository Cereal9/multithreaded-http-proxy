/**
 * Parsing a client's request and rewriting it for the origin server.
 *
 * The parser is strict on purpose: anything the origin might read
 * differently than the proxy does is rejected, not forwarded. That kind of
 * disagreement is what request smuggling exploits.
 */
#ifndef HTTP_REQUEST_H
#define HTTP_REQUEST_H

#include <stdbool.h>
#include <stddef.h>

#define MAX_URL_SIZE 2048  // a URL that doesn't fit (with its NUL) gets 414

/// @brief A parsed request. The pointers point into the buffer that was
/// parsed, so that has to outlive this.
struct http_request {
    char method[16];
    char host[256];           // no brackets around an IPv6 address
    char port[6];             // a string, for getaddrinfo
    char authority[272];      // "host[:port]" for the Host header
    char path[MAX_URL_SIZE + 1];  // may gain a leading '/'
    char protocol[9];         // "HTTP/1.0" or "HTTP/1.1"
    const char* headers;      // first header line
    size_t headers_len;       // up to, not including, the blank line
    const char* body;         // body bytes that arrived with the headers
    size_t body_len;
    bool has_content_length;
    unsigned long long content_length;  // 0 when there is no body
    bool expect_continue;     // client waits for "100 Continue"
};

/// @brief Parses a request for an absolute http:// URL.
/// @param buffer everything received so far: all headers, maybe some body
/// @return 0, or the HTTP status code to reject the request with
extern int parse_http_request(const char* buffer, size_t len, struct http_request* req);

/// @brief Builds the request line and headers to send to the origin.
///
/// Host is replaced with the URL's host (RFC 9112 3.2.2), so a client can't
/// name one host in the URL and another in the header. Headers that only
/// describe the client's connection to the proxy are dropped, and
/// "Connection: close" is added because the proxy relays the response until
/// the origin closes.
/// @param out_len set to the length
/// @return a malloc'd buffer the caller frees, or NULL
extern char* build_origin_request(const struct http_request* req, size_t* out_len);

#endif
