#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "http_proxy.h"
#include "net_io.h"
#include "proc_status.h"
#include "queue.h"
#include "thread_pool.h"

#define DEFAULT_ADDRESS "127.0.0.1"  // this machine only
#define DEFAULT_PORT "8080"
#define DEFAULT_QUEUE_CAPACITY 128  // connections waiting for a worker
#define MAX_QUEUE_CAPACITY 4096
#define MAX_TIMEOUT_SECONDS 3600

// How long requests in progress get to finish after Ctrl-C.
#define SHUTDOWN_GRACE_MS 5000

struct options {
    const char* address;
    const char* port;
    int queue_capacity;
    int timeout_seconds;
    int num_threads;
};

static volatile sig_atomic_t keep_running = 1;

// Only async-signal-safe work here: set the flag. ppoll() then fails with
// EINTR and the main loop shuts everything down.
static void handle_shutdown(int sig) {
    (void)sig;
    keep_running = 0;
}

static void usage(FILE* out, const char* program) {
    fprintf(out,
            "Usage: %s [-h] [-b address] [-p port] [-q queue] [-t seconds] <num_threads 1-%d>\n"
            "  -h  show this help\n"
            "  -b  numeric address to listen on (default %s: this machine only)\n"
            "  -p  port to listen on, 0 to pick a free one (default %s)\n"
            "  -q  connections that may wait for a worker, 1-%d (default %d)\n"
            "  -t  seconds to wait for a silent client or server, 1-%d (default %d)\n",
            program, MAX_WORKER_THREADS, DEFAULT_ADDRESS, DEFAULT_PORT, MAX_QUEUE_CAPACITY,
            DEFAULT_QUEUE_CAPACITY, MAX_TIMEOUT_SECONDS, io_timeout_seconds());
}

static bool parse_int(const char* text, int low, int high, int* value) {
    char* end;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno != 0 || parsed < low || parsed > high) {
        fprintf(stderr, "Invalid number '%s' (must be %d-%d)\n", text, low, high);
        return false;
    }
    *value = (int)parsed;
    return true;
}

static bool parse_options(int argc, char* argv[], struct options* opts) {
    int port;
    int opt;
    while ((opt = getopt(argc, argv, "hb:p:q:t:")) != -1) {
        bool ok = true;
        switch (opt) {
            case 'h':
                usage(stdout, argv[0]);
                exit(EXIT_SUCCESS);
            case 'b':
                opts->address = optarg;
                break;
            case 'p':
                ok = parse_int(optarg, 0, 65535, &port);
                opts->port = optarg;
                break;
            case 'q':
                ok = parse_int(optarg, 1, MAX_QUEUE_CAPACITY, &opts->queue_capacity);
                break;
            case 't':
                ok = parse_int(optarg, 1, MAX_TIMEOUT_SECONDS, &opts->timeout_seconds);
                break;
            default:
                ok = false;
        }
        if (!ok) return false;
    }
    return optind == argc - 1 &&
           parse_int(argv[optind], 1, MAX_WORKER_THREADS, &opts->num_threads);
}

static bool is_loopback(const struct sockaddr_storage* addr) {
    if (addr->ss_family == AF_INET) {
        const struct sockaddr_in* v4 = (const struct sockaddr_in*)addr;
        return ntohl(v4->sin_addr.s_addr) >> 24 == 127;
    }
    const struct sockaddr_in6* v6 = (const struct sockaddr_in6*)addr;
    return addr->ss_family == AF_INET6 && IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr);
}

/// @param bound set to the address actually bound, including a picked port
/// @return a non-blocking listening socket, or -1 after printing why
static int create_listen_socket(const struct options* opts, struct sockaddr_storage* bound) {
    struct addrinfo hints = {0};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;

    struct addrinfo* ai;
    int rc = getaddrinfo(opts->address, opts->port, &hints, &ai);
    if (rc != 0) {
        fprintf(stderr, "Invalid address '%s': %s\n", opts->address, gai_strerror(rc));
        return -1;
    }

    int on = 1;
    socklen_t len = sizeof(*bound);
    int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0 ||
        bind(fd, ai->ai_addr, ai->ai_addrlen) < 0 || listen(fd, SOMAXCONN) < 0 ||
        getsockname(fd, (struct sockaddr*)bound, &len) < 0) {
        fprintf(stderr, "Cannot listen on %s port %s: %s\n", opts->address, opts->port,
                strerror(errno));
        if (fd >= 0) close(fd);
        fd = -1;
    }
    freeaddrinfo(ai);
    return fd;
}

