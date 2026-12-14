CC = gcc
CFLAGS = -Wall -Wextra -Werror -Iinclude -MMD -MP -std=c11 -D_DEFAULT_SOURCE
LDFLAGS =

SRC_DIR = src
BUILD_DIR = build

MODEL_SRCS = $(SRC_DIR)/main.c \
             $(SRC_DIR)/config.c \
             $(SRC_DIR)/io.c \
             $(SRC_DIR)/rng.c \
             $(SRC_DIR)/simulation.c \
             $(SRC_DIR)/processes.c \
             $(SRC_DIR)/types.c \
             $(SRC_DIR)/network_udp_publish.c
MODEL_OBJS = $(MODEL_SRCS:$(SRC_DIR)/%.c=$(BUILD_DIR)/%.o)
UDP_SERVER_OBJS = $(BUILD_DIR)/udp_server_main.o $(BUILD_DIR)/udp_server.o
UDP_CLIENT_OBJS = $(BUILD_DIR)/udp_client_main.o $(BUILD_DIR)/udp_client.o
DEPS = $(MODEL_OBJS:.o=.d) $(UDP_SERVER_OBJS:.o=.d) $(UDP_CLIENT_OBJS:.o=.d)

.PHONY: all clean run run-udp test-udp check help

all: supermarket supermarket_udp_server supermarket_udp_client
	@echo "Build complete: UDP model, server and observer client"

supermarket: $(MODEL_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(MODEL_OBJS) $(LDFLAGS)

supermarket_udp_server: $(UDP_SERVER_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(UDP_SERVER_OBJS) $(LDFLAGS)

supermarket_udp_client: $(UDP_CLIENT_OBJS) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(UDP_CLIENT_OBJS) $(LDFLAGS)

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

clean:
	rm -rf $(BUILD_DIR) supermarket supermarket_udp_server supermarket_udp_client simulation.log
	@echo "Cleaned build artifacts"

run: run-udp

run-udp: all
	@chmod +x run_udp.sh
	./run_udp.sh

test-udp: all
	@chmod +x tests/run_udp_tests.sh
	@bash tests/run_udp_tests.sh

check: test-udp

help:
	@echo "Targets: all, clean, run, run-udp, test-udp, check"
	@echo "Model: ./supermarket <init|publisher-udp|cashier|generator|cleanup> [args]"
	@echo "UDP server: ./supermarket_udp_server [bind_ip] [port]"
	@echo "UDP observer: ./supermarket_udp_client <server_ip> <server_port> [bind_ip] [local_port] [name]"

-include $(DEPS)
