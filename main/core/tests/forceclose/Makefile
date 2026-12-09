# Host test for the force-close hold logic (no ESP-IDF needed): make test
CC ?= cc
test: build/test_forceclose
	./build/test_forceclose
build/test_forceclose: test_forceclose.c ../../os_forceclose.c ../../os_forceclose.h
	mkdir -p build
	$(CC) -std=c11 -Wall -Wextra -fsanitize=address,undefined -o $@ test_forceclose.c ../../os_forceclose.c
clean:
	rm -rf build
.PHONY: test clean
