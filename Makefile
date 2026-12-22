# SPDX-License-Identifier: GPL-2.0-only
.POSIX:
# Older GNU make omits command-line definitions from MAKEFLAGS in POSIX mode.
MAKEFLAGS += $(MAKEOVERRIDES)

include META

GIT_HEAD := $(shell git rev-parse --verify HEAD 2>/dev/null)
GIT_REVISION := $(shell git rev-parse --short HEAD 2>/dev/null)
ifeq ($(BUILD_VERSION),)
override VERSION := $(shell git describe --tags --abbrev=0 HEAD 2>/dev/null)
GIT_VERSION_TAG := $(shell git rev-parse -q --verify 'refs/tags/$(VERSION)^{commit}' 2>/dev/null)
GIT_DIRTY := $(shell test -z "$$(git status --porcelain 2>/dev/null)" || printf '%s' '-dirty')
ifeq ($(GIT_HEAD),)
$(error a Git HEAD is required to derive the build version)
endif
ifeq ($(VERSION),)
$(error a reachable Git tag is required to derive the build version)
endif
ifeq ($(GIT_HEAD)$(GIT_DIRTY),$(GIT_VERSION_TAG))
BUILD_VERSION := $(VERSION)
else
BUILD_VERSION := $(firstword $(subst -, ,$(VERSION)))-$(GIT_REVISION)$(GIT_DIRTY)
endif
endif
# Publisher-enabled development applications always retain debug information.
ifneq ($(UPDATE_BASE_URL),)
ifneq ($(findstring -,$(BUILD_VERSION)),)
override DEBUG = 1
endif
endif
include config.mk

# Publisher opt-in; ordinary local and matrix builds have no updater.
UPDATE_BASE_URL ?=
UPDATE_TARGET ?=
ifneq ($(UPDATE_BASE_URL),)
ifeq ($(UPDATE_TARGET),)
ifeq ($(MAKECMDGOALS),)
$(error UPDATE_TARGET is required with UPDATE_BASE_URL)
endif
ifneq ($(filter-out prod-%,$(MAKECMDGOALS)),)
$(error UPDATE_TARGET is required for native goals with UPDATE_BASE_URL)
endif
endif
UPDATE_CHANNEL := $(if $(findstring -,$(BUILD_VERSION)),latest-dev,latest)
override CPPFLAGS += -DSNAJPAGENT_UPDATE_BASE='"$(UPDATE_BASE_URL)"' -DSNAJPAGENT_UPDATE_TARGET='"$(UPDATE_TARGET)"' -DSNAJPAGENT_UPDATE_URL='"$(UPDATE_BASE_URL)/$(UPDATE_CHANNEL)/$(NAME)-$(UPDATE_TARGET)$(if $(findstring windows-,$(UPDATE_TARGET)),.exe)"'
endif
VERSION_FLAG = -DSNAJPAGENT_VERSION='"$(BUILD_VERSION)"'
override CPPFLAGS += -DSNAJPAGENT_NAME='"$(NAME)"' $(VERSION_FLAG)
override CFLAGS += -pthread
override LDFLAGS += -pthread

# Poppler 25.10 changed BaseStream::makeSubStream to return unique_ptr and
# made the Object null constructor private.
# Poppler 26 also reshaped BaseStream::copy and SplashOutputDev. Detect each
# through the selected pkg-config so cross builds inspect their target Poppler,
# not the build host. configure records concrete 0 or 1 values.
PKG_CONFIG ?= pkg-config
ifeq ($(HAVE_POPPLER_NEW_API),auto)
POPPLER_NEW_API := $(shell $(PKG_CONFIG) --atleast-version=26 poppler >/dev/null 2>&1 && printf 1 || printf 0)
else ifeq ($(HAVE_POPPLER_NEW_API),0)
POPPLER_NEW_API := 0
else ifeq ($(HAVE_POPPLER_NEW_API),1)
POPPLER_NEW_API := 1
else
$(error HAVE_POPPLER_NEW_API must be auto, 0 (poppler to 25.x API) or 1 (poppler 26 API))
endif
override CPPFLAGS += -DHAVE_POPPLER_NEW_API=$(POPPLER_NEW_API)
ifeq ($(HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR),auto)
POPPLER_SUBSTREAM_UNIQUE_PTR := $(shell $(PKG_CONFIG) --atleast-version=25.10 poppler >/dev/null 2>&1 && printf 1 || printf 0)
else ifeq ($(HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR),0)
POPPLER_SUBSTREAM_UNIQUE_PTR := 0
else ifeq ($(HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR),1)
POPPLER_SUBSTREAM_UNIQUE_PTR := 1
else
$(error HAVE_POPPLER_SUBSTREAM_UNIQUE_PTR must be auto, 0 (legacy return) or 1 (unique_ptr return))
endif
override CPPFLAGS += -DHAVE_POPPLER_SUBSTREAM_UNIQUE_PTR=$(POPPLER_SUBSTREAM_UNIQUE_PTR)

BIN = $(NAME)
TARGET_OS := $(shell uname -s)
ifeq ($(TARGET_OS),FreeBSD)
override CPPFLAGS += -D__BSD_VISIBLE=1
override LDFLAGS += -lutil
endif
ifeq ($(TARGET_OS),OpenBSD)
override CPPFLAGS += -D_BSD_SOURCE
override LDFLAGS += -lutil
endif
ifeq ($(TARGET_OS),Darwin)
override CPPFLAGS += -D_DARWIN_C_SOURCE
CLIPBOARD_TEST_LIBS = -framework ApplicationServices
DEBUG_SYMBOLS = $(BIN).dSYM
else
DEBUG_SYMBOLS = debug-$(BIN)
endif
EVIDENCE_DIR ?= build/release-evidence/current-host
RELEASE_PLATFORMS ?= linux-x86_64 linux-aarch64 macos-x86_64 macos-arm64
RELEASE_EVIDENCE_DIRS ?=
LIVE_CONFIG ?= $(HOME)/.$(NAME)/config.ini
LIVE_WORKSPACE ?= $(CURDIR)
LIVE_RESULT_ROOT ?=
TMUX_TEST_ROOT ?= $(CURDIR)/build/tmux-test
PLATFORM_SRC = src/base64.c src/base.c src/platform.c src/term_host.c src/tmux.c src/session_host.c src/session_relay.c src/session_client.c src/wake.c src/net.c src/process_host.c src/metrics.c
COMMON_SRC = $(PLATFORM_SRC) src/config.c src/rules.c src/secret_source.c src/credential.c src/auth.c src/auth_http.c src/login.c src/secret.c src/instructions.c src/skills.c src/skills_manage.c src/skills_cli.c src/app_skills.c src/json.c src/wire.c src/context.c src/provider_retry.c src/http.c src/update.c src/provider.c src/model_cache.c src/tools.c src/tools_read.c src/irc.c src/irc_runtime.c src/sse.c src/responses.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/tools_patch.c src/tools_write.c src/history.c src/history_view.c src/term.c src/render.c src/render_prepare.c src/cli.c src/ui.c src/app_events.c src/app_irc_attention.c src/app_stream.c src/app_lifecycle.c src/app_compact.c src/app_provider.c src/top.c src/app.c
COMMON_SRC += src/convert.c src/tools_media.c src/media.c src/tools_document.c src/tools_audio.c src/app_media.c src/app_upload.c src/app_audio.c src/av.c src/pcm.c src/audio_device.c src/office.c src/office_package.c src/office_confine.c src/office_sheet.c src/voice.c src/voice_rtc.c src/app_voice.c
COMMON_SRC += src/upload_wire.c src/upload_md5.c src/screen_wire.c src/upload.c src/remote.c
COMMON_SRC += src/clipboard.c src/clipboard_transfer.c
COMMON_SRC += src/app_resume.c src/commands.c src/unicode.c src/presentation.c src/presentation_store.c
COMMON_SRC += src/ui_frontend.c
COMMON_SRC += src/store_convert.c src/send.c
COMMON_SRC += src/mcp.c src/mcp_http.c src/mcp_catalog.c src/mcp_snapshot.c src/mcp_auth.c src/mcp_cli.c
COMMON_SRC += src/irc_address.c src/app_irc.c src/edit_history.c
COMMON_SRC += src/vm.c src/stop_evidence.c
ifeq ($(WITH_VM),1)
ifeq ($(TARGET_OS),Linux)
COMMON_SRC += src/host_tool.c
endif
COMMON_SRC += src/session_view.c src/vm_connection.c src/vm_report.c
COMMON_SRC += src/vm_editor.c src/vm_selection.c src/vm_navigation.c
COMMON_SRC += src/vm_reader.c src/vm_search.c src/vm_grid.c src/vm_workspace.c src/vm_layout.c
COMMON_SRC += src/vm_input.c src/vm_text.c
COMMON_SRC += src/vm_public.c src/vm_source.c
COMMON_SRC += src/vm_transcript.c src/vm_document.c
COMMON_SRC += src/vm_terminal.c
COMMON_SRC += src/history_helper.c src/protected_turn.c
override CPPFLAGS += $(VTERM_CFLAGS)
override LDLIBS += $(VTERM_LIBS)
VM_TEST_BIN = tests/test_vm_reader tests/test_vm_grid tests/test_unicode tests/test_vm_workspace tests/test_vm_layout
VM_TEST_BIN += tests/test_vm_input tests/test_vm_text
VM_TEST_BIN += tests/test_vm_terminal_wire
VM_TEST_BIN += tests/test_vm_classic_state
VM_TEST_BIN += tests/test_vm_public
VM_TEST_BIN += tests/test_vm_transcript tests/test_vm_selection tests/test_vm_navigation
VM_TEST_BIN += tests/test_session_draft tests/test_session_direct
endif
BINARY_RUNTIME_SRC = src/store_optimize.c src/store_binary.c src/store_binary_wire.c \
    src/store_binary_event.c \
    src/store_binary_legacy.c src/store_binary_producer.c src/store_binary_index.c \
    src/store_binary_index_tree.c src/store_binary_checkpoint_index.c \
    src/store_binary_io.c src/store_binary_publish.c src/store_binary_sources.c \
    src/store_binary_checkpoint.c src/store_binary_checkpoint_text.c \
    src/store_binary_checkpoint_calls.c src/store_binary_checkpoint_processes.c \
    src/store_binary_checkpoint_inputs.c src/store_binary_checkpoint_payloads.c \
    src/store_binary_checkpoint_core.c src/store_binary_checkpoint_provider.c \
    src/store_binary_replay.c src/store_binary_checkpoint_closure.c
