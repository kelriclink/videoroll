CC ?= cc
CPPFLAGS += -Iinclude -Ithird_party/yyjson/src -DVR_VERSION=\"0.1.0\"
CFLAGS ?= -O2 -g
CFLAGS += -std=c17 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes
BUILD_DIR ?= build

TARGET := $(BUILD_DIR)/videoroll-c

.PHONY: all clean
all: $(TARGET)

ifeq ($(VR_WITH_BACKEND_LIBRARIES),1)
# The merged workers and SQLx manifest share the full CMake source list.
# Keep the dependency-free build below usable without CMake.
.PHONY: $(TARGET)
$(TARGET):
	cmake -S . -B "$(BUILD_DIR)/backend" -DVR_WITH_BACKEND_LIBRARIES=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo
	+cmake --build "$(BUILD_DIR)/backend" --target videoroll-c
	cmake -E copy_if_different "$(BUILD_DIR)/backend/videoroll-c" "$@"
else
SOURCES := \
	src/main.c \
	src/app/config.c \
	src/app/error.c \
	src/contracts/legacy_routes.c \
	src/contracts/path_match.c \
	src/infra/json.c \
	third_party/yyjson/src/yyjson.c

OBJECTS := $(SOURCES:%.c=$(BUILD_DIR)/%.o)

$(TARGET): $(OBJECTS)
	$(CC) $(CFLAGS) $(OBJECTS) $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
endif

clean:
	rm -rf $(BUILD_DIR)
