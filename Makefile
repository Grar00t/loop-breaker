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
	@printf 'data: {"choices":[{"delta":{"content":"Valid Arabic: \\u0627\\u062e\\u062a\\u0628\\u0627\\u0631"}}]}\n\ndata: [DONE]\n' | ./build/lb-check --sse --quiet
	@python3 -c 'for _ in range(20): print("data: {\"choices\":[{\"delta\":{\"content\":\"\\u0647\\u06c1\"}}]}")' | ./build/lb-check --sse --quiet ; test $$? -eq 2
	@python3 -c 'for _ in range(5): print("data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"0123456789\"}}]}")' | ./build/lb-check --sse --think-budget 20 --quiet ; test $$? -eq 2
	@printf 'x' | ./build/lb-check --streak -5 --quiet 2>/dev/null ; test $$? -eq 1

san: | build
	$(CC) $(SAN_FLAGS) tests/test_loop_breaker.c src/loop_breaker.c -o build/test_loop_breaker_san $(LDLIBS)
	./build/test_loop_breaker_san
	$(CC) $(SAN_FLAGS) src/main.c src/loop_breaker.c -o build/lb-check-san $(LDLIBS)
	@python3 -c 'for _ in range(20): print("data: {\"choices\":[{\"delta\":{\"content\":\"\\u0647\\u06c1\"}}]}")' | ./build/lb-check-san --sse --quiet ; test $$? -eq 2

clean:
	rm -rf build