BINARY_RUNTIME_SRC += src/store_binary_import.c
COMMON_SRC += $(BINARY_RUNTIME_SRC)
COMMON_SRC += src/store_binary_context.c
COMMON_SRC += src/work_context.c src/app_work_context.c src/app_running.c
COMMON_OBJ = $(COMMON_SRC:.c=.o) $(PDF_OBJ) $(AUDIO_DEVICE_OBJ)
HEADERS = src/tmux.h src/session_host.h src/session_relay.h src/session_client.h src/snajpagent.h src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/config.h src/secret_source.h src/credential.h src/auth.h src/login.h src/secret.h src/instructions.h src/json.h src/snag_jansson.h src/snag_jansson_abi.h src/wire.h src/context.h src/provider_retry.h src/http.h src/update.h src/provider.h src/model_cache.h src/tools.h src/process_host.h src/tools_patch.h src/irc.h src/irc_internal.h src/sse.h src/responses.h src/turn.h src/store.h src/store_internal.h src/store_record.h src/term.h src/render.h src/cli.h src/app.h src/app_internal.h src/metrics.h src/top.h src/ui.h src/history.h src/history_view.h src/vm_reader.h src/vm_grid.h src/unicode.h src/unicode_tables.inc src/base64.h src/convert.h src/media.h src/rules.h src/tools_write.h src/tools_file.h
DEPFLAGS = -MMD -MP
HEADERS += src/session_view.h src/vm_connection.h src/vm_report.h
HEADERS += src/vm_editor.h src/vm_selection.h src/vm_navigation.h
HEADERS += src/vm_source.h
HEADERS += src/vm_search.h
HEADERS += $(wildcard src/store_binary*.h)
HEADERS += src/upload_wire.h src/upload_md5.h src/upload.h src/screen_wire.h src/remote.h
HEADERS += src/clipboard.h src/clipboard_transfer.h
HEADERS += src/vm_workspace.h
HEADERS += src/vm_layout.h
HEADERS += src/vm_input.h
HEADERS += src/vm_text.h
HEADERS += src/vm_public.h src/protected_turn.h
HEADERS += src/vm.h
HEADERS += src/vm_transcript.h src/vm_document.h src/vm_terminal.h
HEADERS += src/irc_address.h src/commands.h
HEADERS += src/skills.h src/work_context.h
HEADERS += src/audio_record.inc
FIXTURE_BIN = tests/$(NAME)-fixture
TEST_BIN = tests/snajpagent-transport tests/test_base tests/test_config tests/test_irc tests/test_instructions tests/test_skills tests/test_credential tests/test_sse tests/test_json tests/test_store_record tests/test_metrics $(VM_TEST_BIN) tests/test_rules tests/test_wire tests/test_responses tests/test_provider_retry tests/test_provider_transport tests/test_context tests/test_model_cache tests/test_render tests/test_turn tests/test_tools tests/test_store tests/test_write tests/test_upload_wire tests/test_clipboard tests/test_clipboard_transfer $(FIXTURE_BIN)
TEST_BIN += tests/test_json_abi
TEST_BIN += tests/test_ui_input tests/test_batch_poll
TEST_BIN += tests/test_voice_eval_driver
TEST_BIN += tests/test_app_skills
TEST_BIN += tests/test_audio_flac
TEST_BIN += tests/test_audio_backend
TEST_BIN += tests/test_miniaudio_resampling
BUILD_INPUTS = build/.build-inputs
VERSION_INPUT = build/.build-version
# Only these translation units embed the Git version or display identity.
VERSION_OBJS = config.o main.o mcp_http.o provider.o render.o update.o vm.o test_provider_transport.o
COMMON_CPPFLAGS = $(subst $(VERSION_FLAG),,$(CPPFLAGS))
OBJECT_CPPFLAGS = $(COMMON_CPPFLAGS) $(if $(filter $(notdir $@),$(VERSION_OBJS)),$(VERSION_FLAG))
FIXTURE_OBJ = $(addprefix tests/.fixture-obj/,$(COMMON_SRC:.c=.o) src/main.o tests/fixture_provider.o)
TRANSPORT_OBJ = $(addprefix tests/.transport-obj/,$(COMMON_SRC:.c=.o))
TEST_BIN += tests/test_irc_address
TEST_BIN += tests/test_irc_event
ifeq ($(WITH_VM),1)
TEST_BIN += tests/snajpagent-direct
endif
TEST_BIN += tests/test_irc_send

all: $(BIN)

src/history_helper.o src/main.o: src/history_helper.h
src/stop_evidence.o src/main.o: src/stop_evidence.h

.c.o:
	$(CC) $(OBJECT_CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) $(DEPFLAGS) -Isrc -c $< -o $@

src/pdf.o: src/pdf.cpp src/pdf.h src/base.h src/fs.h $(BUILD_INPUTS)
	$(CXX) $(CPPFLAGS) $(PDF_CFLAGS) $(CXXFLAGS) $(DEPFLAGS) -Isrc -c $< -o $@

src/miniaudio.o: src/miniaudio.c $(BUILD_INPUTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) -w $(DEPFLAGS) -Isrc -c $< -o $@

$(BIN): $(COMMON_OBJ) src/main.o
	@set -e; stage=$$(mktemp -d build/.link.XXXXXX); \
	trap 'rm -rf "$$stage"' 0 1 2 3 15; \
	$(CC) $(LDFLAGS) -o "$$stage/$(BIN)" $(COMMON_OBJ) src/main.o $(LDLIBS) $(CURL_LIBS); \
	if test '$(DEBUG)' = 0; then \
		if test '$(TARGET_OS)' = Darwin; then \
			$(DSYMUTIL) "$$stage/$(BIN)" -o "$$stage/$(DEBUG_SYMBOLS)"; \
			$(STRIP) -S -x "$$stage/$(BIN)"; \
		else \
			$(OBJCOPY) --only-keep-debug "$$stage/$(BIN)" "$$stage/$(DEBUG_SYMBOLS)"; \
			chmod 0644 "$$stage/$(DEBUG_SYMBOLS)"; \
			$(STRIP) --strip-all "$$stage/$(BIN)"; \
			$(OBJCOPY) --add-gnu-debuglink="$$stage/$(DEBUG_SYMBOLS)" "$$stage/$(BIN)"; \
		fi; \
		rm -rf '$(DEBUG_SYMBOLS)'; \
		mv "$$stage/$(DEBUG_SYMBOLS)" '$(DEBUG_SYMBOLS)'; \
	else \
		rm -rf '$(DEBUG_SYMBOLS)'; \
	fi; \
	mv "$$stage/$(BIN)" '$@'

ifeq ($(DEBUG),0)
ifeq ($(wildcard $(DEBUG_SYMBOLS)),)
$(BIN): FORCE
endif
endif

$(COMMON_OBJ) src/main.o $(TEST_BIN) $(FIXTURE_OBJ) $(TRANSPORT_OBJ) \
		tests/.transport-obj/src/main.o tests/.transport-obj/tests/test_provider_transport.o: $(BUILD_INPUTS)

$(filter $(addprefix src/,$(VERSION_OBJS)),$(COMMON_OBJ) src/main.o) \
		$(filter $(addprefix tests/.fixture-obj/src/,$(VERSION_OBJS)),$(FIXTURE_OBJ)) \
		$(filter $(addprefix tests/.transport-obj/src/,$(VERSION_OBJS)),$(TRANSPORT_OBJ)) \
		tests/.transport-obj/src/main.o tests/.transport-obj/tests/test_provider_transport.o: $(VERSION_INPUT)

tests/test_render: $(VERSION_INPUT)
ifneq ($(UPDATE_BASE_URL),)
# Some standalone tests compile the updater-enabled config.c directly.
$(filter-out $(FIXTURE_BIN) tests/snajpagent-transport tests/test_provider_transport,$(TEST_BIN)): $(VERSION_INPUT)
endif

src/app_voice.o build/voice-eval-app-voice.o tests/.fixture-obj/src/app_voice.o \
		tests/.transport-obj/src/app_voice.o: \
		src/speech_native.h src/app_voice_resident.inc

# Older GNU make (including macOS 3.81) can compare whole seconds. A changed
# stamp must be newer than objects from the previous invocation, even then.
publish_build_stamp = if ! cmp -s "$$tmp" '$@'; then \
	$(if $(filter 3.%,$(MAKE_VERSION)),sleep 1; touch "$$tmp";) \
	mv -f "$$tmp" '$@'; fi

$(BUILD_INPUTS): FORCE
	@mkdir -p build
	@set -e; tmp=$$(mktemp '$@.XXXXXX'); \
	trap 'rm -f "$$tmp"' 0 1 2 3 15; \
	{ \
		printf '%s\n' 'CC=$(CC)'; \
		printf '%s\n' 'DEBUG=$(DEBUG)'; \
		printf '%s\n' 'TARGET_OS=$(TARGET_OS)'; \
		printf '%s\n' 'STRIP=$(STRIP)'; \
		printf '%s\n' 'OBJCOPY=$(OBJCOPY)'; \
		printf '%s\n' 'DSYMUTIL=$(DSYMUTIL)'; \
		printf '%s\n' 'CPPFLAGS=$(COMMON_CPPFLAGS)'; \
		printf '%s\n' 'JANSSON_CFLAGS=$(JANSSON_CFLAGS)'; \
		printf '%s\n' 'CURL_CFLAGS=$(CURL_CFLAGS)'; \
		printf '%s\n' 'CFLAGS=$(CFLAGS)'; \
		printf '%s\n' 'CXX=$(CXX)' 'CXXFLAGS=$(CXXFLAGS)' 'PDF_CFLAGS=$(PDF_CFLAGS)'; \
		printf '%s\n' 'DEPFLAGS=$(DEPFLAGS)'; \
		printf '%s\n' 'LDFLAGS=$(LDFLAGS)'; \
		printf '%s\n' 'LDLIBS=$(LDLIBS)'; \
		printf '%s\n' 'CURL_LIBS=$(CURL_LIBS)'; \
		cksum Makefile config.mk META; \
	} >"$$tmp"; \
	$(publish_build_stamp)

