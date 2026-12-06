CC      ?= gcc
MINGW   ?= x86_64-w64-mingw32-gcc
DLLTOOL ?= x86_64-w64-mingw32-dlltool
PYTHON  ?= python3
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -Wall -Wextra -Wno-format-truncation -Isrc -Iinclude -I$(GEN) -idirafter third_party/dxvk/include/vulkan/include
LDFLAGS ?=

BUILD   := build
GEN     := $(BUILD)/gen
LIB     := $(BUILD)/lib
WINLIB  := $(LIB)/x86_64-windows

# ---------------------------------------------------------------- host
HOST_SRCS := src/main.c src/loader/image.c \
             src/wbcore/dispatch.c src/wbcore/object.c src/wbcore/sync.c src/wbcore/thread.c \
             src/wbcore/teb.c src/wbcore/file.c src/wbcore/memory.c src/wbcore/path.c \
             src/wbcore/section.c src/wbcore/signal.c src/wbcore/prefix.c src/wbcore/kuser.c \
             src/wbcore/registry.c src/wbcore/process.c src/wbcore/inherit.c src/wbcore/shellopen.c src/wbcore/server.c src/wbcore/server_client.c \
             src/wbcore/registry_client.c src/wbcore/pipe.c src/wbcore/job.c src/wbcore/window.c \
             src/wbcore/win_core.c src/wbcore/win_surface.c src/wbcore/win_remote.c src/wbcore/win_input.c \
             src/wbcore/win_message.c src/wbcore/win_state.c src/wbcore/win_dpi.c src/wbcore/win_gl.c \
             src/wbcore/win_vk.c src/wbcore/iocp.c src/wbcore/sock.c src/wbcore/netinfo.c src/wbcore/crypto.c src/wbcore/audio.c \
             src/wbcore/timer.c src/wbcore/thread_ctl.c src/wbcore/sysinfo.c
HOST_ASMS := src/wbcore/gate.S src/wbcore/call_entry.S
HOST_OBJS := $(HOST_SRCS:%.c=$(BUILD)/host/%.o) $(HOST_ASMS:%.S=$(BUILD)/host/%.o)

# ---------------------------------------------------------------- generated
GEN_FILES := $(GEN)/ntsvc_impl.h $(GEN)/ntsvc_table.h $(GEN)/ntdll_stubs.S $(GEN)/ntdll_services.def $(GEN)/wbntapi.h

# ---------------------------------------------------------------- PE side
PE_CFLAGS := -O2 -g -Wall -Wextra -nostdlib -ffreestanding -fno-stack-check -fno-stack-protector \
             -fno-tree-loop-distribute-patterns -Iinclude -I$(GEN)
PE_DLL_LDFLAGS := -shared -nostdlib -Wl,--entry=DllMainCRTStartup -Wl,--dynamicbase

NTDLL_OBJS := $(patsubst dlls/ntdll/%.c,$(BUILD)/pe/ntdll/%.o,$(wildcard dlls/ntdll/*.c)) \
              $(patsubst dlls/ntdll/%.S,$(BUILD)/pe/ntdll/%_asm.o,$(wildcard dlls/ntdll/*.S)) \
              $(BUILD)/pe/ntdll/stubs.o
K32_OBJS   := $(patsubst dlls/kernel32/%.c,$(BUILD)/pe/kernel32/%.o,$(wildcard dlls/kernel32/*.c))

MSVCRT_OBJS := $(patsubst dlls/msvcrt/%.c,$(BUILD)/pe/msvcrt/%.o,$(wildcard dlls/msvcrt/*.c)) \
               $(patsubst dlls/msvcrt/%.S,$(BUILD)/pe/msvcrt/%_asm.o,$(wildcard dlls/msvcrt/*.S))

ADVAPI_OBJS := $(patsubst dlls/advapi32/%.c,$(BUILD)/pe/advapi32/%.o,$(wildcard dlls/advapi32/*.c))
DWMAPI_OBJS := $(BUILD)/pe/dwmapi/dwmapi.o
UXTHEME_OBJS := $(BUILD)/pe/uxtheme/uxtheme.o
GDI32_OBJS  := $(patsubst dlls/gdi32/%.c,$(BUILD)/pe/gdi32/%.o,$(wildcard dlls/gdi32/*.c))
USER32_OBJS := $(patsubst dlls/user32/%.c,$(BUILD)/pe/user32/%.o,$(wildcard dlls/user32/*.c))

NTDLL     := $(WINLIB)/ntdll.dll
KERNEL32  := $(WINLIB)/kernel32.dll
MSVCRT    := $(WINLIB)/msvcrt.dll
ADVAPI32  := $(WINLIB)/advapi32.dll
DWMAPI    := $(WINLIB)/dwmapi.dll
UXTHEME   := $(WINLIB)/uxtheme.dll
GDI32     := $(WINLIB)/gdi32.dll
USER32    := $(WINLIB)/user32.dll
GUI_SO    := $(LIB)/winbridge-gui.so

# ---------------------------------------------------------------- tests
TEST_EXES := $(BUILD)/tests/hello.exe $(BUILD)/tests/nt_basic.exe $(BUILD)/tests/ldr_basic.exe \
             $(BUILD)/tests/seh_basic.exe $(BUILD)/tests/crt_hello.exe $(BUILD)/tests/cxx_eh.exe \
             $(BUILD)/tests/fs_basic.exe $(BUILD)/tests/crt_files.exe $(BUILD)/tests/reg_basic.exe \
             $(BUILD)/tests/proc_basic.exe $(BUILD)/tests/ipc_basic.exe $(BUILD)/tests/pipe_basic.exe $(BUILD)/tests/pipe_apc.exe \
             $(BUILD)/tests/gui_basic.exe $(BUILD)/tests/gui_qtlike.exe $(BUILD)/tests/dpi_basic.exe \
             $(BUILD)/tests/gl_basic.exe $(BUILD)/tests/gl_resize.exe \
             $(BUILD)/tests/vk_basic.exe $(BUILD)/tests/d3d11_basic.exe $(BUILD)/tests/net_basic.exe \
             $(BUILD)/tests/tls_basic.exe $(BUILD)/tests/com_basic.exe \
             $(BUILD)/tests/audio_basic.exe $(BUILD)/tests/thread_ext.exe $(BUILD)/tests/inherit.exe \
             $(BUILD)/tests/shellexec.exe $(BUILD)/tests/exit_threads.exe $(BUILD)/tests/winhttp_basic.exe \
             $(BUILD)/tests/job_basic.exe $(BUILD)/tests/dwrite_basic.exe $(BUILD)/tests/tp_timer.exe $(BUILD)/tests/afd_poll.exe
TEST_DLLS := $(BUILD)/tests/ldr_dll.dll $(BUILD)/tests/ldr_dll2.dll $(BUILD)/tests/child.exe $(BUILD)/tests/gui_demo.exe \
             $(BUILD)/tests/gui_demo7b.exe $(BUILD)/tests/qt_core.exe $(BUILD)/tests/qt_hello.exe
# Roblox Studio's own Qt/MSVC CRT (tests/qt_core.c, qt_hello.c): run only when an install is found
STUDIO_DIR ?= $(patsubst %/Qt5Core.dll,%,$(firstword $(wildcard /mnt/c/Users/*/AppData/Local/Roblox/Versions/version-*/Qt5Core.dll)))
ifneq ($(STUDIO_DIR),)
TEST_EXES += $(BUILD)/tests/qt_core.exe $(BUILD)/tests/qt_hello.exe
endif
TEST_CFLAGS := $(PE_CFLAGS) -Wno-cast-function-type -Wl,--dynamicbase

