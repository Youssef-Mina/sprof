# sprof - sampling profiler
#
#   make            build sprof and the example programs
#   make test       run the automatic tests
#   make asan       build sprof with AddressSanitizer  [L4]
#   make clean

CC      ?= gcc
CFLAGS  ?= -std=c11 -O2 -g -Wall -Wextra -Werror -fno-omit-frame-pointer
LDLIBS  := -lm

SRC := src/main.c src/tracer.c src/unwind.c src/symbols.c src/profile.c \
       src/report.c src/util.c
OBJ := $(SRC:.c=.o)

# The examples are built WITH frame pointers so sprof can walk their stacks.
EX_CFLAGS := -O1 -g -fno-omit-frame-pointer
EXAMPLES  := examples/hot examples/threads examples/server

all: sprof $(EXAMPLES)

# Compile each .c into a .o, then link them together [L1/L2: compiler,
# assembler, linker].
sprof: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c src/*.h
	$(CC) $(CFLAGS) -c -o $@ $<

examples/hot: examples/hot.c
	$(CC) $(EX_CFLAGS) -o $@ $<

examples/threads: examples/threads.c
	$(CC) $(EX_CFLAGS) -pthread -o $@ $<

examples/server: examples/server.c
	$(CC) $(EX_CFLAGS) -o $@ $<

test: all
	./tests/run_tests.sh

asan:
	$(MAKE) clean
	$(MAKE) CFLAGS="-std=c11 -O1 -g -Wall -Wextra -fno-omit-frame-pointer -fsanitize=address,undefined" all

clean:
	rm -f sprof $(OBJ) $(EXAMPLES) *.folded report.txt
	rm -rf tests/out

.PHONY: all test asan clean