$(VERSION_INPUT): FORCE
	@mkdir -p build
	@set -e; tmp=$$(mktemp '$@.XXXXXX'); \
	trap 'rm -f "$$tmp"' 0 1 2 3 15; \
	printf '%s\n' '$(BUILD_VERSION)' >"$$tmp"; \
	$(publish_build_stamp)

$(FIXTURE_BIN): $(FIXTURE_OBJ) $(PDF_OBJ) $(AUDIO_DEVICE_OBJ)
	$(CC) $(LDFLAGS) -o $@ $(filter %.o,$^) $(LDLIBS) $(CURL_LIBS)

tests/.fixture-obj/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(OBJECT_CPPFLAGS) -DSNAJPAGENT_TEST_FIXTURE=1 $(JANSSON_CFLAGS) $(CURL_CFLAGS) \
		$(CFLAGS) -O0 $(DEPFLAGS) -Isrc -c $< -o $@

tests/.transport-obj/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(OBJECT_CPPFLAGS) -DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS=1 $(JANSSON_CFLAGS) $(CURL_CFLAGS) \
		$(CFLAGS) $(DEPFLAGS) -Isrc -c $< -o $@

tests/test_base: src/pcm.c src/pcm.h $(PLATFORM_SRC) src/convert.c src/office_confine.c src/office.h src/session_host.h src/session_relay.h tests/test_base.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/process_host.h

tests/test_metrics: $(PLATFORM_SRC) src/base.c src/metrics.c tests/test_metrics.c src/base.h src/fs.h src/store.h src/metrics.h

tests/test_config: $(PLATFORM_SRC) src/config.c src/secret_source.c src/json.c src/rules.c tests/test_config.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/config.h src/secret_source.h src/rules.h

tests/test_irc: $(PLATFORM_SRC) src/json.c src/rules.c src/irc_event.c src/config.c src/secret_source.c src/irc.c src/irc_runtime.c tests/test_irc.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/config.h src/secret_source.h src/cli.h src/irc.h src/irc_internal.h src/snajpagent.h

tests/test_irc_send_core.o: src/irc.c $(HEADERS) $(BUILD_INPUTS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) -Isrc \
		-Dsnag_socket_send=snag_test_irc_socket_send -c src/irc.c -o $@

tests/test_irc_send: $(PLATFORM_SRC) src/json.c src/rules.c src/irc_event.c src/config.c src/secret_source.c tests/test_irc_send.c tests/test_irc_send_core.o $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS)

tests/test_credential: $(PLATFORM_SRC) src/credential.c src/secret_source.c tests/test_credential.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/credential.h src/secret_source.h

tests/test_instructions: $(PLATFORM_SRC) src/json.c src/instructions.c tests/test_instructions.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/json.h src/instructions.h

tests/test_skills: $(PLATFORM_SRC) src/json.c src/instructions.c src/skills.c tests/test_skills.c src/skills.h src/base.h src/fs.h src/json.h

tests/test_sse: $(PLATFORM_SRC) src/sse.c tests/test_sse.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/sse.h

tests/test_json: $(PLATFORM_SRC) src/json.c tests/test_json.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/json.h
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/json.c,$(filter %.c,$^)) $(LDLIBS)

tests/test_json_abi: $(PLATFORM_SRC) src/json.c tests/test_json.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-DSNAJPAGENT_FORCE_LOCAL_JANSSON_ABI=1 -o $@ \
		$(filter-out src/json.c,$(filter %.c,$^)) $(LDLIBS)

tests/test_store_record: $(PLATFORM_SRC) src/json.c src/store_record.c tests/test_store_record.c $(HEADERS) src/store_record.h

tests/test_write: $(PLATFORM_SRC) src/json.c src/media.c src/turn.c src/tools_patch.c src/tools_write.c tests/test_write.c $(HEADERS)

tests/test_rules: $(PLATFORM_SRC) src/json.c src/rules.c tests/test_rules.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/json.h src/rules.h

tests/test_wire: $(PLATFORM_SRC) src/json.c src/wire.c tests/test_wire.c src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/json.h src/snag_jansson.h src/snag_jansson_abi.h src/wire.h

tests/test_upload_wire: $(PLATFORM_SRC) src/json.c src/upload_wire.c src/upload_md5.c src/screen_wire.c src/upload.c tests/test_upload_wire.c src/upload_wire.h src/upload_md5.h src/screen_wire.h src/upload.h src/base64.h

tests/test_clipboard_transfer: $(PLATFORM_SRC) src/json.c src/clipboard.c \
		src/clipboard_transfer.c src/screen_wire.c tests/test_clipboard_transfer.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c,$^) $(LDLIBS)

tests/test_clipboard: $(PLATFORM_SRC) src/json.c src/clipboard.c tests/test_clipboard.c $(HEADERS)

tests/test_clipboard:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c,$^) $(LDLIBS) $(CLIPBOARD_TEST_LIBS)

tests/test_responses: $(COMMON_OBJ) tests/test_responses.c $(HEADERS)
tests/test_provider_retry: $(COMMON_OBJ) tests/test_provider_retry.c $(HEADERS)

tests/test_responses tests/test_provider_retry:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS) $(CURL_LIBS)

tests/test_audio_backend: tests/test_audio_backend.c src/audio_device.c src/audio_record.inc \
		src/miniaudio.c src/pcm.c src/base.c src/base64.c src/platform.c src/secret_source.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) \
		-DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS -Isrc -o $@ tests/test_audio_backend.c \
		src/pcm.c src/base.c src/base64.c src/platform.c src/secret_source.c $(LDLIBS)

tests/test_miniaudio_resampling: tests/test_miniaudio_resampling.c src/miniaudio.c \
		src/base.c src/base64.c src/platform.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) \
		-Isrc -o $@ tests/test_miniaudio_resampling.c \
		src/base.c src/base64.c src/platform.c $(LDLIBS)

tests/snajpagent-transport: $(TRANSPORT_OBJ) tests/.transport-obj/src/main.o $(PDF_OBJ) $(AUDIO_DEVICE_OBJ)

tests/test_provider_transport: $(TRANSPORT_OBJ) tests/.transport-obj/tests/test_provider_transport.o $(PDF_OBJ) $(AUDIO_DEVICE_OBJ)

tests/test_context: CPPFLAGS += $(PDF_CFLAGS)

tests/test_context tests/test_model_cache tests/test_store: $(BINARY_RUNTIME_SRC) src/work_context.c
tests/test_model_cache tests/test_store: src/skills.c src/context.c src/store_binary_context.c
tests/test_store: src/config.c src/rules.c src/secret_source.c \
    tests/fixture_store_legacy.h tests/fixture_store_history.h

tests/test_vm_reader tests/test_vm_transcript tests/test_vm_workspace: $(BINARY_RUNTIME_SRC) src/work_context.c
tests/test_vm_reader: tests/fixture_store_legacy.h
tests/test_vm_reader tests/test_vm_transcript tests/test_vm_workspace: src/skills.c src/context.c src/store_binary_context.c src/config.c src/rules.c src/secret_source.c src/wire.c

tests/test_context: tests/fixture_store_binary.h tests/fixture_store_legacy.h $(PLATFORM_SRC) src/config.c src/rules.c src/secret_source.c src/json.c src/instructions.c src/context.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/tools_media.c src/tools_document.c src/convert.c src/process_host.c src/av.c src/office.c src/office_package.c src/office_confine.c src/office_sheet.c tests/test_context.c $(HEADERS) $(PDF_OBJ) $(AUDIO_DEVICE_OBJ) src/store_binary_context.c src/store_binary_checkpoint_provider.c src/store_binary.c src/store_binary_wire.c src/store_binary_wire.h src/store_binary_event.c src/store_binary_legacy.c src/store_binary_replay.c src/store_binary_import.c src/store_binary_producer.c src/store_binary_sources.c src/store_binary_checkpoint.c src/store_binary_checkpoint_text.c src/store_binary_checkpoint_calls.c src/store_binary_checkpoint_processes.c src/store_binary_checkpoint_inputs.c src/store_binary_checkpoint_payloads.c src/store_binary_checkpoint_core.c tests/test_context_binary.c

tests/test_model_cache: $(PLATFORM_SRC) src/config.c src/rules.c src/secret_source.c src/json.c src/instructions.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/model_cache.c tests/test_model_cache.c $(HEADERS) src/store_binary_checkpoint.c src/store_binary_checkpoint_calls.c src/store_binary_checkpoint_processes.c src/store_binary_checkpoint_inputs.c src/store_binary_checkpoint_payloads.c src/store_binary_checkpoint_core.c src/store_binary_checkpoint_provider.c src/store_binary_replay.c

tests/test_render: $(BINARY_RUNTIME_SRC) src/work_context.c src/skills.c src/context.c src/store_binary_context.c \
    src/config.c src/rules.c src/instructions.c src/media.c src/turn.c src/store.c \
    src/store_record.c src/store_checkpoint.c src/store_lookup.c src/store_lifecycle.c

tests/test_render: $(PLATFORM_SRC) src/json.c src/wire.c src/secret_source.c src/history.c src/history_view.c src/term.c src/unicode.c src/render.c src/presentation.c src/presentation_store.c src/irc_event.c src/render_prepare.c tests/test_render.c \
		src/base.h src/fs.h src/term_host.h src/wake.h src/net.h src/json.h src/wire.h src/secret_source.h src/term.h src/term_host.h src/render.h src/snajpagent.h

tests/test_turn: $(PLATFORM_SRC) src/json.c src/media.c src/turn.c src/tools_read.c tests/test_turn.c $(HEADERS)

