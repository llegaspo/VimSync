CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc
WARN = -std=c11 -Wall -Wextra -Wpedantic -pthread
BUILD ?= build
NVIM_LUA_PKG ?= luajit
VIM_LUA_PKG ?= lua5.4
VIM_ABI = $(if $(findstring luajit,$(VIM_LUA_PKG)),5.1,$(shell $(PKG_CONFIG) --modversion $(VIM_LUA_PKG) 2>/dev/null | cut -d. -f1,2))
NVIM_MODULE = $(BUILD)/nvim/5.1/vimsync.so
VIM_MODULE = $(BUILD)/vim/$(VIM_ABI)/vimsync.so
COMMON = src/wire.c
SERVER = src/server.c src/storage.c $(COMMON)
PLUGIN = src/plugin.c src/editor.c $(COMMON)
HEADERS = src/wire.h src/server.h src/storage.h
COMPILE = $(CC) $(CPPFLAGS) $(CFLAGS) $(WARN)
HAVE_VIM_HEADERS := $(shell $(PKG_CONFIG) --exists $(VIM_LUA_PKG) 2>/dev/null && echo yes)

.PHONY: all server client nvim vim test test-tcp test-vim clean
all: server nvim $(if $(HAVE_VIM_HEADERS),vim)
server: $(BUILD)/vimsync-server
client: $(BUILD)/vimsync
nvim: client $(NVIM_MODULE)
vim: client $(VIM_MODULE)

$(BUILD)/vimsync-server: src/main.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/main.c $(SERVER) $(LDLIBS)

$(BUILD)/vimsync: src/launch.c $(COMMON) src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/launch.c $(COMMON) $(LDLIBS)

$(NVIM_MODULE): $(PLUGIN) src/editor.h src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $$($(PKG_CONFIG) --cflags $(NVIM_LUA_PKG)) $(LDFLAGS) -o $@ $(PLUGIN) $$($(PKG_CONFIG) --libs $(NVIM_LUA_PKG)) $(LDLIBS)

$(VIM_MODULE): $(PLUGIN) src/editor.h src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) -DVIMSYNC_CLASSIC -fPIC -shared $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG)) $(LDFLAGS) -o $@ $(PLUGIN) $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

$(BUILD)/test-suite: tests/test.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ tests/test.c $(SERVER) -lutil $(LDLIBS)

$(BUILD)/test-nvim.so: $(PLUGIN) tests/connected.c src/editor.h src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $$($(PKG_CONFIG) --cflags $(NVIM_LUA_PKG)) $(LDFLAGS) -Wl,--wrap=tcp_connect,--wrap=tcp_finish_connect -o $@ $(PLUGIN) tests/connected.c $$($(PKG_CONFIG) --libs $(NVIM_LUA_PKG)) $(LDLIBS)

$(BUILD)/test-vim-$(VIM_ABI).so: $(PLUGIN) tests/connected.c src/editor.h src/wire.h
	@mkdir -p $(@D)
	$(COMPILE) -DVIMSYNC_CLASSIC -fPIC -shared $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG)) $(LDFLAGS) -Wl,--wrap=tcp_connect,--wrap=tcp_finish_connect -o $@ $(PLUGIN) tests/connected.c $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

test test-tcp: server nvim $(BUILD)/test-suite $(BUILD)/test-nvim.so
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(NVIM_MODULE) $(BUILD)/test-nvim.so nvim $(if $(filter test-tcp,$@),tcp,auto)

test-vim: server vim $(BUILD)/test-suite $(BUILD)/test-vim-$(VIM_ABI).so
	@command -v vim >/dev/null || { echo "test-vim requires classic Vim with +lua and +timers" >&2; exit 1; }
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(VIM_MODULE) $(BUILD)/test-vim-$(VIM_ABI).so vim auto

clean:
	$(RM) -r $(BUILD)
