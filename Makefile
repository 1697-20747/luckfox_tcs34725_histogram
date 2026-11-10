# Host build (Mac or Linux PC) for testing with --sim, and the unit tests.
# The board binary is built by tools/build.sh (Luckfox SDK toolchain in Docker).
CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter
SRC = src/tcs_logger.c src/tcs34725.c src/as7343.c src/hist.c

all: build/tcs_logger

build/tcs_logger: $(SRC) src/*.h
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRC) -lpthread -lm

build/test_math: tests/test_math.c src/tcs34725.c src/hist.c src/*.h
	@mkdir -p build
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_math.c src/tcs34725.c src/hist.c -lm

test: build/test_math
	./build/test_math

# Run the logger with the simulated sensor: http://localhost:8081/
sim: build/tcs_logger
	./build/tcs_logger --sim --www www --logdir data/sim

clean:
	rm -rf build

.PHONY: all test sim clean