tests/test_tools: $(PLATFORM_SRC) src/json.c src/wire.c src/credential.c src/secret.c src/config.c src/rules.c src/secret_source.c src/media.c src/turn.c src/tools.c src/convert.c src/tools_read.c src/tools_patch.c tests/test_tools.c $(HEADERS)

tests/test_store: tests/fixture_store_binary.h $(PLATFORM_SRC) src/json.c src/instructions.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/store_binary.c src/store_binary_event.c src/store_binary_legacy.c src/store_binary_replay.c src/store_binary_import.c src/store_binary_producer.c src/store_binary_sources.c tests/test_store.c tests/test_store_binary.c tests/test_store_binary_receipt.c tests/test_store_binary_receipts_find.c src/store_binary_wire.c src/store_binary_wire.h tests/test_store_binary_wire.c tests/test_store_binary_tail.c tests/test_store_binary_event.c tests/test_store_binary_legacy.c tests/test_store_binary_replay.c src/store_binary_import.h src/store_binary_replay.h src/store_binary.h src/store_binary_event.h src/store_binary_legacy.h $(HEADERS) src/store_binary_checkpoint.c src/store_binary_checkpoint.h src/store_binary_checkpoint_text.c tests/test_store_binary_checkpoint.c tests/test_store_binary_controls.c tests/test_store_binary_texts.c src/store_binary_checkpoint_calls.c tests/test_store_binary_calls.c src/store_binary_checkpoint_processes.c tests/test_store_binary_processes.c src/store_binary_checkpoint_inputs.c tests/test_store_binary_inputs.c src/store_binary_checkpoint_payloads.c tests/test_store_binary_payloads.c src/store_binary_checkpoint_core.c tests/test_store_binary_core.c src/store_binary_checkpoint_provider.c

tests/test_vm_navigation: $(PLATFORM_SRC) src/json.c src/wire.c src/vm_source.c src/vm_navigation.c src/vm_search.c src/vm_text.c src/unicode.c tests/test_vm_navigation.c $(HEADERS)

tests/test_vm_selection: $(PLATFORM_SRC) src/json.c src/wire.c src/vm_source.c src/vm_selection.c src/vm_text.c src/unicode.c tests/test_vm_selection.c $(HEADERS)

tests/test_vm_grid: $(PLATFORM_SRC) src/json.c src/vm_grid.c src/vm_text.c src/unicode.c tests/test_vm_grid.c $(HEADERS)

tests/test_vm_text: $(PLATFORM_SRC) src/json.c src/vm_grid.c src/vm_text.c src/unicode.c tests/test_vm_text.c $(HEADERS)

tests/test_vm_layout: $(PLATFORM_SRC) src/json.c src/vm_layout.c tests/test_vm_layout.c $(HEADERS)

tests/test_vm_input: $(PLATFORM_SRC) src/json.c src/vm_input.c tests/test_vm_input.c $(HEADERS)

tests/test_vm_terminal_wire: $(filter-out src/vm_terminal.o,$(COMMON_OBJ)) src/vm_terminal.c tests/test_vm_terminal_wire.c $(HEADERS)

tests/test_vm_terminal_wire:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/vm_terminal.o,$(COMMON_OBJ)) tests/test_vm_terminal_wire.c $(LDLIBS) $(CURL_LIBS)

tests/test_vm_classic_state: $(filter-out src/vm.o,$(COMMON_OBJ)) src/vm.c tests/test_vm_classic_state.c $(HEADERS)

tests/test_vm_classic_state:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/vm.o,$(COMMON_OBJ)) tests/test_vm_classic_state.c $(LDLIBS) $(CURL_LIBS)

tests/test_irc_address: $(PLATFORM_SRC) src/json.c src/irc_address.c tests/test_irc_address.c $(HEADERS)

tests/test_irc_address:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c,$^) $(LDLIBS)

tests/test_irc_event: $(PLATFORM_SRC) src/json.c src/irc_event.c tests/test_irc_event.c $(HEADERS)

tests/test_irc_event:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c,$^) $(LDLIBS)

tests/test_unicode: $(PLATFORM_SRC) src/json.c src/unicode.c tests/test_unicode.c $(HEADERS)

src/unicode.o: src/unicode_tables.inc

tests/test_vm_reader: $(PLATFORM_SRC) src/json.c src/wire.c src/secret_source.c src/instructions.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/history_view.c src/vm_reader.c src/vm_public.c tests/test_vm_reader.c $(HEADERS)

tests/test_render tests/test_vm_reader tests/test_vm_transcript: src/edit_history.c
tests/test_vm_reader tests/test_vm_transcript: src/history.c src/term.c src/render.c src/render_prepare.c src/presentation.c src/vm_transcript.c src/vm_document.c src/vm_text.c src/unicode.c
tests/test_vm_reader tests/test_vm_transcript tests/test_vm_public: src/vm_source.c
tests/test_vm_reader: src/presentation_store.c src/commands.c src/vm_navigation.c src/vm_selection.c src/vm_connection.c src/vm_editor.c src/session_view.c src/vm_report.c src/vm_search.c

tests/test_vm_transcript: $(PLATFORM_SRC) src/json.c src/wire.c src/secret_source.c src/instructions.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/history_view.c src/vm_public.c tests/test_vm_transcript.c $(HEADERS)

tests/test_vm_public: $(PLATFORM_SRC) src/json.c src/wire.c src/secret_source.c src/history_view.c src/vm_public.c tests/test_vm_public.c $(HEADERS)

tests/test_vm_workspace: $(PLATFORM_SRC) src/json.c src/instructions.c src/media.c src/turn.c src/store.c src/store_record.c src/store_checkpoint.c src/irc_event.c src/store_lookup.c src/store_lifecycle.c src/vm_workspace.c tests/test_vm_workspace.c $(HEADERS)

tests/test_session_draft: $(filter-out src/session_view.o,$(COMMON_OBJ)) src/session_view.c tests/test_session_draft.c $(HEADERS)
tests/test_session_direct: $(COMMON_OBJ) tests/test_session_direct.c $(HEADERS)

tests/test_session_draft tests/test_session_direct:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/session_view.c,$(filter %.c %.o,$^)) $(LDLIBS) $(CURL_LIBS)

tests/snajpagent-direct: $(COMMON_OBJ) tests/direct_session.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) -Isrc \
		-c tests/direct_session.c -o build/direct_session.o
	$(CC) $(filter-out -municode,$(LDFLAGS)) -o $@ $(COMMON_OBJ) \
		build/direct_session.o $(LDLIBS) $(CURL_LIBS)

tests/test_store: src/store_binary_checkpoint_closure.c src/store_binary_checkpoint_provider.c
tests/test_context: src/skills.c src/store_binary_checkpoint_closure.c

tests/test_store: tests/test_store_binary_image.c
tests/test_store: src/store_binary_index.c src/store_binary_index.h tests/test_store_binary_index.c
tests/test_store: src/store_binary_checkpoint_index.c tests/test_store_binary_checkpoint_index.c tests/test_store_optimize.c
tests/test_context: src/store_binary_index.c src/store_binary_index_tree.c src/store_binary_checkpoint_index.c
tests/test_store: src/store_binary_index_tree.c tests/test_store_binary_index_tree.c
tests/test_store: src/store_binary_io.c src/store_binary_io.h tests/test_store_binary_io.c
tests/test_store: src/store_binary_publish.c src/store_binary_publish.h tests/test_store_binary_publish.c
tests/test_store: src/app_resume.c src/cli.c tests/test_resume_preferences.c $(HEADERS)

tests/test_context tests/test_store tests/test_tools tests/test_turn: tests/checked_json.h

tests/test_base tests/test_sse tests/test_upload_wire:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc -o $@ $(filter %.c,$^) $(LDLIBS)

tests/test_metrics:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc -o $@ $(filter %.c,$^) $(LDLIBS)

tests/test_irc tests/test_credential tests/test_instructions tests/test_skills tests/test_store_record $(filter-out tests/test_session_draft tests/test_session_direct tests/test_vm_terminal_wire tests/test_vm_classic_state,$(VM_TEST_BIN)) tests/test_rules tests/test_wire tests/test_context tests/test_model_cache tests/test_render tests/test_turn tests/test_write:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS)

tests/test_provider_transport tests/snajpagent-transport:
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(filter %.o,$^) $(LDLIBS) $(CURL_LIBS)

tests/test_ui_input: $(filter-out src/ui.o,$(COMMON_OBJ)) tests/test_ui_input.c src/ui.c $(HEADERS)

tests/test_ui_input:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/ui.c,$(filter %.c %.o,$^)) $(LDLIBS) $(CURL_LIBS)

tests/test_config:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/config.c,$(filter %.c %.o,$^)) $(LDLIBS) $(CURL_LIBS)

tests/test_batch_poll: $(filter-out src/app.o,$(COMMON_OBJ)) tests/test_batch_poll.c src/app.c $(HEADERS)

tests/test_batch_poll:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/app.c,$(filter %.c %.o,$^)) $(LDLIBS) $(CURL_LIBS)

tests/test_audio_flac: $(COMMON_OBJ) tests/test_audio_flac.c $(HEADERS)

tests/test_audio_flac:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS) $(CURL_LIBS)

tests/test_app_skills: $(filter-out src/app_skills.o,$(COMMON_OBJ)) tests/test_app_skills.c src/app_skills.c $(HEADERS)

tests/test_app_skills:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/app_skills.c,$(filter %.c %.o,$^)) $(LDLIBS) $(CURL_LIBS)

tests/test_tools:
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CFLAGS) -O0 $(LDFLAGS) -Isrc \
		-o $@ $(filter %.c %.o,$^) $(LDLIBS)

tests/test_store:
	$(CC) $(CPPFLAGS) -DSNAJPAGENT_TEST_FIXTURE=1 $(JANSSON_CFLAGS) $(CFLAGS) $(LDFLAGS) -Isrc \
		-o $@ $(filter-out src/store_binary_wire.c,$(filter %.c %.o,$^)) $(LDLIBS)

.PHONY: tests
tests: check

ifneq ($(filter check tests,$(MAKECMDGOALS)),)
# Store fixtures need a physical path; macOS supplies TMPDIR under /var.
check: export TMPDIR := $(shell CDPATH= cd "$${TMPDIR:-/tmp}" && pwd -P)
endif

