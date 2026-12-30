# Entry point for the whole repo. Each folder also has its own Makefile;
# proxy_server/Makefile has the sanitizer, coverage and Valgrind targets.
#
#   make        build the proxy (and librequest, which it links)
#   make test   run every proxy and library test (needs cmocka and Python 3)
#   make clean  remove build output

all:
	$(MAKE) -C proxy_server

test:
	$(MAKE) -C librequest test
	$(MAKE) -C proxy_server test

clean:
	$(MAKE) -C proxy_server clean

.PHONY: all test clean
