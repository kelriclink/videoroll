CC ?= cc
CPPFLAGS += -Iinclude -Ithird_party/yyjson/src -DVR_VERSION=\"0.1.0\"
CFLAGS ?= -O2 -g
CFLAGS += -std=c17 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wstrict-prototypes
BUILD_DIR ?= build

ifeq ($(VR_WITH_BACKEND_LIBRARIES),1)
CPPFLAGS += $(shell pkg-config --cflags libpq libwebsockets libcurl openssl icu-uc) -DVR_HAVE_BACKEND_LIBRARIES
CFLAGS += -pthread
LDLIBS += $(shell pkg-config --libs libpq libwebsockets libcurl openssl icu-uc) -pthread
endif

SOURCES := \
	src/main.c \
	src/app/config.c \
	src/app/error.c \
	src/contracts/legacy_routes.c \
	src/contracts/path_match.c \
	src/infra/json.c \
	third_party/yyjson/src/yyjson.c

ifeq ($(VR_WITH_BACKEND_LIBRARIES),1)
SOURCES += src/http/server.c src/infra/db/postgres.c src/infra/crypto/openssl.c src/infra/crypto/secret_compat.c src/infra/net/trusted_proxy.c src/infra/net/curl_runtime.c src/infra/storage/safe_read.c src/app/auth.c src/services/admin_auth.c src/services/alerts.c src/services/ai_usage.c src/services/management.c src/services/render_management.c src/services/render_recovery.c src/services/worker_claim.c src/services/worker_completion.c src/services/worker_failure.c src/services/worker_output_upload.c src/services/settings_read.c src/services/settings_review.c src/services/settings_youtube.c src/services/settings_write.c src/services/task_read.c src/services/youtube_home_feed.c src/services/youtube_home_scan.c src/services/youtube_sources.c src/services/remote_auto_youtube.c
SOURCES += src/services/storage_retention.c
SOURCES += src/services/subtitle_jobs.c src/services/subtitle_request.c src/services/subtitle_resume.c src/services/subtitle_retranslate.c src/services/download_reuse.c src/services/download_progress.c
SOURCES += src/app/abandoned_upload_gc.c
SOURCES += src/app/bili_auto_append.c src/services/terminal_youdub.c src/app/social_handoff.c src/app/worker_group.c
SOURCES += src/app/render_receipt_worker.c src/app/youtube_home_worker.c src/services/outbox_audit.c
SOURCES += src/app/youtube_subscription_worker.c
SOURCES += src/app/outbox_adopt.c
endif
OBJECTS := $(SOURCES:%.c=$(BUILD_DIR)/%.o)
TARGET := $(BUILD_DIR)/videoroll-c

.PHONY: all clean
all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) $(CFLAGS) $(OBJECTS) $(LDLIBS) -o $@

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)
