CC ?= cc
CFLAGS ?= -O2 -g
CPPFLAGS += -Iinclude -D_POSIX_C_SOURCE=200809L
CFLAGS += -std=c11 -Wall -Wextra -Werror -Wpedantic -Wstrict-prototypes -Wmissing-prototypes

UNAME_S := $(shell uname -s)
LDLIBS := -pthread
ifeq ($(UNAME_S),Linux)
LDLIBS += -lrt
endif

BUILD_DIR := build

CORE_SRCS := src/config.c src/logger.c src/model.c
SHM_SRCS  := src/ipc_shm.c src/shm_actors.c
FIFO_SRCS := src/ipc_fifo.c

CORE_OBJS := $(addprefix $(BUILD_DIR)/,$(CORE_SRCS:.c=.o))
SHM_OBJS  := $(addprefix $(BUILD_DIR)/,$(SHM_SRCS:.c=.o))
FIFO_OBJS := $(addprefix $(BUILD_DIR)/,$(FIFO_SRCS:.c=.o))

TARGET_4_5       := gallery_4_5
TARGET_6         := gallery_6
TARGET_7_8_WATCH := gallery_7_8_watchman
TARGET_7_8_VISIT := gallery_7_8_visitor
TARGET_9_WATCH   := gallery_9_watchman
TARGET_9_VISIT   := gallery_9_visitor

TARGETS := $(TARGET_4_5) $(TARGET_6) \
           $(TARGET_7_8_WATCH) $(TARGET_7_8_VISIT) \
           $(TARGET_9_WATCH) $(TARGET_9_VISIT)

.PHONY: all clean cleanipc test help

all: $(TARGETS)

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

$(BUILD_DIR)/app/forked_4_5.o: app/forked_main.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGALLERY_NAMED_SEM=0 -MMD -MP -c $< -o $@

$(BUILD_DIR)/app/forked_6.o: app/forked_main.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DGALLERY_NAMED_SEM=1 -MMD -MP -c $< -o $@

# 4-5 баллов: родитель + дочерние, SHM + неименованные POSIX-семафоры
$(TARGET_4_5): $(CORE_OBJS) $(SHM_OBJS) $(BUILD_DIR)/app/forked_4_5.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# 6 баллов: родитель + дочерние, SHM + именованные POSIX-семафоры
$(TARGET_6): $(CORE_OBJS) $(SHM_OBJS) $(BUILD_DIR)/app/forked_6.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# 7-8 баллов: независимые процессы, SHM + именованные POSIX-семафоры
$(TARGET_7_8_WATCH): $(CORE_OBJS) $(SHM_OBJS) $(BUILD_DIR)/app/watchman_7_8.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_7_8_VISIT): $(CORE_OBJS) $(SHM_OBJS) $(BUILD_DIR)/app/visitor_7_8.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

# >8 баллов: независимые процессы, POSIX FIFO + именованные POSIX-семафоры (без SHM)
$(TARGET_9_WATCH): $(CORE_OBJS) $(FIFO_OBJS) $(BUILD_DIR)/app/watchman_9.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(TARGET_9_VISIT): $(CORE_OBJS) $(FIFO_OBJS) $(BUILD_DIR)/app/visitor_9.o
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

test: all
	bash tests/run_tests.sh

cleanipc:
	@rm -f /dev/shm/g_* /dev/shm/sem.g_* /dev/shm/sem.g9_* /tmp/gal9_*.fifo 2>/dev/null || true
	@echo "Остатки IPC-ресурсов удалены."

clean:
	rm -rf $(BUILD_DIR) $(TARGETS) *.log

help:
	@echo "make           - собрать все 6 исполняемых файлов (уровни 4-5, 6, 7-8, >8)"
	@echo "make test      - запустить набор автотестов (tests/run_tests.sh)"
	@echo "make clean     - удалить build/ и бинарники"
	@echo "make cleanipc  - удалить остатки SHM, семафоров и FIFO после аварийного сбоя"

-include $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