check: $(BIN) $(TEST_BIN) build/voice-eval-driver
	./tests/test_audio_flac
	python3 tests/test_native_voice_sources.py
	python3 tests/test_native_voice_notices.py
	python3 tests/test_native_voice_assets.py
	python3 tests/test_voice_eval.py
	python3 tests/test_voice_owner_eval.py
	python3 tests/test_voice_affinity.py build/voice-eval-driver tests/test_store
	./tests/test_voice_eval_driver
	./tests/test_base
	./tests/test_config
	./tests/test_ui_input
	./tests/test_batch_poll
	SNAJPAGENT_TEST_WITH_PDF=$(WITH_PDF) python3 tests/test_pdf.py ./$(BIN)
	python3 tests/test_top.py ./$(BIN)
	python3 tests/test_session_catalog.py ./$(BIN)
	python3 tests/test_session_listing.py ./$(BIN)
	python3 tests/test_native_session_creation.py ./$(BIN)
	./tests/test_irc
	./tests/test_irc_address
	./tests/test_irc_event
	./tests/test_irc_send
	python3 tests/test_mcp.py ./$(BIN)
	python3 tests/test_irc_client.py
	python3 tests/test_irc_queries.py ./$(BIN)
	python3 tests/test_irc_hosted_channels.py ./$(BIN)
	python3 tests/test_irc_channels.py ./$(BIN)
	python3 tests/test_irc_connections.py ./$(BIN)
	./tests/test_instructions
	./tests/test_skills
	./tests/test_app_skills
	SNAJPAGENT_TEST_BIN=./tests/snajpagent-transport python3 tests/skills.py
	SNAJPAGENT_TEST_BIN=./tests/snajpagent-transport python3 tests/test_work_context.py
	SNAJPAGENT_TEST_BIN=./tests/snajpagent-transport python3 tests/test_running.py
	python3 tests/test_cwd_recovery.py ./$(BIN)
	./tests/test_credential
	./tests/test_sse
	./tests/test_json
	./tests/test_json_abi
	./tests/test_store_record
ifeq ($(WITH_VM),1)
	./tests/test_vm_reader
	./tests/test_vm_grid
	./tests/test_unicode
	./tests/test_vm_workspace
	./tests/test_vm_layout
	./tests/test_vm_input
	./tests/test_vm_terminal_wire
	./tests/test_vm_classic_state
	./tests/test_vm_text
	./tests/test_vm_public
	./tests/test_vm_transcript
	./tests/test_vm_selection
	./tests/test_vm_navigation
	./tests/test_session_draft
	./tests/test_session_direct
	python3 tests/test_vm_direct.py ./tests/snajpagent-direct ./$(BIN)
	python3 tests/test_vm_windows.py ./$(BIN)
	python3 tests/test_vm_frontend.py ./$(BIN)
	python3 tests/test_vm_control.py ./$(BIN)
	python3 tests/test_vm_terminal.py ./$(BIN)
	python3 tests/test_vm_queries.py ./$(BIN)
	python3 tests/test_vm_irc_recovery.py ./$(BIN)
	python3 tests/test_vm_cross_session.py ./$(BIN)
	python3 tests/test_vm_channels.py ./$(BIN)
	python3 tests/test_vm_connections.py ./$(BIN)
	python3 tests/test_vm_activity.py ./$(BIN)
	python3 tests/test_vm_reports.py ./$(BIN)
	python3 tests/test_vm_notifications.py ./$(BIN)
	python3 tests/test_vm_catalog.py ./$(BIN)
	python3 tests/test_vm_files.py ./$(BIN)
	python3 tests/test_vm_dependencies.py ./$(BIN)
	python3 tests/test_vm_anchors.py ./$(BIN)
	python3 tests/test_vm_search.py ./$(BIN)
	python3 tests/test_vm_selection.py ./$(BIN)
	python3 tests/test_vm_navigation.py ./$(BIN)
	python3 tests/test_vm_mouse.py ./$(BIN)
	python3 tests/test_vm_clipboard.py ./$(BIN)
	python3 tests/test_vm_classic.py ./$(BIN)
	python3 tests/test_vm_terminal_commands.py ./$(BIN)
	python3 tests/test_vm_launch.py ./$(BIN)
	python3 tests/test_vm_editor.py ./$(BIN)
	python3 tests/test_session_view.py ./$(BIN)
	python3 tests/test_session_queries.py ./$(BIN)
	python3 tests/test_session_commands.py ./$(BIN)
else
	python3 tests/test_session_view.py ./$(BIN) --without-vm
endif
	./tests/test_rules
	./tests/test_wire
	./tests/test_upload_wire
	./tests/test_clipboard
	./tests/test_clipboard_transfer
	python3 tests/test_upload_client.py
	python3 tests/test_download_client.py
	python3 tests/test_remote_terminal.py
	python3 tests/test_tmux_transfers.py
	python3 tests/test_paste_display.py
	python3 tests/test_command_pager.py
	python3 tests/test_remote_ssh.py
	./tests/test_responses
	python3 tests/test_response_keepalive.py ./$(BIN)
	python3 tests/test_stream_completion.py ./$(BIN)
	python3 tests/test_session_states.py ./$(BIN)
	python3 tests/test_session_status_protocol.py ./$(BIN)
	python3 tests/test_resume_options.py ./$(BIN) $(if $(filter 0,$(WITH_VM)),--without-vm,)
	python3 tests/test_store_conversion.py ./$(BIN)
	python3 tests/test_store_optimization.py ./$(BIN)
	./tests/test_provider_retry
	./tests/test_audio_backend
	./tests/test_miniaudio_resampling
	./tests/test_provider_transport
	python3 tests/test_voice_idle.py ./tests/test_provider_transport
	python3 tests/test_native_context_frames.py ./$(BIN)
	python3 tests/test_native_context_frames.py ./tests/snajpagent-transport
	python3 tests/test_access_token.py ./tests/snajpagent-transport
	python3 tests/test_login_storage.py ./$(BIN)
	python3 tests/test_daybreak_fallback.py ./tests/snajpagent-transport $(if $(filter 0,$(WITH_VM)),--without-vm,)
	python3 tests/test_codex_compaction.py ./tests/snajpagent-transport
	python3 tests/test_native_compact_api.py ./tests/snajpagent-transport
	python3 tests/test_projection_overflow.py ./$(BIN)
	python3 tests/test_config_reload.py ./tests/snajpagent-transport
	python3 tests/test_model_auth_recovery.py ./tests/snajpagent-transport
	python3 tests/test_goal_wait_channel.py ./$(BIN)
	python3 tests/test_multiple_goals_timers.py ./$(BIN)
	python3 tests/test_input_scheduling.py ./$(BIN)
	python3 tests/test_provider_https.py ./$(BIN)
	python3 tests/test_provider_upload.py ./$(BIN)
	python3 tests/test_provider_irc_retry.py ./$(BIN)
	python3 tests/test_retry_auto.py ./$(BIN)
	python3 tests/test_interaction_sync.py ./$(BIN)
	python3 tests/test_command_wait.py ./$(BIN)
	python3 tests/test_token_preflight.py ./$(BIN)
	python3 tests/test_lmstudio_catalog.py ./$(BIN)
	./tests/test_context
	./tests/test_model_cache
	./tests/test_render
	./tests/test_turn
	./tests/test_tools
	./tests/test_store
	python3 tests/test_store_history.py ./$(BIN)
	python3 tests/test_stop_evidence.py ./$(BIN)
ifeq ($(WITH_VM),1)
	python3 tests/test_history_helper.py ./$(BIN)
	python3 tests/test_history_snapshot.py ./$(BIN)
	python3 tests/test_managed_irc.py ./$(BIN)
	python3 tests/test_managed_startup.py ./$(BIN)
	python3 tests/test_managed_contact_irc.py ./$(BIN)
	python3 tests/test_managed_room_hold.py ./$(BIN)
endif
	./tests/test_write
	$(MAKE) rulescheck
	$(MAKE) toolscheck
	SNAJPAGENT_TEST_NAME='$(NAME)' SNAJPAGENT_TEST_VERSION='$(BUILD_VERSION)' \
	SNAJPAGENT_TEST_WITH_AV='$(WITH_AV)' SNAJPAGENT_TEST_WITH_PDF='$(WITH_PDF)' \
	SNAJPAGENT_TEST_WITH_AUDIO_DEVICE='$(WITH_AUDIO_DEVICE)' \
	SNAJPAGENT_TEST_WITH_OFFICE='$(WITH_OFFICE)' \
		./tests/test_cli.sh ./$(FIXTURE_BIN)
	python3 ./tests/test_citations.py ./$(FIXTURE_BIN)
	python3 ./tests/test_prompt_identity.py ./$(BIN)
	@if command -v tmux >/dev/null 2>&1; then \
		$(MAKE) tmuxcheck; \
	else \
		printf '%s\n' 'tmux_terminal: skipped (tmux unavailable)'; \
	fi
	$(MAKE) updatecheck
	python3 tests/release.py
	$(MAKE) stylecheck
	$(MAKE) depscheck
	$(MAKE) portabilitycheck
	$(MAKE) configurecheck
	$(MAKE) officecheck
	$(MAKE) nixcheck
	$(MAKE) leancheck
	$(MAKE) depclosurecheck
	$(MAKE) evidencetoolcheck
	$(MAKE) sizecheck

stylecheck:
	python3 ./tests/test_style.py
	./tools/check_style.sh

rulescheck: $(BIN) tests/test_store
	python3 ./tests/rules_e2e.py ./$(BIN)

toolscheck: $(BIN) tests/test_store
	python3 ./tests/tools_e2e.py ./$(BIN)

depscheck:
	python3 ./tools/check_deps.py

portabilitycheck:
	python3 ./tests/test_portability.py
	python3 ./tools/check_portability.py

configurecheck:
	sh ./tests/test_configure.sh

officecheck:
	python3 ./tools/check_office_state.py

nixcheck:
	python3 ./tools/check_nix_derivations.py

