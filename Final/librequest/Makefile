# librequest: a mutex/condvar request queue plus a worker thread pool.
#
#   make        build lib/librequest.a
#   make test   build and run the cmocka unit tests (needs libcmocka-dev)
#   make clean  remove build output

CC      = gcc
AR      = ar
CFLAGS  = -Wall -Wextra -Wshadow -Wconversion -O2 -g -fPIE \
          -fstack-protector-strong $(EXTRA_CFLAGS) -Iinclude -Isrc

SRCS    = src/queue.c src/thread_pool.c src/worker_thread.c
OBJS    = $(SRCS:src/%.c=build/%.o)
LIB     = lib/librequest.a
TEST    = build/test_librequest

all: $(LIB)

$(LIB): $(OBJS) | lib
	$(AR) rcs $@ $^

build/%.o: src/%.c include/*.h src/*.h | build
	$(CC) $(CFLAGS) -c $< -o $@

# Real threads and real mutexes, built with ThreadSanitizer so a data race
# fails the tests.
$(TEST): tests/test_queue.c $(SRCS) include/*.h src/*.h | build
	$(CC) $(CFLAGS) -fsanitize=thread tests/test_queue.c $(SRCS) -o $@ -lcmocka -lpthread

test: $(TEST)
	./$(TEST)

build lib:
	mkdir -p $@

clean:
	rm -rf build lib

.PHONY: all test clean
