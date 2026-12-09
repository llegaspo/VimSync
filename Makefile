CC ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS ?= -O2 -g
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -Isrc
WARN = -std=c11 -Wall -Wextra -Wpedantic -pthread
BUILD ?= build
VIM_LUA_PKG ?= lua5.4
NVIM_LUA_PKG ?= luajit
TEST_EDITOR ?= vim
VIM_ABI := $(if $(findstring luajit,$(VIM_LUA_PKG)),luajit,$(shell $(PKG_CONFIG) --modversion $(VIM_LUA_PKG) 2>/dev/null | cut -d. -f1,2))
HAVE_VIM_LUA := $(shell $(PKG_CONFIG) --exists $(VIM_LUA_PKG) 2>/dev/null && echo yes)
HAVE_NVIM_LUA := $(shell $(PKG_CONFIG) --exists $(NVIM_LUA_PKG) 2>/dev/null && echo yes)
VIM_MODULE = $(BUILD)/vim/$(VIM_ABI)/vimsync.so
NVIM_MODULE = $(BUILD)/nvim/vimsync.so
VIM_TEST_MODULE = $(BUILD)/test-vim-$(VIM_ABI).so
NVIM_TEST_MODULE = $(BUILD)/test-nvim.so
TEST_MODULE = $(if $(filter nvim,$(TEST_EDITOR)),$(NVIM_TEST_MODULE),$(VIM_TEST_MODULE))
COMMON = src/wire.c src/merge.c
SERVER = src/server.c src/storage.c $(COMMON)
PLUGIN = src/plugin.c src/editor.c $(COMMON)
HEADERS = src/wire.h src/merge.h src/server.h src/storage.h
COMPILE = $(CC) $(CPPFLAGS) $(CFLAGS) $(WARN)
VIM_LUA = $$($(PKG_CONFIG) --cflags $(VIM_LUA_PKG))
NVIM_LUA = -DVIMSYNC_NVIM $$($(PKG_CONFIG) --cflags $(NVIM_LUA_PKG))

ifeq ($(filter vim nvim,$(TEST_EDITOR)),)
$(error TEST_EDITOR must be vim or nvim)
endif

.PHONY: all server client vim nvim check-vim-lua check-nvim-lua test test-tcp test-vim test-nvim clean
# Build each editor module whose Lua headers are installed; `make vim` or `make nvim` insists.
all: server client $(if $(HAVE_VIM_LUA),vim) $(if $(HAVE_NVIM_LUA),nvim)
	@test -n "$(HAVE_VIM_LUA)$(HAVE_NVIM_LUA)" || { \
		echo "No editor module built: install Lua headers for Vim ($(VIM_LUA_PKG)) or Neovim ($(NVIM_LUA_PKG))." >&2; exit 1; }
server: $(BUILD)/vimsync-server
client: $(BUILD)/vimsync
vim: client $(VIM_MODULE)
nvim: client $(NVIM_MODULE)

check-vim-lua:
	@$(PKG_CONFIG) --exists $(VIM_LUA_PKG) || { \
		echo "Lua development package '$(VIM_LUA_PKG)' not found. Install the headers matching Vim's Lua and set VIM_LUA_PKG." >&2; exit 1; }

check-nvim-lua:
	@$(PKG_CONFIG) --exists $(NVIM_LUA_PKG) || { \
		echo "Lua development package '$(NVIM_LUA_PKG)' not found. Install the LuaJIT headers for Neovim or set NVIM_LUA_PKG." >&2; exit 1; }

$(BUILD)/vimsync-server: src/main.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/main.c $(SERVER) $(LDLIBS)

$(BUILD)/vimsync: src/launch.c $(COMMON) src/wire.h src/merge.h
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ src/launch.c $(COMMON) $(LDLIBS)

$(VIM_MODULE): $(PLUGIN) src/editor.h src/wire.h src/merge.h | check-vim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(VIM_LUA) $(LDFLAGS) -o $@ $(PLUGIN) $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

$(NVIM_MODULE): $(PLUGIN) src/editor.h src/wire.h src/merge.h | check-nvim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(NVIM_LUA) $(LDFLAGS) -o $@ $(PLUGIN) $$($(PKG_CONFIG) --libs $(NVIM_LUA_PKG)) $(LDLIBS)

$(BUILD)/test-suite: tests/test.c $(SERVER) $(HEADERS)
	@mkdir -p $(@D)
	$(COMPILE) $(LDFLAGS) -o $@ tests/test.c $(SERVER) -lutil $(LDLIBS)

# Test modules connect through a socket the test suite hands over when loopback TCP is blocked.
$(VIM_TEST_MODULE): $(PLUGIN) tests/connected.c src/editor.h src/wire.h src/merge.h | check-vim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(VIM_LUA) $(LDFLAGS) -Wl,--wrap=tcp_connect,--wrap=tcp_finish_connect -o $@ $(PLUGIN) tests/connected.c $$($(PKG_CONFIG) --libs $(VIM_LUA_PKG)) $(LDLIBS)

$(NVIM_TEST_MODULE): $(PLUGIN) tests/connected.c src/editor.h src/wire.h src/merge.h | check-nvim-lua
	@mkdir -p $(@D)
	$(COMPILE) -fPIC -shared $(NVIM_LUA) $(LDFLAGS) -Wl,--wrap=tcp_connect,--wrap=tcp_finish_connect -o $@ $(PLUGIN) tests/connected.c $$($(PKG_CONFIG) --libs $(NVIM_LUA_PKG)) $(LDLIBS)

test test-tcp: server $(TEST_EDITOR) $(BUILD)/test-suite $(TEST_MODULE)
	@command -v $(TEST_EDITOR) >/dev/null || { echo "Tests need $(TEST_EDITOR) on PATH (Vim 9 with +lua and +timers, or Neovim 0.7+)." >&2; exit 1; }
	$(BUILD)/test-suite $(BUILD)/vimsync-server $(TEST_MODULE) $(TEST_EDITOR) $(if $(filter test-tcp,$@),tcp,auto)

test-vim:
	@$(MAKE) --no-print-directory test TEST_EDITOR=vim

test-nvim:
	@$(MAKE) --no-print-directory test TEST_EDITOR=nvim

clean:
	$(RM) -r $(BUILD)