# Programs built with the normal mingw CRT import msvcrt.dll (our own; there
# is no own ucrtbase yet, docs/PLANO.md phase 4). Toolchains configured with
# UCRT as the default (CachyOS/Arch mingw-w64 14) would import the
# api-ms-win-crt-* sets instead, so pick msvcrt explicitly there. C++ also
# links statically (that libstdc++ wants libwinpthread-1.dll) and needs
# tools/mingw/msvcrt_cxx.h for <cstdlib>.
MINGW_UCRT := $(shell $(MINGW) -E -dM -include _mingw.h -x c /dev/null 2>/dev/null | grep -c 'define _UCRT\b')
ifneq ($(MINGW_UCRT),1)
CRT_FLAGS :=
CXX_CRT_FLAGS := -static-libgcc -static-libstdc++
else
CRT_FLAGS := -mcrtdll=msvcrt-os
CXX_CRT_FLAGS := $(CRT_FLAGS) -include tools/mingw/msvcrt_cxx.h -static
endif

.PHONY: all test clean
CMD_EXE := $(WINLIB)/cmd.exe
REG_EXE := $(WINLIB)/reg.exe

all: $(BUILD)/winbridge $(GUI_SO) $(NTDLL) $(KERNEL32) $(MSVCRT) $(ADVAPI32) $(GDI32) $(USER32) $(DWMAPI) $(UXTHEME) $(CMD_EXE) $(REG_EXE) $(TEST_EXES) $(TEST_DLLS)

# ---- programs shipped in system32 (ordinary Windows programs, normal mingw CRT)
$(CMD_EXE): programs/cmd/cmd.c
	@mkdir -p $(dir $@)
	$(MINGW) $(CRT_FLAGS) -O2 -Wall -Wextra -Wno-format -o $@ $< -lshell32

$(REG_EXE): programs/reg/reg.c
	@mkdir -p $(dir $@)
	$(MINGW) $(CRT_FLAGS) -O2 -Wall -Wextra -Wno-format -municode -o $@ $<

$(GEN)/.stamp: spec/ntsvc.spec tools/gen_ntsvc.py
	$(PYTHON) tools/gen_ntsvc.py spec/ntsvc.spec $(GEN)
	@touch $@

# GL entry points (phase 7c-5): opengl32's thunks and the driver's table, from one spec
GL_GEN_FILES := $(GEN)/gl_thunks.c $(GEN)/opengl32_gl.def $(GEN)/gl_host.c
$(GEN)/.glstamp: spec/gl.spec tools/gen_gl.py
	@mkdir -p $(GEN)
	$(PYTHON) tools/gen_gl.py spec/gl.spec $(GEN)
	@touch $@
$(GL_GEN_FILES): $(GEN)/.glstamp

# Vulkan commands (phase 8a): vulkan-1's thunks, the driver's table and the
# ids the host uses, from one spec (tools/vk_spec.py makes it from vk.xml)
VK_GEN_FILES := $(GEN)/vk_thunks.c $(GEN)/vulkan-1_vk.def $(GEN)/vk_host.c $(GEN)/vk_ids.h
$(GEN)/.vkstamp: spec/vk.spec tools/gen_vk.py tools/gen_gl.py
	@mkdir -p $(GEN)
	$(PYTHON) tools/gen_vk.py spec/vk.spec $(GEN)
	@touch $@
