# Builds with cc and the 2011 C standard only: no dependency, no network. Every target compiles and links every file again (FORCE), so a
# source changed in the same second as the last build is never missed.
CC = cc
CFLAGS = -std=c11 -Wall -Wextra -Werror -pedantic -O1 -Iinclude
OBJECTS = build/board.o build/rules.o build/render.o build/computer.o

.PHONY: test ttt clean FORCE

test: build/test_ttt
	./build/test_ttt

ttt: build/ttt

build/test_ttt: $(OBJECTS) build/test_ttt.o FORCE
	$(CC) $(CFLAGS) -o $@ $(OBJECTS) build/test_ttt.o

build/ttt: $(OBJECTS) build/main.o FORCE
	$(CC) $(CFLAGS) -o $@ $(OBJECTS) build/main.o

build/%.o: src/%.c include/ttt.h FORCE | build
	$(CC) $(CFLAGS) -c -o $@ $<

build/test_ttt.o: tests/test_ttt.c include/ttt.h FORCE | build
	$(CC) $(CFLAGS) -c -o $@ tests/test_ttt.c

build:
	mkdir -p build

clean:
	rm -rf build

FORCE:
