/**
 * Tests for net_io.c: how io_connect shares its deadline between a host's
 * addresses. getaddrinfo is replaced (ld --wrap), so a name can "resolve" to
 * several local listeners, including one that never answers.
 */
#define _GNU_SOURCE

#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <cmocka.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#include "net_io.h"

#define MAX_ADDRESSES 2
#define FILLERS 4

static struct sockaddr_in addresses[MAX_ADDRESSES];
static int address_count;

int __wrap_getaddrinfo(const char* host, const char* port, const struct addrinfo* hints,
                       struct addrinfo** results) {
    (void)host;
    (void)port;
    (void)hints;
    struct addrinfo* list = calloc((size_t)address_count, sizeof(*list));
    if (list == NULL) return EAI_MEMORY;
    for (int i = 0; i < address_count; i++) {
        list[i].ai_family = AF_INET;
        list[i].ai_socktype = SOCK_STREAM;
        list[i].ai_addr = (struct sockaddr*)&addresses[i];
        list[i].ai_addrlen = sizeof(addresses[i]);
        list[i].ai_next = i + 1 < address_count ? &list[i + 1] : NULL;
    }
    *results = list;
    return 0;
}

void __wrap_freeaddrinfo(struct addrinfo* results) {
    free(results);
}

/// @brief Listens on a free loopback port and stores it as address i.
static int listen_as_address(int i, int backlog) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert_true(fd >= 0);
    addresses[i] = (struct sockaddr_in){.sin_family = AF_INET,
                                        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addresses[i]);
    assert_int_equal(bind(fd, (struct sockaddr*)&addresses[i], len), 0);
    assert_int_equal(getsockname(fd, (struct sockaddr*)&addresses[i], &len), 0);
    assert_int_equal(listen(fd, backlog), 0);
    return fd;
}

/// @brief Fills address i's accept queue. Linux then drops new connection
/// attempts, so the address looks like a host that never answers.
static void silence(int i, int fillers[FILLERS]) {
    for (int n = 0; n < FILLERS; n++) {
        fillers[n] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        assert_true(fillers[n] >= 0);
        (void)connect(fillers[n], (struct sockaddr*)&addresses[i], sizeof(addresses[i]));
    }
    usleep(50 * 1000);
}

static void close_all(const int* fds, int count) {
    for (int i = 0; i < count; i++) {
        close(fds[i]);
    }
}

static void test_silent_first_address_leaves_time_for_the_second(void** state) {
    (void)state;
    int fillers[FILLERS];
    int silent = listen_as_address(0, 0);
    int healthy = listen_as_address(1, 5);
    address_count = 2;
    silence(0, fillers);

    bool timed_out = false;
    int fd = io_connect("test", "80", deadline_after_ms(1000), &timed_out);
    assert_true(fd >= 0);

    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    assert_int_equal(getpeername(fd, (struct sockaddr*)&peer, &len), 0);
    assert_int_equal(peer.sin_port, addresses[1].sin_port);

    close(fd);
    close_all(fillers, FILLERS);
    close(silent);
    close(healthy);
}

static void test_only_silent_addresses_time_out(void** state) {
    (void)state;
    int fillers[FILLERS];
    int silent = listen_as_address(0, 0);
    address_count = 1;
    silence(0, fillers);

    deadline_t start = deadline_after_ms(0);
    bool timed_out = false;
    assert_int_equal(io_connect("test", "80", deadline_after_ms(300), &timed_out), -1);
    assert_true(timed_out);
    assert_true(deadline_after_ms(0) - start >= 290);

    close_all(fillers, FILLERS);
    close(silent);
}

static void test_refused_connection_is_not_a_timeout(void** state) {
    (void)state;
    close(listen_as_address(0, 0));  // nothing listens there any more
    address_count = 1;

    bool timed_out = false;
    assert_int_equal(io_connect("test", "80", deadline_after_ms(1000), &timed_out), -1);
    assert_false(timed_out);
}

int main(void) {
    const struct CMUnitTest tests[] = {
        cmocka_unit_test(test_silent_first_address_leaves_time_for_the_second),
        cmocka_unit_test(test_only_silent_addresses_time_out),
        cmocka_unit_test(test_refused_connection_is_not_a_timeout),
    };
    return cmocka_run_group_tests(tests, NULL, NULL);
}