$(VK_GEN_FILES): $(GEN)/.vkstamp
$(BUILD)/host/src/wbcore/win_vk.o $(BUILD)/host/src/wbcore/win_gl.o: $(GEN)/.vkstamp
$(GEN_FILES): $(GEN)/.stamp

# ---- host
$(BUILD)/winbridge: $(HOST_OBJS)
	$(CC) $(LDFLAGS) -o $@ $^ -lpthread -ldl

$(BUILD)/host/%.o: %.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/host/%.o: %.S
	@mkdir -p $(dir $@)
	$(CC) -c -o $@ $<

# ---- winbridge-gui.so: Wayland + FreeType, dlopen'ed by the host on first GUI use
WL_PROTO := /usr/share/wayland-protocols
GUI_GEN  := $(GEN)/xdg-shell-client-protocol.h $(GEN)/xdg-shell-protocol.c \
            $(GEN)/xdg-decoration-unstable-v1-client-protocol.h $(GEN)/xdg-decoration-unstable-v1-protocol.c             $(GEN)/viewporter-client-protocol.h $(GEN)/viewporter-protocol.c             $(GEN)/fractional-scale-v1-client-protocol.h $(GEN)/fractional-scale-v1-protocol.c \
            $(GEN)/pointer-constraints-unstable-v1-client-protocol.h $(GEN)/pointer-constraints-unstable-v1-protocol.c \
            $(GEN)/relative-pointer-unstable-v1-client-protocol.h $(GEN)/relative-pointer-unstable-v1-protocol.c
GUI_SRCS := src/gui/wayland.c src/gui/text.c src/gui/dwrite.c src/gui/egl.c src/gui/vulkan.c $(GEN)/xdg-shell-protocol.c $(GEN)/xdg-decoration-unstable-v1-protocol.c             $(GEN)/viewporter-protocol.c $(GEN)/fractional-scale-v1-protocol.c \
            $(GEN)/pointer-constraints-unstable-v1-protocol.c $(GEN)/relative-pointer-unstable-v1-protocol.c
GUI_PKGS := wayland-client wayland-egl wayland-cursor xkbcommon freetype2 fontconfig

$(GEN)/xdg-shell-client-protocol.h: $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/xdg-shell-protocol.c: $(WL_PROTO)/stable/xdg-shell/xdg-shell.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@
$(GEN)/xdg-decoration-unstable-v1-client-protocol.h: $(WL_PROTO)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/xdg-decoration-unstable-v1-protocol.c: $(WL_PROTO)/unstable/xdg-decoration/xdg-decoration-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@

$(GEN)/viewporter-client-protocol.h: $(WL_PROTO)/stable/viewporter/viewporter.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/viewporter-protocol.c: $(WL_PROTO)/stable/viewporter/viewporter.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@
$(GEN)/fractional-scale-v1-client-protocol.h: $(WL_PROTO)/staging/fractional-scale/fractional-scale-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/fractional-scale-v1-protocol.c: $(WL_PROTO)/staging/fractional-scale/fractional-scale-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@
$(GEN)/pointer-constraints-unstable-v1-client-protocol.h: $(WL_PROTO)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/pointer-constraints-unstable-v1-protocol.c: $(WL_PROTO)/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@
$(GEN)/relative-pointer-unstable-v1-client-protocol.h: $(WL_PROTO)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner client-header $< $@
$(GEN)/relative-pointer-unstable-v1-protocol.c: $(WL_PROTO)/unstable/relative-pointer/relative-pointer-unstable-v1.xml
	@mkdir -p $(dir $@)
	wayland-scanner private-code $< $@

$(GUI_SO): $(GUI_SRCS) $(GUI_GEN) $(GEN)/.glstamp $(GEN)/.vkstamp src/gui/gui.h include/wb/guiinfo.h include/wb/glinfo.h \
          include/wb/vkinfo.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -fPIC -shared -fvisibility=hidden -Wno-unused-parameter -Wno-missing-field-initializers -o $@ $(GUI_SRCS) \
		$$(pkg-config --cflags --libs $(GUI_PKGS)) -lpthread

# ---- ntdll.dll (services are generated, the rest is C)
$(BUILD)/pe/ntdll/%.o: dlls/ntdll/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -DWB_NTAPI= -MMD -MP -c -o $@ $<
$(BUILD)/pe/ntdll/%_asm.o: dlls/ntdll/%.S
	@mkdir -p $(dir $@)
	$(MINGW) -c -o $@ $<
$(BUILD)/pe/ntdll/stubs.o: $(GEN)/ntdll_stubs.S
	@mkdir -p $(dir $@)
	$(MINGW) -c -o $@ $<
$(GEN)/ntdll_full.def: dlls/ntdll/ntdll.def $(GEN)/.stamp
	cat dlls/ntdll/ntdll.def $(GEN)/ntdll_services.def > $@

$(NTDLL): $(NTDLL_OBJS) $(GEN)/ntdll_full.def
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libntdll.a -o $@ $(NTDLL_OBJS) $(GEN)/ntdll_full.def
$(LIB)/libntdll.a: $(NTDLL)

# ---- kernel32.dll
$(BUILD)/pe/kernel32/%.o: dlls/kernel32/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/pe/kernel32/version_rc.o: dlls/kernel32/version.rc
	@mkdir -p $(dir $@)
	x86_64-w64-mingw32-windres -o $@ $<

