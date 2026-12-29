CC ?= cc
CFLAGS = -std=c99 -O2 -Wall -Wextra -Wpedantic -Werror -Isrc
SAN_FLAGS = -std=c99 -O1 -g -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc
LDLIBS = -lm

.PHONY: all test san clean

all: build/lb-check

build:
	mkdir -p build

build/lb-check: src/main.c src/loop_breaker.c src/loop_breaker.h | build
	$(CC) $(CFLAGS) src/main.c src/loop_breaker.c -o $@ $(LDLIBS)

build/test_loop_breaker: tests/test_loop_breaker.c src/loop_breaker.c src/loop_breaker.h | build
	$(CC) $(CFLAGS) tests/test_loop_breaker.c src/loop_breaker.c -o $@ $(LDLIBS)

test: all build/test_loop_breaker
	./build/test_loop_breaker
	@printf 'OK\n' | ./build/lb-check --quiet
	@python3 -c 'import sys; sys.stdout.buffer.write("ه".encode()*40)' | ./build/lb-check --quiet ; test $$? -eq 2

san: | build
	$(CC) $(SAN_FLAGS) tests/test_loop_breaker.c src/loop_breaker.c -o build/test_loop_breaker_san $(LDLIBS)
	./build/test_loop_breaker_san

clean:
	rm -rf build