leancheck:
	MAKE="$(MAKE_COMMAND)" sh ./tests/test_lean_build.sh

depclosurecheck: $(BIN)
	python3 ./tests/test_dependency_closure.py
	python3 ./tools/check_dependency_closure.py ./$(BIN)

sanitizercheck:
	$(MAKE) clean
	ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		$(MAKE) DEBUG=1 check CFLAGS='-std=c11 -O1 -g -Wall -Wextra -Wpedantic -Werror -fsanitize=address,undefined -fno-omit-frame-pointer' LDFLAGS='-fsanitize=address,undefined'

releasecheck:
	$(MAKE) check
	if command -v clang >/dev/null 2>&1; then \
		$(MAKE) clean && $(MAKE) CC=clang check; \
	else \
		printf '%s\n' 'releasecheck: clang unavailable; skipped clang check'; \
	fi
	$(MAKE) sanitizercheck

livecheck: $(BIN)
	python3 ./tools/live_provider_check.py ./$(BIN)

VOICE_EVAL_OBJ = $(filter-out src/app_voice.o src/audio_device.o src/miniaudio.o,$(COMMON_OBJ)) \
    build/voice-eval-app-voice.o build/voice-eval-audio.o build/voice-eval-main.o
ifneq ($(filter src/miniaudio.o,$(COMMON_OBJ)),)
VOICE_EVAL_OBJ += build/voice-eval-miniaudio.o
endif

# Keep the file backend available in evaluator builds with a restricted backend list.
# The normal executable retains its selected hardware backends.
build/voice-eval-miniaudio.o: src/miniaudio.c $(BUILD_INPUTS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(CFLAGS) -w $(DEPFLAGS) -DMA_ENABLE_CUSTOM -Isrc -c $< -o $@

build/voice-eval-audio.o: tools/voice_eval_audio.c src/audio_device.c $(HEADERS) $(BUILD_INPUTS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) \
		-DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS -Isrc -c -o $@ $<

build/voice-eval-main.o: src/main.c $(HEADERS) $(BUILD_INPUTS) $(VERSION_INPUT)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) \
		-Dmain=snag_voice_eval_cli -Isrc -c -o $@ $<

build/voice-eval-app-voice.o: src/app_voice.c $(HEADERS) $(BUILD_INPUTS)
	@mkdir -p build
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) \
		-DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS -Isrc -c -o $@ src/app_voice.c

build/voice-eval-driver: $(VOICE_EVAL_OBJ) tools/voice_eval_driver.c $(HEADERS) $(BUILD_INPUTS) $(VERSION_INPUT)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) $(LDFLAGS) \
		-DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS -Isrc -o $@ $(VOICE_EVAL_OBJ) \
		tools/voice_eval_driver.c $(LDLIBS) $(CURL_LIBS)

tests/test_voice_eval_driver: $(VOICE_EVAL_OBJ) tests/test_voice_eval_driver.c tools/voice_eval_driver.c $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) $(LDFLAGS) \
		-DSNAJPAGENT_TEST_TRANSPORT_ENDPOINTS -Isrc -o $@ $(VOICE_EVAL_OBJ) \
		tests/test_voice_eval_driver.c $(LDLIBS) $(CURL_LIBS)

voiceeval: build/voice-eval-driver
	python3 tools/voice_eval.py run --driver ./build/voice-eval-driver $(VOICE_EVAL_ARGS)

CARGO ?= cargo
NATIVE_SPEECH_FEATURES ?= $(if $(filter Darwin,$(TARGET_OS)),accelerate,)
NATIVE_SPEECH_FLAGS = $(if $(NATIVE_SPEECH_FEATURES),--features $(NATIVE_SPEECH_FEATURES),)
NATIVE_SPEECH_LIBS ?= $(if $(filter Darwin,$(TARGET_OS)),-framework Accelerate -framework Security -framework CoreFoundation -liconv,-ldl) -lpthread -lm

native-voice-prepare:
	python3 tools/native_voice_sources.py

native-voice-build-check:
	python3 tests/test_native_voice_build.py

NATIVE_RECOGNITION_PLATFORM = src/base.o src/base64.o src/platform.o

build/test-native-recognition: tests/test_native_recognition.cpp $(NATIVE_RECOGNITION_PLATFORM) $(BUILD_INPUTS) FORCE
	@test -n "$(WHISPER_LIBS)" || { echo 'Set WHISPER_CFLAGS and WHISPER_LIBS' >&2; exit 1; }
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(WHISPER_CFLAGS) \
		tests/test_native_recognition.cpp $(NATIVE_RECOGNITION_PLATFORM) $(WHISPER_LIBS) -o $@

build/test-native-vad: tests/test_native_vad.cpp tests/native_vad_reference.h $(NATIVE_RECOGNITION_PLATFORM) $(BUILD_INPUTS) FORCE
	@test -n "$(WHISPER_LIBS)" || { echo 'Set WHISPER_CFLAGS and WHISPER_LIBS' >&2; exit 1; }
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(WHISPER_CFLAGS) \
		tests/test_native_vad.cpp $(NATIVE_RECOGNITION_PLATFORM) $(WHISPER_LIBS) -o $@

build/test-native-no-speech: tests/test_native_no_speech.cpp $(NATIVE_RECOGNITION_PLATFORM) $(BUILD_INPUTS) FORCE
	@test -n "$(WHISPER_LIBS)" || { echo 'Set WHISPER_CFLAGS and WHISPER_LIBS' >&2; exit 1; }
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(WHISPER_CFLAGS) \
		tests/test_native_no_speech.cpp $(NATIVE_RECOGNITION_PLATFORM) $(WHISPER_LIBS) -o $@

native-recognition-check: build/test-native-recognition build/test-native-vad build/test-native-no-speech
	@test -n "$(RESIDENT_VOICE_ASSETS)" || { echo 'Set RESIDENT_VOICE_ASSETS' >&2; exit 1; }
	./build/test-native-recognition "$(RESIDENT_VOICE_ASSETS)/ggml-small.bin"
	./build/test-native-vad "$(RESIDENT_VOICE_ASSETS)/ggml-silero.bin"
	./build/test-native-no-speech "$(RESIDENT_VOICE_ASSETS)/ggml-small.bin"

native-speech: build/native-speech/release/libsnajpagent_speech.a

