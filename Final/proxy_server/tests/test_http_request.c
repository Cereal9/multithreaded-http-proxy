/**
 * Unit tests for the request parser. Each buffer is copied to an exact-size
 * heap block, so AddressSanitizer catches a read even one byte past the end.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// cmocka.h must be included after all other includes
#include <cmocka.h>

#include "http_request.h"

#define GET(url) "GET " url " HTTP/1.1\r\nHost: x\r\n\r\n"
#define WITH(headers) "POST http://h/ HTTP/1.1\r\nHost: x\r\n" headers "\r\n"

static char* buffer;
static struct http_request req;

static int parse_bytes(const char* data, size_t len) {
    free(buffer);
    buffer = malloc(len);
    assert_non_null(buffer);
    memcpy(buffer, data, len);
    return parse_http_request(buffer, len, &req);
}

static int parse(const char* text) {
    return parse_bytes(text, strlen(text));
}

static int teardown(void** state) {
    (void)state;
    free(buffer);
    buffer = NULL;
    return 0;
}

static void test_urls(void** state) {
    (void)state;
    static const struct {
        const char *text, *host, *port, *authority, *path;
    } cases[] = {
        {GET("http://a.com/x?y=1"), "a.com", "80", "a.com", "/x?y=1"},
        {GET("http://a.com"), "a.com", "80", "a.com", "/"},
        {GET("http://a.com:80/"), "a.com", "80", "a.com", "/"},
        {GET("http://a.com:8000/x"), "a.com", "8000", "a.com:8000", "/x"},
        {GET("http://a.com?q=1"), "a.com", "80", "a.com", "/?q=1"},
        {GET("http://a.com/x#frag"), "a.com", "80", "a.com", "/x"},
        {GET("http://a.com/x:y"), "a.com", "80", "a.com", "/x:y"},
        {GET("HTTP://a.com/"), "a.com", "80", "a.com", "/"},
        {GET("http://[::1]/"), "::1", "80", "[::1]", "/"},
        {GET("http://[::1]:8000/x"), "::1", "8000", "[::1]:8000", "/x"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        assert_int_equal(parse(cases[i].text), 0);
        assert_string_equal(req.host, cases[i].host);
        assert_string_equal(req.port, cases[i].port);
        assert_string_equal(req.authority, cases[i].authority);
        assert_string_equal(req.path, cases[i].path);
    }
}

static void test_rejected_requests(void** state) {
    (void)state;
    static const struct {
        int status;
        const char* text;
    } cases[] = {
        {400, ""},
        {400, "\r\n\r\n"},
        {400, "GET http://h/ HTTP/1.1\r\nHost: x\r\n"},  // hung up early
        {400, GET("https://h/")},
        {400, GET("/relative")},
        {400, GET("http://")},
        {400, GET("http:///x")},
        {400, GET("http://:80/")},
        {400, GET("http://h:/")},
        {400, GET("http://h:0/")},
        {400, GET("http://h:65536/")},
        {400, GET("http://h:+80/")},
        {400, GET("http://h:80:80/")},
        {400, GET("http://user@h/")},
        {400, GET("http://[::1/")},
        {400, GET("http://[::1]x/")},
        {400, GET("http://[::1%25eth0]/")},
        {400, GET("http://h/\tx")},
        {400, "G@T http://h/ HTTP/1.1\r\nHost: x\r\n\r\n"},
        {400, " http://h/ HTTP/1.1\r\nHost: x\r\n\r\n"},
        {400, "GET http://h/ HTTP/1.1\r\n\r\n"},  // no Host
        {505, "GET http://h/ HTTP/2.0\r\nHost: x\r\n\r\n"},
        {400, WITH("Host: y\r\n")},
        {400, WITH("no colon\r\n")},
        {400, WITH(": empty name\r\n")},
        {400, WITH("Content-Length : 5\r\n")},
        {400, WITH("Transfer-Encoding : chunked\r\n")},
        {400, WITH("X: a\r\n folded\r\n")},
        {400, WITH("X: a\nTransfer-Encoding: chunked\r\n")},
        {400, WITH("X: a\rY: b\r\n")},
        {400, WITH("Content-Length: -1\r\n")},
        {400, WITH("Content-Length: +1\r\n")},
        {400, WITH("Content-Length: 5, 5\r\n")},
        {400, WITH("Content-Length:\r\n")},
        {400, WITH("Content-Length: 18446744073709551616\r\n")},
        {400, WITH("Content-Length: 5\r\nContent-Length: 6\r\n")},
        {501, WITH("transfer-encoding: chunked\r\n")},
        {417, WITH("Expect: a-pony\r\n")},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int status = parse(cases[i].text);
        if (status != cases[i].status) {
            fail_msg("expected %d but got %d for:\n%s", cases[i].status, status, cases[i].text);
        }
    }

    static const char with_nul[] = WITH("X: a\0b\r\n");
    assert_int_equal(parse_bytes(with_nul, sizeof(with_nul) - 1), 400);
}

static void test_url_length_limit(void** state) {
    (void)state;
    char url[MAX_URL_SIZE + 1];
    char text[MAX_URL_SIZE + 64];
    memset(url, 'a', sizeof(url));
    memcpy(url, "http://h?", 9);  // the path also gains a '/'

    url[MAX_URL_SIZE - 1] = '\0';
    snprintf(text, sizeof(text), "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", url);
    assert_int_equal(parse(text), 0);
    assert_int_equal(strlen(req.path), MAX_URL_SIZE - 1 - 8 + 1);

    url[MAX_URL_SIZE - 1] = 'a';
    url[MAX_URL_SIZE] = '\0';
    snprintf(text, sizeof(text), "GET %s HTTP/1.1\r\nHost: x\r\n\r\n", url);
    assert_int_equal(parse(text), 414);
}

static void test_body(void** state) {
    (void)state;
    assert_int_equal(parse(WITH("content-length: 5 \r\nExpect: 100-Continue\r\n") "hel"), 0);
    assert_true(req.has_content_length);
    assert_int_equal(req.content_length, 5);
    assert_true(req.expect_continue);
    assert_int_equal(req.body_len, 3);
    assert_memory_equal(req.body, "hel", 3);
}

static void test_origin_request(void** state) {
    (void)state;
    assert_int_equal(parse("POST http://real.com:81/p?q HTTP/1.1\r\n"
                           "Host: fake.com\r\n"
                           "X-Kept: yes\r\n"
                           "Connection: close, X-Private , Content-Length\r\n"
                           "x-private: secret\r\n"
                           "Content-Length: 2\r\n"
                           "Content-Length: 2\r\n"
                           "Proxy-Authorization: Basic abc\r\n"
                           "Upgrade: h2c\r\n"
                           "\r\nhi"),
                     0);
    size_t len;
    char* out = build_origin_request(&req, &len);
    assert_non_null(out);
    assert_string_equal(out, "POST /p?q HTTP/1.1\r\n"
                             "Host: real.com:81\r\n"
                             "Content-Length: 2\r\n"
                             "X-Kept: yes\r\n"
                             "Connection: close\r\n"
                             "\r\n");
    assert_int_equal(len, strlen(out));
    free(out);
}

/// Cuts and corrupts a valid request at every position. There is no expected
/// status here: the sanitizers fail the test on any bad memory access.
static void test_mutated_requests(void** state) {
    (void)state;
    static const char valid[] =
        "POST http://[::1]:81/p?q#f HTTP/1.1\r\nHost: h\r\n"
        "Connection: a,,b\r\nContent-Length: 2\r\n\r\nhi";
    static const char bytes[] = {'\0', '\r', '\n', ' ', ':', '[', ']', '/', ',', '9', '\x80'};
    const size_t len = sizeof(valid) - 1;
    char copy[sizeof(valid)];

    for (size_t i = 0; i < len; i++) {
        parse_bytes(valid, i + 1);
        for (size_t b = 0; b < sizeof(bytes); b++) {
            memcpy(copy, valid, len);
            copy[i] = bytes[b];
            if (parse_bytes(copy, len) == 0) {
                size_t out_len;
                free(build_origin_request(&req, &out_len));
            }
        }
    }
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test_teardown(test_urls, teardown),
        cmocka_unit_test_teardown(test_rejected_requests, teardown),
        cmocka_unit_test_teardown(test_url_length_limit, teardown),
        cmocka_unit_test_teardown(test_body, teardown),
        cmocka_unit_test_teardown(test_origin_request, teardown),
        cmocka_unit_test_teardown(test_mutated_requests, teardown),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
