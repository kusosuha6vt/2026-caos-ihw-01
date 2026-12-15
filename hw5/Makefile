CC ?= cc
CFLAGS ?= -O2 -g
CPPFLAGS += -Iinclude -D_POSIX_C_SOURCE=200809L
CFLAGS += -std=c11 -Wall -Wextra -Werror -Wpedantic -Wstrict-prototypes -Wmissing-prototypes

BUILD_DIR := build

CORE_SRCS := src/config.c src/logger.c src/model.c src/net.c
CORE_OBJS := $(addprefix $(BUILD_DIR)/,$(CORE_SRCS:.c=.o))

TARGET_SERVER   := gallery_server
TARGET_WATCHMAN := gallery_watchman
TARGET_VISITOR  := gallery_visitor
TARGET_OBSERVER := gallery_observer
TARGET_PTEST    := $(BUILD_DIR)/proto_test

TARGETS := $(TARGET_SERVER) $(TARGET_WATCHMAN) $(TARGET_VISITOR) $(TARGET_OBSERVER)

.PHONY: all clean test test-linux test-distributed run demo-reconnect help

all: $(TARGETS)

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(TARGET_SERVER): $(CORE_OBJS) $(BUILD_DIR)/app/server_main.o
	$(CC) $(LDFLAGS) -o $@ $^

$(TARGET_WATCHMAN): $(CORE_OBJS) $(BUILD_DIR)/app/watchman_main.o
	$(CC) $(LDFLAGS) -o $@ $^

$(TARGET_VISITOR): $(CORE_OBJS) $(BUILD_DIR)/app/visitor_main.o
	$(CC) $(LDFLAGS) -o $@ $^

$(TARGET_OBSERVER): $(CORE_OBJS) $(BUILD_DIR)/app/observer_main.o
	$(CC) $(LDFLAGS) -o $@ $^

$(TARGET_PTEST): $(CORE_OBJS) $(BUILD_DIR)/tests/proto_test.o
	$(CC) $(LDFLAGS) -o $@ $^

run: all
	bash scripts/run_local.sh

demo-reconnect: all
	bash scripts/demo_reconnect.sh

test: all $(TARGET_PTEST)
	./$(TARGET_PTEST)
	bash tests/run_tests.sh

test-linux:
	docker run --rm --init -v "$$PWD:/work/hw5" -w /work/hw5 ihw-hw2:local \
		bash -c 'make clean && make test && make clean'

test-distributed:
	bash scripts/test_distributed.sh

clean:
	rm -rf $(BUILD_DIR) $(TARGETS) *.log

help:
	@echo "make                  - собрать UDP-приложения gallery_server, gallery_watchman, gallery_visitor, gallery_observer"
	@echo "make run              - локальный UDP-прогон с наблюдателем (scripts/run_local.sh)"
	@echo "make demo-reconnect   - демонстрация отключения и переподключения UDP-клиентов"
	@echo "make test             - модульный тест UDP-слоя + интеграционные автотесты"
	@echo "make test-linux       - сборка и прогон make test в Linux-контейнере Docker"
	@echo "make test-distributed - распределённый UDP-тест в 5 разных Linux-контейнерах Docker"
	@echo "make clean            - удалить build/, бинарники и *.log"

-include $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