build/native-speech/release/libsnajpagent_speech.a: native-voice-prepare \
		native/speech/Cargo.toml native/speech/Cargo.lock $(wildcard native/speech/src/*.rs) \
		$(wildcard native/speech-tokenizer/src/*.rs) $(wildcard native/tensor-file/src/*.rs)
	CARGO_TARGET_DIR="$(CURDIR)/build/native-speech" $(CARGO) build --locked --release \
		$(NATIVE_SPEECH_FLAGS) --manifest-path native/speech/Cargo.toml

ifeq ($(WITH_RESIDENT_VOICE),1)
$(BIN) $(TEST_BIN) build/voice-eval-driver: $(RESIDENT_SPEECH_LIB)
endif

native-speech-check: native-voice-prepare build/test-native-speech
	CARGO_TARGET_DIR="$(CURDIR)/build/native-speech" $(CARGO) test --locked \
		$(NATIVE_SPEECH_FLAGS) --manifest-path native/speech/Cargo.toml
	CARGO_TARGET_DIR="$(CURDIR)/build/native-speech" $(CARGO) test --locked \
		--manifest-path native/speech-tokenizer/Cargo.toml
	CARGO_TARGET_DIR="$(CURDIR)/build/native-speech" $(CARGO) test --locked \
		--manifest-path native/tensor-file/Cargo.toml
	python3 tests/test_native_voice_sources.py
	python3 tests/test_native_voice_notices.py
	python3 tests/test_native_voice_assets.py
	./build/test-native-speech /nonexistent/snajpagent-speech.json \
		fixture.safetensors /nonexistent load-error

build/test-native-speech: build/native-speech/release/libsnajpagent_speech.a \
		tests/test_native_speech.c src/speech_native.h
	$(CC) $(CFLAGS) -D_POSIX_C_SOURCE=200809L -Isrc tests/test_native_speech.c \
		build/native-speech/release/libsnajpagent_speech.a $(NATIVE_SPEECH_LIBS) \
		-o build/test-native-speech

native-speech-media-check: build/test-native-speech
	@test -n "$(NATIVE_SPEECH_ASSETS)" || { echo 'Set NATIVE_SPEECH_ASSETS to the prepared model directory' >&2; exit 1; }
	@out=$$(mktemp -d build/native-speech-check.XXXXXX); echo "PCM evidence: $$out"; \
		./build/test-native-speech "$(NATIVE_SPEECH_ASSETS)/config.json" \
		"$(NATIVE_SPEECH_ASSETS)/alba.safetensors" "$$out"
	python3 tests/test_native_speech_assets.py ./build/test-native-speech "$(NATIVE_SPEECH_ASSETS)"

resident-voice-check: build/voice-eval-driver build/test-native-speech build/test-native-recognition build/test-native-vad build/test-native-no-speech tests/test_store tests/test_voice_eval_driver resident-transcription-check
	@test "$(WITH_RESIDENT_VOICE)" = 1 && test -n "$(RESIDENT_VOICE_ASSETS)" || { echo 'Set WITH_RESIDENT_VOICE=1 and RESIDENT_VOICE_ASSETS' >&2; exit 1; }
	./build/test-native-recognition "$(RESIDENT_VOICE_ASSETS)/ggml-small.bin"
	./build/test-native-vad "$(RESIDENT_VOICE_ASSETS)/ggml-silero.bin"
	./build/test-native-no-speech "$(RESIDENT_VOICE_ASSETS)/ggml-small.bin"
	TMPDIR=$$(cd "$${TMPDIR:-/tmp}" && pwd -P) ./tests/test_voice_eval_driver
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)"
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" mute
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" mute-provider
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" off-provider
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" capture-overrun
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" capture-pending
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" capture-muted
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" capture-muted-startup
	SNAG_VOICE_EVAL_BACKEND=1 python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" mute-capture
	SNAG_VOICE_EVAL_BACKEND=1 python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" off-capture
	SNAG_VOICE_EVAL_BACKEND=1 python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" exit-capture
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" mute-asr
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" off-asr
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" mute-synthesis
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" off-synthesis
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" work
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" asr-correction
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" late-result
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" stale-source
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" early-result
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" resume-result
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" inspect-resume
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" inspect-replace
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" paused-background
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" unclear-source
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" no-diagnostics
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" cold-echo
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" working-window
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" background-completion
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" context-budget
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" context-invalid
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" context-still-large
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" context-estimate
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" local-secret
	python3 tests/test_resident_voice.py ./build/voice-eval-driver \
		./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" context-late-result

tmuxcheck: $(BIN) $(FIXTURE_BIN) tests/test_store
	@command -v tmux >/dev/null 2>&1 || { \
		printf '%s\n' 'tmuxcheck: tmux is required' >&2; exit 2; \
	}
	@test -n "$(TMUX_TEST_ROOT)"
	@case "$(abspath $(TMUX_TEST_ROOT))" in \
		"$(abspath $(CURDIR))/build/"*) ;; \
		*) printf '%s\n' 'tmuxcheck: TMUX_TEST_ROOT must be below build/' >&2; \
		   exit 2 ;; \
	esac
	rm -rf "$(abspath $(TMUX_TEST_ROOT))"
	mkdir -p -m 700 "$(abspath $(TMUX_TEST_ROOT))"
	$(MAKE) -j3 tmuxcheck-run

# Build both executables above, before concurrent fixtures touch the same tree.
# Every lane gets its own HOME, state directory and tmux socket namespace.
tmuxcheck-run: tmuxcheck-fixture tmuxcheck-irc-early tmuxcheck-irc-middle tmuxcheck-irc-retry tmuxcheck-irc-provider tmuxcheck-irc-network

tmuxcheck-fixture:
	mkdir -p -m 700 "$(abspath $(TMUX_TEST_ROOT))/fixture/home" "$(abspath $(TMUX_TEST_ROOT))/fixture/work"
	HOME="$(abspath $(TMUX_TEST_ROOT))/fixture/home" LC_ALL=C.UTF-8 \
		python3 ./tests/tmux_terminal.py fixture \
		./$(FIXTURE_BIN) "$(abspath $(TMUX_TEST_ROOT))/fixture/work" \
		"$(abspath $(TMUX_TEST_ROOT))/fixture/run"

tmuxcheck-irc-%:
	mkdir -p -m 700 "$(abspath $(TMUX_TEST_ROOT))/irc-$*/home"
	HOME="$(abspath $(TMUX_TEST_ROOT))/irc-$*/home" LC_ALL=C.UTF-8 \
		python3 ./tests/tmux_terminal.py irc ./$(BIN) \
		"$(abspath $(TMUX_TEST_ROOT))/irc-$*/run" --group $*

terminallivecheck: $(BIN)
	@test -n "$(LIVE_RESULT_ROOT)" || { \
		printf '%s\n' 'terminallivecheck: set LIVE_RESULT_ROOT' >&2; exit 2; \
	}
	@test -f "$(LIVE_CONFIG)" || { \
		printf '%s\n' 'terminallivecheck: LIVE_CONFIG is not a file' >&2; exit 2; \
	}
	python3 ./tests/tmux_terminal.py live ./$(BIN) \
		"$(LIVE_WORKSPACE)" "$(LIVE_CONFIG)" "$(LIVE_RESULT_ROOT)"

evidencebundle: $(BIN) $(FIXTURE_BIN)
	rm -rf $(EVIDENCE_DIR)
	python3 ./tools/collect_release_evidence.py ./$(BIN) $(EVIDENCE_DIR) --fixture ./$(FIXTURE_BIN) --skip-live

evidencecheck:
	python3 ./tools/check_release_evidence.py $(EVIDENCE_DIR)

evidencetoolcheck:
	python3 ./tools/check_release_evidence.py --self-test
	python3 ./tools/check_release_matrix.py --self-test

evidencematrixcheck:
	test -n "$(RELEASE_EVIDENCE_DIRS)" || { printf '%s\n' 'evidencematrixcheck: set RELEASE_EVIDENCE_DIRS to per-platform evidence directories'; exit 2; }
	set --; for p in $(RELEASE_PLATFORMS); do set -- "$$@" --require-platform "$$p"; done; \
		python3 ./tools/check_release_matrix.py --require-terminal --require-live "$$@" $(RELEASE_EVIDENCE_DIRS)

releaseevidence: $(BIN) $(FIXTURE_BIN)
	rm -rf $(EVIDENCE_DIR)
	python3 ./tools/collect_release_evidence.py ./$(BIN) $(EVIDENCE_DIR) --fixture ./$(FIXTURE_BIN) --require-live
	python3 ./tools/check_release_evidence.py $(EVIDENCE_DIR) --require-terminal --require-live

sizecheck:
	@prod_c=$$(find src -type f -name '*.c' -print0 | \
		sort -z | xargs -0 cat | wc -l | tr -d ' '); \
	prod_h=$$(find src -type f -name '*.h' -print0 | \
		sort -z | xargs -0 cat | wc -l | tr -d ' '); \
	test_c=$$(find tests -type f -name '*.c' -print0 | \
		sort -z | xargs -0 cat | wc -l | tr -d ' '); \
	largest=$$(find src -type f \( -name '*.c' -o -name '*.h' \) -exec wc -l {} + | \
		awk '$$2 != "total" && $$1 > max { max = $$1; file = $$2 } END { if (file == "") print "0 -"; else print max " " file }'); \
	largest_lines=$$(printf '%s\n' "$$largest" | awk '{ print $$1 }'); \
	largest_file=$$(printf '%s\n' "$$largest" | cut -d ' ' -f 2-); \
	printf 'production C lines: %s\n' "$$prod_c"; \
	printf 'production header lines: %s\n' "$$prod_h"; \
	printf 'test C lines: %s\n' "$$test_c"; \
	printf 'largest production C/header file: %s lines %s\n' "$$largest_lines" "$$largest_file"

clean:
	rm -f tests/test_irc_send_core.o
	rm -f $(BIN) src/*.o src/*.d $(TEST_BIN) tests/update-old tests/update-new tests/update-local tests/update-stable tests/update-aside
	rm -rf tests/.fixture-obj tests/.transport-obj build debug-$(BIN) $(BIN).debug $(BIN).dSYM

help:
	@printf '%s\n' \
		'make                  Host-native production build (default DEBUG=0)' \
		'make DEBUG=1          Debug build: -Og, symbols, frame pointers, no stripping' \
		'make -jN              Parallel host build; no cross-builds or VMs' \
		'./configure           Probe the host and the four modalities; writes config.mk' \
		'make prod-matrix       Load-aware parallel build of all implemented targets; no installs or VMs' \
		'make prod-linux-x86_64 Self-contained Linux x86-64 via pinned Nix; network/cache on first build' \
		'make prod-linux-aarch64 Self-contained Linux ARM64 via pinned Nix' \
		'make prod-linux-armv6  Shared ARMv6/ARMv7 hard-float static PIE via pinned Nix' \
		'make prod-linux-riscv64 RV64GC/LP64D static PIE via pinned Nix' \
		'make prod-linux-ppc64le POWER8 ELFv2 static PIE via pinned Nix' \
		'make prod-linux-ppc32  Opt-in unsupported PowerPC32 build; outside the release matrix' \
		'make prod-linux-i686   Self-contained 32-bit Linux i686 via pinned Nix' \
		'make prod-linux-i686-legacy Static non-PIE i686; exercised on Linux 2.4.27' \
		'make prod-windows-x86_64 Native Windows x64 with static libraries and embedded roots via Nix' \
		'make prod-windows-arm64 Native Windows ARM64 with static libraries and embedded roots via Nix' \
		'make prod-macos-arm64  macOS ARM64 with static application libraries via pinned Nix' \
		'make prod-macos-x86_64 macOS Intel with static application libraries via pinned Nix' \
		'make prod-macos-universal Native ARM64+Intel Mach-O file and matching dSYM' \
		'make prod-netbsd-amd64 NetBSD 10.1 amd64 PIE with static application libraries' \
		'make prod-netbsd-amd64-legacy NetBSD 2.0/5.2.3 amd64 native ABI with static application libraries' \
		'make prod-openbsd-amd64-early OpenBSD 3.5 amd64 native ABI with static application libraries' \
		'make prod-openbsd-amd64-legacy OpenBSD 5.9 amd64 native ABI with static application libraries' \
		'make prod-openbsd-amd64 OpenBSD 7.9 amd64 with static application libraries and native libc/threads' \
		'make prod-freebsd-amd64 FreeBSD amd64 with static application libraries and native libc/threads' \
		'make prod-freebsd-amd64-legacy FreeBSD 5.1/5.5 amd64 with static application libraries and native libc/threads' \
		'make install          Build/install production by default' \
		'make DEBUG=1 install  Deliberately build/install debug instead' \
		'make check            Unit, CLI, terminal (if tmux exists), source/dependency checks' \
		'make tests            Alias for make check' \
		'make sanitizercheck   Clean and run unstripped ASan/UBSan checks' \
		'make tmuxcheck        Local fixture and production IRC terminal tests; needs tmux' \
		'make releasecheck     GCC/default, available Clang, and sanitizer checks' \
		'make voiceeval        Opt-in native voice evaluations; see tools/voice-evaluation.md' \
		'make stylecheck depscheck portabilitycheck depclosurecheck sizecheck' \
		'                      Focused source, portability, dependency and size checks' \
		'make clean            Remove local build/test outputs and debug symbols' \
		'make help             Show this help only; no build, tests or network' \
		'' \
		'Overrides: DEBUG=0|1 CC=... CPPFLAGS=... CFLAGS=... LDFLAGS=...' \
		'           PREFIX=/usr/local DESTDIR=... STRIP=... OBJCOPY=... DSYMUTIL=...' \
		'Explicit compiler flags replace profile defaults; thread flags stay required.' \
		'Production symbols: $(DEBUG_SYMBOLS) beside the binary; not needed to run it.' \
		'Keep matching production symbols for crashes; DEBUG=1 is a different build.' \
		'Live targets (livecheck, voiceeval, terminallivecheck, releaseevidence) use network/' \
		'credentials and may incur provider charges; never part of make or help.'

# prod-linux-i686-legacy is deliberately absent from this release's matrix: the pinned
# uClibc source set cannot build it. The first wall was check 0.15.2's own test suite
# calling usleep with no declaration under those headers (fixed, landed); the next is
# fontconfig 2.17.1's fc-cache link failing on undefined Brotli* symbols although the
# link order is the one static archives need and the archive that defines them is on the
# line. That is a chain inside the pin rather than a defect in this tree, and the target
# stays buildable for anyone working the pin: it is kept in DEFERRED_TARGETS below so
# `make prod-linux-i686-legacy` still resolves.
# RISC-V ships; the operator removed PPC32 from the supported matrix for 0.99.8.
# Keep its explicit opt-in recipe for development without scheduling or shipping it.
DEFERRED_TARGETS = prod-linux-i686-legacy
PROD_TARGETS = prod-linux-x86_64 prod-linux-aarch64 prod-linux-armv6 prod-linux-riscv64 prod-linux-ppc64le prod-macos-arm64 prod-macos-x86_64 prod-macos-universal prod-windows-x86_64 prod-windows-arm64 prod-linux-i686 prod-freebsd-amd64 prod-freebsd-amd64-legacy prod-openbsd-amd64 prod-openbsd-amd64-legacy prod-openbsd-amd64-early prod-netbsd-amd64-legacy prod-netbsd-amd64
# Reserve 4 GiB for the host and another 4 GiB per concurrent target. A host
# without online CPU or available-memory data conservatively builds one target.
# GNU make's load limit subsequently throttles new jobs as host load changes.
MATRIX_RESOURCE_AWK = BEGIN { cores=int(cpu); if (cores<1) cores=1; jobs=cores-int(host_load); if (jobs<1) jobs=1; memory_jobs=int((mem_kib-4194304)/4194304); if (memory_jobs<1) memory_jobs=1; if (jobs>memory_jobs) jobs=memory_jobs; if (jobs>count) jobs=count; printf "%d %d\n", jobs, cores }

prod-matrix:
	@cpu=$$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || printf '1'); \
		host_load=$$(awk '{print $$1}' /proc/loadavg 2>/dev/null || printf '0'); \
		mem_kib=$$(awk '/^MemAvailable:/ {print $$2; exit}' /proc/meminfo 2>/dev/null || printf '0'); \
		plan=$$(awk -v cpu="$$cpu" -v host_load="$$host_load" -v mem_kib="$$mem_kib" \
			-v count='$(words $(PROD_TARGETS))' '$(MATRIX_RESOURCE_AWK)' </dev/null) || exit $$?; \
		set -- $$plan; \
		printf 'Production matrix: %s target jobs; load ceiling %s\n' "$$1" "$$2"; \
		$(MAKE) -j"$$1" -l"$$2" $(PROD_TARGETS) || exit $$?; \
		printf '%s\n' 'Production matrix built: $(PROD_TARGETS:prod-%=%)' \
			'Build success is not runtime qualification; other planned ports remain unfinished.'

prod-macos-universal: prod-macos-arm64 prod-macos-x86_64

.PHONY: prod-nixpkgs
prod-nixpkgs:
	@hash=$$(nix-instantiate --eval --strict --expr '(import ./nix/nixpkgs.nix).sha256' | tr -d '"'); \
	urls=$$(nix-instantiate --eval --strict --expr 'builtins.concatStringsSep " " (import ./nix/nixpkgs.nix).urls' | tr -d '"'); \
	test -n "$$hash" && test -n "$$urls" || exit 1; \
	for url in $$urls; do \
		nix-prefetch-url --unpack --name source --option connect-timeout 15 \
			--option download-attempts 2 "$$url" "$$hash" && exit 0; \
	done; exit 1

$(PROD_TARGETS) $(DEFERRED_TARGETS) prod-linux-ppc32: | prod-nixpkgs
	@mkdir -p build/matrix
	nix-build nix/portable.nix -A $(patsubst prod-%,%,$@) \
		--argstr buildVersion '$(BUILD_VERSION)' --argstr buildRevision '$(GIT_HEAD)' \
		--arg debug $(if $(filter 1,$(DEBUG)),true,false) --argstr updateBase '$(UPDATE_BASE_URL)' \
		--max-jobs 1 --cores 1 --out-link build/matrix/$(patsubst prod-%,%,$@)

install: $(BIN) $(BIN).1
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	cp $(BIN) $(DESTDIR)$(PREFIX)/bin/$(BIN)
	chmod 0755 $(DESTDIR)$(PREFIX)/bin/$(BIN)
	# A reused prefix may describe the previous binary.
	rm -f $(DESTDIR)$(PREFIX)/share/snajpagent/host-tools $(DESTDIR)$(PREFIX)/share/snajpagent/host-tasks
ifeq ($(TARGET_OS)-$(WITH_VM),Linux-1)
	mkdir -p $(DESTDIR)$(PREFIX)/share/snajpagent
	echo 2 > $(DESTDIR)$(PREFIX)/share/snajpagent/host-tools
endif
	mkdir -p $(DESTDIR)$(MANPREFIX)/man1
	cp $(BIN).1 $(DESTDIR)$(MANPREFIX)/man1/$(BIN).1
	chmod 0644 $(DESTDIR)$(MANPREFIX)/man1/$(BIN).1
	mkdir -p $(DESTDIR)$(PREFIX)/share/licenses/$(NAME)
	cp COPYING COPYING.UNICODE LICENSE_SCOPE $(DESTDIR)$(PREFIX)/share/licenses/$(NAME)/
	chmod 0644 $(DESTDIR)$(PREFIX)/share/licenses/$(NAME)/COPYING \
		$(DESTDIR)$(PREFIX)/share/licenses/$(NAME)/COPYING.UNICODE \
		$(DESTDIR)$(PREFIX)/share/licenses/$(NAME)/LICENSE_SCOPE

FORCE:

.PHONY: all check stylecheck rulescheck toolscheck depscheck configurecheck leancheck officecheck nixcheck portabilitycheck depclosurecheck evidencetoolcheck evidencematrixcheck sanitizercheck releasecheck livecheck tmuxcheck terminallivecheck evidencebundle evidencecheck releaseevidence sizecheck clean install help prod-matrix $(PROD_TARGETS) $(DEFERRED_TARGETS) prod-linux-ppc32 FORCE

-include $(COMMON_OBJ:.o=.d) src/main.d $(FIXTURE_OBJ:.o=.d) $(TRANSPORT_OBJ:.o=.d)
-include tests/.transport-obj/src/main.d tests/.transport-obj/tests/test_provider_transport.d

# Focused loopback tests build real executable variants from the same source.
UPDATE_TEST_SRC = $(PLATFORM_SRC) src/config.c src/secret_source.c src/json.c src/rules.c src/http.c src/update.c tests/test_update.c
UPDATE_TEST_FLAGS = -DSNAJPAGENT_TEST_UPDATE=1 -DSNAJPAGENT_UPDATE_BASE='"https://publisher.test"' -DSNAJPAGENT_UPDATE_TARGET='"linux-x86_64"'
tests/update-old tests/update-new tests/update-local tests/update-stable tests/update-aside tests/update-letter tests/update-letter-dev: $(UPDATE_TEST_SRC) $(HEADERS)
	$(CC) $(CPPFLAGS) $(JANSSON_CFLAGS) $(CURL_CFLAGS) $(CFLAGS) -O0 $(LDFLAGS) -Isrc \
		-USNAJPAGENT_VERSION -USNAJPAGENT_UPDATE_BASE -USNAJPAGENT_UPDATE_URL -USNAJPAGENT_UPDATE_TARGET \
		-DSNAJPAGENT_VERSION='"$(if $(filter tests/update-new,$@),0.99.2-bbbbbbb,$(if $(filter tests/update-letter-dev,$@),0.99.8b-ccccccc,$(if $(filter tests/update-letter,$@),0.99.8b,$(if $(filter tests/update-stable,$@),0.99.8,0.99.2-aaaaaaa))))"' \
		$(if $(filter-out tests/update-local,$@),$(UPDATE_TEST_FLAGS) -DSNAJPAGENT_UPDATE_URL='"https://publisher.test/$(if $(filter tests/update-stable tests/update-letter,$@),latest,latest-dev)/snajpagent-linux-x86_64"') \
		$(if $(filter tests/update-aside,$@),-DSNAJPAGENT_TEST_RENAME_ASIDE=1) -o $@ $(UPDATE_TEST_SRC) $(LDLIBS) $(CURL_LIBS)
updatecheck: tests/update-old tests/update-new tests/update-local tests/update-stable tests/update-aside tests/update-letter tests/update-letter-dev
	python3 tests/update.py $^
.PHONY: updatecheck
.PHONY: voiceeval
.PHONY: native-voice-prepare native-voice-build-check native-speech native-speech-check
.PHONY: native-recognition-check
.PHONY: native-speech-media-check
resident-transcription-check: build/voice-eval-driver build/test-native-speech tests/test_store tests/test_audio_flac
	@test "$(WITH_RESIDENT_VOICE)" = 1 && test -n "$(RESIDENT_VOICE_ASSETS)" || { echo 'Set WITH_RESIDENT_VOICE=1 and RESIDENT_VOICE_ASSETS' >&2; exit 1; }
	@set -e; for mode in success debug-recording-success debug-recording-mute idle long-idle \
		work background-rejection correction empty error invalid nul mute off secret \
		decision-correction count-correction result-activity compact-activity finished-boundary \
		receipt-empty receipt-current split-success split-correction split-secret split-mute \
		split-off split-error split-stored split-missing quiet quiet-echo quiet-pending \
		quiet-work quiet-rejected quiet-work-resume quiet-read-resume \
		local-quiet-pending local-quiet-correction local-open-continuation local-work-continuation; do \
		python3 tests/test_resident_transcription.py ./build/voice-eval-driver \
			./build/test-native-speech "$(RESIDENT_VOICE_ASSETS)" $$mode; \
	done

.PHONY: resident-voice-check resident-transcription-check