$(KERNEL32): $(K32_OBJS) $(BUILD)/pe/kernel32/version_rc.o dlls/kernel32/kernel32.def $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libkernel32.a -o $@ $(K32_OBJS) $(BUILD)/pe/kernel32/version_rc.o dlls/kernel32/kernel32.def $(LIB)/libntdll.a
$(LIB)/libkernel32.a: $(KERNEL32)

# ---- msvcrt.dll
$(BUILD)/pe/msvcrt/%.o: dlls/msvcrt/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -D_CRTIMP= -MMD -MP -c -o $@ $<
$(BUILD)/pe/msvcrt/%_asm.o: dlls/msvcrt/%.S
	@mkdir -p $(dir $@)
	$(MINGW) -c -o $@ $<

$(MSVCRT): $(MSVCRT_OBJS) dlls/msvcrt/msvcrt.def $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libmsvcrt.a -o $@ $(MSVCRT_OBJS) \
		dlls/msvcrt/msvcrt.def $(LIB)/libkernel32.a $(LIB)/libntdll.a

# ---- advapi32.dll
$(BUILD)/pe/advapi32/%.o: dlls/advapi32/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<

$(ADVAPI32): $(ADVAPI_OBJS) dlls/advapi32/advapi32.def $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libadvapi32.a -o $@ $(ADVAPI_OBJS) \
		dlls/advapi32/advapi32.def $(LIB)/libkernel32.a $(LIB)/libntdll.a
$(LIB)/libadvapi32.a: $(ADVAPI32)

# ---- gdi32.dll (before user32: user32 draws through it)
$(BUILD)/pe/gdi32/%.o: dlls/gdi32/%.c dlls/gdi32/gdi.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<

$(GDI32): $(GDI32_OBJS) dlls/gdi32/gdi32.def $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libgdi32.a -o $@ $(GDI32_OBJS) 		dlls/gdi32/gdi32.def $(LIB)/libkernel32.a $(LIB)/libntdll.a
$(LIB)/libgdi32.a: $(GDI32)

# ---- user32.dll
$(BUILD)/pe/user32/%.o: dlls/user32/%.c dlls/user32/user32.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -Wno-cast-function-type -MMD -MP -c -o $@ $<

$(USER32): $(USER32_OBJS) dlls/user32/user32.def $(LIB)/libgdi32.a $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libuser32.a -o $@ $(USER32_OBJS) 		dlls/user32/user32.def $(LIB)/libgdi32.a $(LIB)/libkernel32.a $(LIB)/libntdll.a
$(LIB)/libuser32.a: $(USER32)

# ---- dwmapi.dll, uxtheme.dll
$(BUILD)/pe/dwmapi/%.o: dlls/dwmapi/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<

$(DWMAPI): $(DWMAPI_OBJS) dlls/dwmapi/dwmapi.def $(LIB)/libuser32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libdwmapi.a -o $@ $(DWMAPI_OBJS) \
		dlls/dwmapi/dwmapi.def $(LIB)/libuser32.a

$(BUILD)/pe/uxtheme/%.o: dlls/uxtheme/%.c $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<

$(UXTHEME): $(UXTHEME_OBJS) dlls/uxtheme/uxtheme.def
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libuxtheme.a -o $@ $(UXTHEME_OBJS) dlls/uxtheme/uxtheme.def

# the import libraries are a side effect of linking the DLLs; without these rules a
# clean parallel build fails ("no rule to make build/lib/libdwmapi.a")
$(LIB)/libdwmapi.a: $(DWMAPI)
$(LIB)/libuxtheme.a: $(UXTHEME)

# ---- small DLLs (phase 7c): one directory each, sources + <name>.def
SIMPLE_DLLS := imm32 ole32 oleaut32 winmm wtsapi32 version userenv mpr netapi32 ws2_32 shell32 shcore setupapi
SIMPLE_DLLS += mswsock iphlpapi dnsapi wininet
SIMPLE_DLLS += bcryptprimitives bcrypt crypt32 secur32 cfgmgr32 dwrite
SIMPLE_DLLS += combase rpcrt4
SIMPLE_DLLS += mmdevapi msacm32 msdmo mfplat evr
SIMPLE_DLLS += powrprof shlwapi dbghelp gdiplus comctl32 winhttp
SIMPLE_DLLS += oleacc uiautomationcore psapi
# Direct3D: DXVK when its source is there (phase 8b), else the placeholders that fail
DXVK_SRC   ?= third_party/dxvk
ifeq ($(wildcard $(DXVK_SRC)/meson.build),)
SIMPLE_DLLS += d3d11 dxgi
endif
BASE_LIBS   := $(LIB)/libkernel32.a $(LIB)/libntdll.a
$(foreach d,$(SIMPLE_DLLS),$(eval $(d)_LIBS := $(BASE_LIBS)))
ole32_LIBS   := $(LIB)/libuser32.a $(LIB)/libadvapi32.a $(BASE_LIBS)
shell32_LIBS := $(LIB)/libole32.a $(LIB)/libadvapi32.a $(BASE_LIBS)
mswsock_LIBS  := $(LIB)/libws2_32.a $(BASE_LIBS)
iphlpapi_LIBS := $(LIB)/libws2_32.a $(BASE_LIBS)
crypt32_LIBS  := $(LIB)/libadvapi32.a $(BASE_LIBS)
secur32_LIBS  := $(LIB)/libcrypt32.a $(BASE_LIBS)
combase_LIBS  := $(LIB)/libole32.a $(BASE_LIBS)
mmdevapi_LIBS := $(LIB)/libole32.a $(BASE_LIBS)
msdmo_LIBS    := $(LIB)/libole32.a $(BASE_LIBS)
powrprof_LIBS := $(LIB)/libadvapi32.a $(BASE_LIBS)
gdiplus_LIBS  := $(LIB)/libgdi32.a $(BASE_LIBS)
comctl32_LIBS := $(LIB)/libuser32.a $(BASE_LIBS)
winhttp_LIBS  := $(LIB)/libws2_32.a $(LIB)/libsecur32.a $(BASE_LIBS)

