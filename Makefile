CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc
WARN = -std=c11 -Wall -Wextra -Wpedantic -pthread
BUILD ?= build
VIM_LUA_PKG ?= lua5.4
VIM_ABI := $(if $(findstring luajit,$(VIM_LUA_PKG)),luajit,$(shell $(PKG_CONFIG) --modversion $(VIM_LUA_PKG) 2>/dev/null | cut -d. -f1,2))
VIM_MODULE = $(BUILD)/vim/$(VIM_ABI)/vimsync.so
VIM_TEST_MODULE = $(BUILD)/test-vim-$(VIM_ABI).so
COMMON = src/wire.c
SERVER = src/server.c src/storage.c $(COMMON)
PLUGIN = src/plugin.c src/editor.c $(COMMON)
HEADERS = src/wire.h src/server.h src/storage.h
COMPILE = $(CC) $(CPPFLAGS) $(CFLAGS) $(WARN)

.PHONY: all server client vim check-vim-lua test test-tcp test-vim clean
all: server vim
server: $(BUILD)/vimsync-server
client: $(BUILD)/vimsync $(VIM_MODULE)
vim: client

check-vim-lua:
	@$(PKG_CONFIG) --exists $(VIM_LUA_PKG) || { \
		echo "Lua development package '$(VIM_LUA_PKG)' not found. Install the headers matching Vim's Lua and set VIM_LUA_PKG." >&2; exit 1; }

$(BUILD)/vimsync-server: src/main.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/main.c $(SERVER) $(LDLIBS)

$(BUILD)/vimsync: src/launch.c $(COMMON) src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/launch.c $(COMMON) $(LDLIBS)

$(VIM_MODULE): $(PLUGIN) src/editor.h src/wire.h | check-vim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG)) $(LDFLAGS) -o $@ $(PLUGIN) $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

$(BUILD)/test-suite: tests/test.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ tests/test.c $(SERVER) -lutil $(LDLIBS)

$(VIM_TEST_MODULE): $(PLUGIN) tests/connected.c src/editor.h src/wire.h | check-vim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG)) $(LDFLAGS) -Wl,--wrap=tcp_connect,--wrap=tcp_finish_connect -o $@ $(PLUGIN) tests/connected.c $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

test test-tcp: all $(BUILD)/test-suite $(VIM_TEST_MODULE)
	@command -v vim >/dev/null || { echo "Tests require Vim 9 with +lua and +timers on PATH." >&2; exit 1; }
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(VIM_TEST_MODULE) $(if $(filter test-tcp,$@),tcp,auto)

test-vim: test

clean:
	$(RM) -r $(BUILD)