/// @brief Hands a connection to the workers, or answers 503 if too many are
/// waiting already.
static void dispatch(queue_t* que, int client_fd) {
    int* arg = malloc(sizeof(*arg));
    request_t* request = malloc(sizeof(*request));
    if (arg != NULL && request != NULL) {
        *arg = client_fd;
        request->arg = arg;
        request->work_fn = handle_client_request_thread;
        if (queue_try_enqueue(que, request)) {
            return;
        }
    }
    free(arg);
    free(request);
    fprintf(stderr, "Overloaded; answered 503\n");
    http_proxy_reject_overloaded(client_fd);
}

/// @brief Accepts connections until SIGINT or SIGTERM arrives.
/// @param wait_mask signal mask to wait with; the shutdown signals are
/// blocked at every other moment. A signal that arrives just before the wait
/// therefore interrupts it, instead of being missed until the next client.
static void accept_loop(int listen_fd, queue_t* que, const sigset_t* wait_mask) {
    bool failing = false;
    while (keep_running) {
        struct pollfd pfd = {.fd = listen_fd, .events = POLLIN};
        if (ppoll(&pfd, 1, NULL, wait_mask) < 0) {
            if (errno == EINTR) continue;  // the condition re-checks keep_running
            perror("ppoll");
            return;
        }

        int client_fd = accept4(listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd >= 0) {
            failing = false;
            dispatch(que, client_fd);
        } else if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
            // The connection stays pending, so ppoll would return at once and
            // spin. Pause to let workers free something, and report it once.
            if (!failing) {
                perror("accept (retrying)");
                failing = true;
            }
            struct timespec pause = {.tv_nsec = 100 * 1000000L};
            nanosleep(&pause, NULL);
        } else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) {
            perror("accept");
        }
    }
}

static void print_banner(const struct sockaddr_storage* bound, const struct options* opts) {
    char host[NI_MAXHOST], port[NI_MAXSERV];
    if (getnameinfo((const struct sockaddr*)bound, sizeof(*bound), host, sizeof(host), port,
                    sizeof(port), NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return;
    }
    fprintf(stderr, "Listening on %s port %s with %d threads.\n", host, port, opts->num_threads);
    if (is_loopback(bound)) {
        fprintf(stderr, "Status page: curl http://localhost:%s/proxy-status\n", port);
    } else {
        fprintf(stderr, "WARNING: anyone who can reach this address can send requests through "
                        "this proxy,\nincluding to servers only this machine can reach. "
                        "The status page is off.\n");
    }
}

int main(int argc, char* argv[]) {
    struct options opts = {
        .address = DEFAULT_ADDRESS,
        .port = DEFAULT_PORT,
        .queue_capacity = DEFAULT_QUEUE_CAPACITY,
        .timeout_seconds = io_timeout_seconds(),
    };
    if (!parse_options(argc, argv, &opts)) {
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
    io_set_timeout(opts.timeout_seconds);

    // Write each log line as it happens, even to a file or pipe. If whatever
    // reads the log goes away, lose the log rather than the whole proxy.
    setvbuf(stdout, NULL, _IOLBF, BUFSIZ);
    signal(SIGPIPE, SIG_IGN);

    // ch 3: stdin/out/err, the listening socket and the connection being
    // accepted, then two per worker and one per waiting connection.
    setup_resource_limits(5 + 2 * opts.num_threads + opts.queue_capacity);

    // Block SIGINT/SIGTERM before creating workers so they inherit the mask
    // and the signal is always delivered to the main (accepting) thread.
    sigset_t shutdown_sigs, wait_mask;
    sigemptyset(&shutdown_sigs);
    sigaddset(&shutdown_sigs, SIGINT);
    sigaddset(&shutdown_sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &shutdown_sigs, &wait_mask);
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    struct sigaction sa = {0};
    sa.sa_handler = handle_shutdown;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    struct sockaddr_storage bound = {0};
    int listen_fd = create_listen_socket(&opts, &bound);
    if (listen_fd < 0) {
        return EXIT_FAILURE;
    }
    http_proxy_enable_status_page(is_loopback(&bound));

    queue_t* que = queue_init((size_t)opts.queue_capacity);
    thread_pool_t* pool = que ? thread_pool_init(que, opts.num_threads) : NULL;
    if (pool == NULL) {
        perror("Cannot start the workers");
        queue_destroy(que);
        close(listen_fd);
        return EXIT_FAILURE;
    }

    print_banner(&bound, &opts);
    accept_loop(listen_fd, que, &wait_mask);

    // Shutdown: stop accepting, let workers drain the queue, then clean up.
    fprintf(stderr, "\nShutting down...\n");
    close(listen_fd);
    io_begin_shutdown(SHUTDOWN_GRACE_MS);
    queue_close(que);           // wakes all workers; they exit once the queue is empty
    thread_pool_destroy(pool);  // joins every worker
    queue_destroy(que);
    return EXIT_SUCCESS;
}