define simple_dll
$(1)_OBJS := $$(patsubst dlls/$(1)/%.c,$$(BUILD)/pe/$(1)/%.o,$$(wildcard dlls/$(1)/*.c))
$$(BUILD)/pe/$(1)/%.o: dlls/$(1)/%.c $$(GEN)/.stamp
	@mkdir -p $$(dir $$@)
	$$(MINGW) $$(PE_CFLAGS) -MMD -MP -c -o $$@ $$<
$$(WINLIB)/$(1).dll: $$($(1)_OBJS) dlls/$(1)/$(1).def $$($(1)_LIBS)
	@mkdir -p $$(dir $$@)
	$$(MINGW) $$(PE_DLL_LDFLAGS) -Wl,--out-implib,$$(LIB)/lib$(1).a -o $$@ $$($(1)_OBJS) dlls/$(1)/$(1).def $$($(1)_LIBS)
$$(LIB)/lib$(1).a: $$(WINLIB)/$(1).dll
-include $$($(1)_OBJS:.o=.d)
endef
$(foreach d,$(SIMPLE_DLLS),$(eval $(call simple_dll,$(d))))
SIMPLE_DLL_FILES := $(SIMPLE_DLLS:%=$(WINLIB)/%.dll)
all: $(SIMPLE_DLL_FILES)

# ---- DXVK (phase 8b): d3d11, dxgi, d3d10core, d3d9, d3d8 built from the
# third_party/dxvk submodule with its own meson cross file, unchanged. A
# first build takes ~10 min with -j3; each job needs ~1 GB, so DXVK_JOBS stays
# low. Under WSL a build directory on the Linux disk is much faster than one
# on /mnt (DXVK_BUILD=$$HOME/wb-dxvk).
ifneq ($(wildcard $(DXVK_SRC)/meson.build),)
DXVK_BUILD ?= $(BUILD)/dxvk
DXVK_JOBS  ?= 3
DXVK_DLLS  := d3d11 dxgi d3d10core d3d9 d3d8
DXVK_DIR_d3d11 := d3d11
DXVK_DIR_dxgi := dxgi
DXVK_DIR_d3d10core := d3d10
DXVK_DIR_d3d9 := d3d9
DXVK_DIR_d3d8 := d3d8
$(DXVK_BUILD)/build.ninja:
	# host flags (makepkg, distro builds) must not reach the mingw cross build: meson takes them from the environment
	env -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS \
		meson setup --cross-file $(DXVK_SRC)/build-win64.txt --buildtype release $(DXVK_BUILD) $(DXVK_SRC)
# ninja decides what is out of date; the copies below only change when a DLL does
.PHONY: dxvk-build
dxvk-build: $(DXVK_BUILD)/build.ninja
	ninja -C $(DXVK_BUILD) -j$(DXVK_JOBS) $(foreach d,$(DXVK_DLLS),src/$(DXVK_DIR_$(d))/$(d).dll)
define dxvk_dll
$$(WINLIB)/$(1).dll: dxvk-build
	@mkdir -p $$(WINLIB) $$(LIB)
	@cmp -s $$(DXVK_BUILD)/src/$$(DXVK_DIR_$(1))/$(1).dll $$@ || cp $$(DXVK_BUILD)/src/$$(DXVK_DIR_$(1))/$(1).dll $$@
	@cmp -s $$(DXVK_BUILD)/src/$$(DXVK_DIR_$(1))/$(1).dll.a $$(LIB)/lib$(1).a || cp $$(DXVK_BUILD)/src/$$(DXVK_DIR_$(1))/$(1).dll.a $$(LIB)/lib$(1).a
$$(LIB)/lib$(1).a: $$(WINLIB)/$(1).dll
endef
$(foreach d,$(DXVK_DLLS),$(eval $(call dxvk_dll,$(d))))
all: $(DXVK_DLLS:%=$(WINLIB)/%.dll)
endif

# ---- opengl32.dll (phase 7c-5): wgl.c + the generated GL thunks; exports = opengl32.def + the GL 1.1 names
OPENGL32 := $(WINLIB)/opengl32.dll
OPENGL32_OBJS := $(BUILD)/pe/opengl32/wgl.o $(BUILD)/pe/opengl32/gl_thunks.o
$(BUILD)/pe/opengl32/wgl.o: dlls/opengl32/wgl.c dlls/opengl32/glthunk.h include/wb/glinfo.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -Wno-cast-function-type -MMD -MP -c -o $@ $<
$(BUILD)/pe/opengl32/gl_thunks.o: $(GEN)/gl_thunks.c dlls/opengl32/glthunk.h include/wb/glinfo.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -Idlls/opengl32 -c -o $@ $<
$(GEN)/opengl32_all.def: dlls/opengl32/opengl32.def $(GEN)/opengl32_gl.def
	cat $^ > $@
$(OPENGL32): $(OPENGL32_OBJS) $(GEN)/opengl32_all.def $(LIB)/libuser32.a $(BASE_LIBS)
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libopengl32.a -o $@ $(OPENGL32_OBJS) $(GEN)/opengl32_all.def \
		$(LIB)/libuser32.a $(BASE_LIBS)
$(LIB)/libopengl32.a: $(OPENGL32)
-include $(BUILD)/pe/opengl32/wgl.d
all: $(OPENGL32)

# ---- vulkan-1.dll (phase 8a): vkGet*ProcAddr + the generated thunks
VULKAN1 := $(WINLIB)/vulkan-1.dll
VULKAN1_OBJS := $(BUILD)/pe/vulkan-1/vulkan.o $(BUILD)/pe/vulkan-1/vk_thunks.o
$(BUILD)/pe/vulkan-1/vulkan.o: dlls/vulkan-1/vulkan.c dlls/vulkan-1/vkthunk.h include/wb/vkinfo.h include/wb/glinfo.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -MMD -MP -c -o $@ $<
$(BUILD)/pe/vulkan-1/vk_thunks.o: $(GEN)/vk_thunks.c dlls/vulkan-1/vkthunk.h include/wb/glinfo.h $(GEN)/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_CFLAGS) -Wno-unused-function -Wno-unused-parameter -Idlls/vulkan-1 -c -o $@ $<
$(GEN)/vulkan-1_all.def: dlls/vulkan-1/vulkan-1.def $(GEN)/vulkan-1_vk.def
	cat $^ > $@
$(VULKAN1): $(VULKAN1_OBJS) $(GEN)/vulkan-1_all.def $(BASE_LIBS)
	@mkdir -p $(dir $@)
	$(MINGW) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(LIB)/libvulkan-1.a -o $@ $(VULKAN1_OBJS) $(GEN)/vulkan-1_all.def 		$(BASE_LIBS)
$(LIB)/libvulkan-1.a: $(VULKAN1)
-include $(BUILD)/pe/vulkan-1/vulkan.d
all: $(VULKAN1)

# the Khronos headers for the PE tests (mingw has none): the host's, unchanged
# the system's vulkan-headers, or the copy DXVK carries when they are not installed
VK_SYS := $(if $(wildcard /usr/include/vulkan/vulkan.h),/usr/include,$(CURDIR)/third_party/dxvk/include/vulkan/include)
VK_HEADERS := $(VK_SYS)/vulkan
$(GEN)/vkinc/.stamp:
	@mkdir -p $(GEN)/vkinc
	ln -sfn $(VK_HEADERS) $(GEN)/vkinc/vulkan
	[ ! -d $(VK_SYS)/vk_video ] || ln -sfn $(VK_SYS)/vk_video $(GEN)/vkinc/vk_video
	@touch $@

# ---- tests (linked against OUR import libraries: a missing export fails the build)
$(BUILD)/tests/hello.exe: tests/hello.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/nt_basic.exe: tests/nt_basic.c $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libntdll.a

$(BUILD)/tests/libapiset.a: tests/apiset.def
	@mkdir -p $(dir $@)
	$(DLLTOOL) -d $< -l $@

$(BUILD)/tests/ldr_dll.dll: tests/ldr_dll.c tests/ldr_dll.def $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) $(PE_DLL_LDFLAGS) -Wl,--out-implib,$(BUILD)/tests/libldr_dll.a \
		-o $@ $< tests/ldr_dll.def $(LIB)/libkernel32.a
$(BUILD)/tests/libldr_dll.a: $(BUILD)/tests/ldr_dll.dll

$(BUILD)/tests/ldr_dll2.dll: tests/ldr_dll2.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) $(PE_DLL_LDFLAGS) -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/ldr_basic.exe: tests/ldr_basic.c $(BUILD)/tests/libldr_dll.a $(BUILD)/tests/libapiset.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(BUILD)/tests/libldr_dll.a \
		$(BUILD)/tests/libapiset.a $(LIB)/libkernel32.a

$(BUILD)/tests/seh_basic.exe: tests/seh_basic.c tests/seh_asm.S $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ tests/seh_basic.c tests/seh_asm.S \
		$(LIB)/libkernel32.a $(LIB)/libntdll.a

$(BUILD)/tests/qt_core.exe: tests/qt_core.c tests/qt_core_asm.S $(LIB)/libkernel32.a $(LIB)/libuser32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ tests/qt_core.c tests/qt_core_asm.S \
		$(LIB)/libuser32.a $(LIB)/libkernel32.a $(LIB)/libntdll.a

$(BUILD)/tests/qt_hello.exe: tests/qt_hello.c $(LIB)/libkernel32.a $(LIB)/libuser32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libuser32.a $(LIB)/libkernel32.a

$(BUILD)/tests/fs_basic.exe: tests/fs_basic.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/reg_basic.exe: tests/reg_basic.c $(LIB)/libadvapi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libadvapi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/proc_basic.exe: tests/proc_basic.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/thread_ext.exe $(BUILD)/tests/tp_timer.exe: $(BUILD)/tests/%.exe: tests/%.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/inherit.exe $(BUILD)/tests/exit_threads.exe $(BUILD)/tests/job_basic.exe $(BUILD)/tests/open_other.exe $(BUILD)/tests/pipe_apc.exe: $(BUILD)/tests/%.exe: tests/%.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/shellexec.exe: tests/shellexec.c $(LIB)/libshell32.a $(LIB)/libadvapi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libshell32.a $(LIB)/libadvapi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/ipc_basic.exe: tests/ipc_basic.c $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libkernel32.a

$(BUILD)/tests/pipe_basic.exe: tests/pipe_basic.c $(LIB)/libadvapi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libadvapi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/afd_poll.exe: tests/afd_poll.c $(LIB)/libws2_32.a $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libws2_32.a $(LIB)/libkernel32.a $(LIB)/libntdll.a

$(BUILD)/tests/net_basic.exe: tests/net_basic.c $(LIB)/libws2_32.a $(LIB)/libiphlpapi.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libws2_32.a $(LIB)/libiphlpapi.a $(LIB)/libkernel32.a

$(BUILD)/tests/winhttp_basic.exe: tests/winhttp_basic.c $(LIB)/libwinhttp.a $(LIB)/libws2_32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libwinhttp.a $(LIB)/libws2_32.a $(LIB)/libkernel32.a

TLS_TEST_LIBS := $(LIB)/libsecur32.a $(LIB)/libcrypt32.a $(LIB)/libbcrypt.a $(LIB)/libadvapi32.a $(LIB)/libkernel32.a
$(BUILD)/tests/tls_basic.exe: tests/tls_basic.c tests/tls_basic_pfx.h $(TLS_TEST_LIBS)
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(TLS_TEST_LIBS)

COM_TEST_LIBS := $(LIB)/libcombase.a $(LIB)/libole32.a $(LIB)/librpcrt4.a $(LIB)/libkernel32.a
$(BUILD)/tests/com_basic.exe: tests/com_basic.c $(COM_TEST_LIBS)
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(COM_TEST_LIBS)

AUDIO_TEST_LIBS := $(LIB)/libwinmm.a $(LIB)/libole32.a $(LIB)/libmsacm32.a $(LIB)/libkernel32.a
$(BUILD)/tests/audio_basic.exe: tests/audio_basic.c $(AUDIO_TEST_LIBS)
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(AUDIO_TEST_LIBS)

$(BUILD)/tests/gui_basic.exe: tests/gui_basic.c $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/dpi_basic_rc.o: tests/dpi_basic.rc tests/dpi_basic.manifest
	@mkdir -p $(dir $@)
	x86_64-w64-mingw32-windres -I tests -o $@ $<
$(BUILD)/tests/dpi_basic.exe: tests/dpi_basic.c $(BUILD)/tests/dpi_basic_rc.o $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libshcore.a $(LIB)/libkernel32.a $(LIB)/libntdll.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(BUILD)/tests/dpi_basic_rc.o $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libshcore.a $(LIB)/libkernel32.a $(LIB)/libntdll.a

$(BUILD)/tests/gui_qtlike.exe: tests/gui_qtlike.c $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a $(LIB)/libdwmapi.a $(LIB)/libuxtheme.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libdwmapi.a $(LIB)/libuxtheme.a $(LIB)/libkernel32.a

# manual demo (a real window on the Wayland display): ./build/winbridge build/tests/gui_demo.exe
$(BUILD)/tests/gui_demo.exe: tests/gui_demo.c $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/gui_demo7b.exe: tests/gui_demo7b.c $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/child.exe: tests/child.c
	@mkdir -p $(dir $@)
	$(MINGW) $(CRT_FLAGS) -O2 -Wno-format -o $@ $<

# Ordinary programs: the normal mingw-w64 toolchain and CRT, exactly as a
# developer would build them for Windows (imports msvcrt.dll + kernel32.dll).
$(BUILD)/tests/crt_hello.exe: tests/crt_hello.c
	@mkdir -p $(dir $@)
	$(MINGW) $(CRT_FLAGS) -O2 -Wno-format -o $@ $<

$(BUILD)/tests/crt_files.exe: tests/crt_files.c
	@mkdir -p $(dir $@)
	$(MINGW) $(CRT_FLAGS) -O2 -Wno-format -o $@ $<

$(BUILD)/tests/cxx_eh.exe: tests/cxx_eh.cpp
	@mkdir -p $(dir $@)
	$(MINGW:gcc=g++) -O2 $(CXX_CRT_FLAGS) -o $@ $<

# Each test runs normally and relocated; when tests/expected/<name>.out
# exists, stdout must match it exactly.
test: all
	@fail=0; for t in $(TEST_EXES); do \
		name=$$(basename $$t .exe); exp=tests/expected/$$name.out; \
		for mode in normal relocated; do \
			if [ $$mode = relocated ]; then env="WB_FORCE_RELOC=1"; else env=""; fi; \
			env $$env WB_NO_DISPLAY=1 WB_PREFIX=$(abspath $(BUILD))/prefix WB_ENV_DXVK_LOG_LEVEL=none WB_ENV_WBTEST_PREFIX=$(abspath $(BUILD))/prefix WB_ENV_WBTEST_STUDIO="$(STUDIO_DIR)" \
				./$(BUILD)/winbridge $$t > $(BUILD)/tests/$$name.$$mode.out; rc=$$?; \
			res="exit=$$rc"; [ $$rc -eq 0 ] || fail=1; \
			if [ -f $$exp ]; then \
				if diff -u $$exp $(BUILD)/tests/$$name.$$mode.out > $(BUILD)/tests/$$name.$$mode.diff; then res="$$res output=ok"; \
				else res="$$res output=DIFF"; fail=1; cat $(BUILD)/tests/$$name.$$mode.diff; fi; \
			fi; \
			echo "== $$name ($$mode): $$res"; \
		done; \
	done; \
	for s in tests/scripts/*.bat; do \
		name=script_$$(basename $$s .bat); exp=tests/expected/$$name.out; \
		WB_PREFIX=$(abspath $(BUILD))/prefix WB_ENV_WBTEST_BIN="Z:$(abspath $(BUILD))/tests" \
			./$(BUILD)/winbridge $(CMD_EXE) /c "Z:$$(pwd)/$$s" alpha beta > $(BUILD)/tests/$$name.out; rc=$$?; \
		res="exit=$$rc"; [ $$rc -eq 0 ] || fail=1; \
		if diff -u $$exp $(BUILD)/tests/$$name.out > $(BUILD)/tests/$$name.diff; then res="$$res output=ok"; \
		else res="$$res output=DIFF"; fail=1; cat $(BUILD)/tests/$$name.diff; fi; \
		echo "== $$name (cmd.exe): $$res"; \
	done; exit $$fail

clean:
	rm -rf $(BUILD)

# Installed layout: winbridge finds its DLLs at <dir of the binary>/lib/x86_64-windows
# and the GUI driver at <dir>/lib/winbridge-gui.so (src/wbcore/path.c), so everything
# goes under $(LIBEXECDIR) and $(BINDIR)/winbridge is a symlink (/proc/self/exe
# resolves it). Packages: make install PREFIX=/usr DESTDIR="$pkgdir".
PREFIX     ?= /usr/local
BINDIR     ?= $(PREFIX)/bin
LIBEXECDIR ?= $(PREFIX)/lib/winbridge
.PHONY: install uninstall
install: all
	install -Dm755 $(BUILD)/winbridge $(DESTDIR)$(LIBEXECDIR)/winbridge
	install -Dm755 $(GUI_SO) $(DESTDIR)$(LIBEXECDIR)/lib/winbridge-gui.so
	install -d $(DESTDIR)$(LIBEXECDIR)/lib/x86_64-windows
	install -m644 $(WINLIB)/*.dll $(WINLIB)/*.exe $(DESTDIR)$(LIBEXECDIR)/lib/x86_64-windows/
	install -d $(DESTDIR)$(LIBEXECDIR)/tools
	install -m755 tools/register-url-protocol.sh tools/instalar-studio.sh tools/baixar-studio.py tools/pe-icone.py \
		tools/studio-presence.py tools/chaveiro.sh \
		$(DESTDIR)$(LIBEXECDIR)/tools/
	install -d $(DESTDIR)$(BINDIR)
	ln -sf $(LIBEXECDIR)/winbridge $(DESTDIR)$(BINDIR)/winbridge
	ln -sf $(LIBEXECDIR)/tools/instalar-studio.sh $(DESTDIR)$(BINDIR)/winbridge-studio-setup

uninstall:
	rm -rf $(DESTDIR)$(LIBEXECDIR)
	rm -f $(DESTDIR)$(BINDIR)/winbridge $(DESTDIR)$(BINDIR)/winbridge-studio-setup

-include $(HOST_OBJS:.o=.d) $(NTDLL_OBJS:.o=.d) $(K32_OBJS:.o=.d) $(GDI32_OBJS:.o=.d) $(USER32_OBJS:.o=.d)

$(BUILD)/tests/vk_basic.exe: tests/vk_basic.c $(LIB)/libvulkan-1.a $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a $(GEN)/vkinc/.stamp
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -I$(GEN)/vkinc -Wl,-e,start -o $@ $< $(LIB)/libvulkan-1.a $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a

$(BUILD)/tests/d3d11_basic.exe: tests/d3d11_basic.c tests/d3d11_basic_shaders.h $(LIB)/libd3d11.a $(LIB)/libdxgi.a $(LIB)/libuser32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libd3d11.a $(LIB)/libdxgi.a $(LIB)/libuser32.a $(LIB)/libkernel32.a

$(BUILD)/tests/gl_basic.exe $(BUILD)/tests/gl_resize.exe: $(BUILD)/tests/%.exe: tests/%.c $(LIB)/libopengl32.a $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libopengl32.a $(LIB)/libuser32.a $(LIB)/libgdi32.a $(LIB)/libkernel32.a

# Performance track (docs/PLANO.md 6.1): `make bench` runs the micro-benchmarks
# under WinBridge; run build/bench/wbbench.exe on Windows to compare.
# BENCH_FILTER=<substring> limits the run.
.PHONY: bench
$(BUILD)/bench/wbbench.exe: tools/bench/wbbench.c $(LIB)/libshell32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -O2 -Wl,-e,start -o $@ $< $(LIB)/libshell32.a $(LIB)/libkernel32.a

bench: all $(BUILD)/bench/wbbench.exe
	@WB_NO_DISPLAY=1 WB_PREFIX=$(abspath $(BUILD))/prefix ./$(BUILD)/winbridge $(BUILD)/bench/wbbench.exe $(BENCH_FILTER)

$(BUILD)/tests/dwrite_basic.exe: tests/dwrite_basic.c $(LIB)/libdwrite.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libdwrite.a $(LIB)/libkernel32.a

$(BUILD)/tests/dnd_basic.exe: tests/dnd_basic.c $(LIB)/libole32.a $(LIB)/libuser32.a $(LIB)/libkernel32.a
	@mkdir -p $(dir $@)
	$(MINGW) $(TEST_CFLAGS) -Wl,-e,start -o $@ $< $(LIB)/libole32.a $(LIB)/libuser32.a $(LIB)/libkernel32.a
