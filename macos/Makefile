# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# macos/Makefile - the Mac build of emu-usb (docs/macos-plan.md).
#
# Day one on a Mac:   cd macos && make && make test
#                     ./build/stream_test --help      (needs a box plugged in)
# Everything under macos/ is Apple-specific; the shared sources are
# referenced in place from ../engine, ../hub and ../model.
#
# Universal by default (arm64 + x86_64): `make ARCHS="-arch arm64"` for a
# quicker native-only build. MIN_OS is the floor we intend to support; the
# helper-process sandbox is the risk on older releases and has to be
# tested, not assumed.

REPO      := ..
ENGINE    := $(REPO)/engine
HUB       := $(REPO)/hub
MODEL     := $(REPO)/model
BUILD     := build

ARCHS     ?= -arch arm64 -arch x86_64
MIN_OS    ?= 12.0
CC        ?= clang
CXX       ?= clang++
INCS      := -I$(ENGINE) -I$(HUB) -I$(MODEL) -I$(REPO)/third_party
WARN      := -Wall -Wextra -Werror -Wno-unused-parameter
CFLAGS    ?= -O2 -g $(WARN) $(ARCHS) -mmacosx-version-min=$(MIN_OS) $(INCS)
CXXFLAGS  ?= $(CFLAGS) -std=c++17

# LOCAL SIGNING - this Mac only, never the package (build-pkg.sh re-signs
# everything itself: ad-hoc, or a Developer ID). A code-signing certificate
# named "emusbk local signing" in the keychain signs hubd, the panel and the
# Netplay: one identity across rebuilds, so macOS remembers their
# microphone permission - an ad-hoc signature is new every build, and a
# rebuilt hubd read "denied" and forgot every Allow (2026-12-10). The
# plug-ins stay ad-hoc (Core Audio and CoreMIDI load them; they need no
# permission). No such certificate: everything ad-hoc, as before.
LOCAL_SIGN := $(shell security find-identity -p codesigning 2>/dev/null | grep -q '"emusbk local signing"' && echo 'emusbk local signing')
SIGN_ME    := $(if $(LOCAL_SIGN),$(LOCAL_SIGN),-)
LDFLAGS   ?= $(ARCHS) -mmacosx-version-min=$(MIN_OS)
FRAMEWORKS:= -framework CoreFoundation -framework IOKit

# The hub's flags: the same relaxations linux/meson.build gives it (debug
# tracing on; MSVC-only pragmas and the zero-initialiser idiom are fine).
HUB_CXXFLAGS := $(CXXFLAGS) -DEMU_DEBUG -Wno-missing-field-initializers -Wno-unknown-pragmas

# The products, then the test and diagnostic programs - each of those built
# where its source is: the public source tree carries none of them, so
# `make` there builds the products alone. tools/render-icon.swift is not
# one of them: it draws the apps' icons, a build step.
PRODUCTS := libs hubd hal panel midi netplay
tool      = $(if $(wildcard $(2)),$(1))
TOOLS    := $(call tool,os_test,tools/os_test.c) \
            $(call tool,ident_test,$(ENGINE)/emusbk_identity_test.c) \
            $(call tool,stream_test,$(REPO)/windows/tools/smoke/emusbk_stream.c) \
            $(call tool,hal_sim,tools/hal_sim.c) $(call tool,hal_host,tools/hal_host.c) \
            $(call tool,ca_test,tools/ca_test.c) $(call tool,rt_test,tools/rt_test.c) \
            $(call tool,hubctl,tools/hubctl.c) $(call tool,midi_test,tools/midi_test.c)

all: $(PRODUCTS) $(TOOLS)

# ---- the portability layer --------------------------------------------------
OS_OBJ    := $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o $(BUILD)/emusbk_settings_file.o

$(BUILD)/emusbk_os_posix.o: $(ENGINE)/emusbk_os_posix.c $(ENGINE)/emusbk_os.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/emusbk_os_mac.o: os/emusbk_os_mac.c $(ENGINE)/emusbk_os.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
# The settings store: one file, shared with Linux (engine/emusbk_settings_file.c
# says why not CFPreferences).
$(BUILD)/emusbk_settings_file.o: $(ENGINE)/emusbk_settings_file.c $(ENGINE)/emusbk_settings.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# The day-one test: the OS layer and the settings store round-tripped.
$(BUILD)/os_test: tools/os_test.c $(OS_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(FRAMEWORKS)

# The identity rule (engine/emusbk_identity.h), header-only.
$(BUILD)/ident_test: $(ENGINE)/emusbk_identity_test.c $(ENGINE)/emusbk_identity.h | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

# ---- the engine on the IOKit transport --------------------------------------
ENGINE_OBJ := $(BUILD)/emusbk_engine.o $(BUILD)/emusbk_boxctl.o $(BUILD)/emusbk_transport_iokit.o $(BUILD)/emusbk_fwupdate.o

$(BUILD)/emusbk_engine.o: $(ENGINE)/emusbk_engine.c $(ENGINE)/emusbk_engine.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/emusbk_boxctl.o: $(ENGINE)/emusbk_boxctl.c $(ENGINE)/emusbk_boxctl.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/emusbk_fwupdate.o: $(ENGINE)/emusbk_fwupdate.c $(ENGINE)/emusbk_fwupdate.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/emusbk_transport_iokit.o: transport/emusbk_transport_iokit.c transport/emusbk_transport_iokit.h $(ENGINE)/emusbk_transport.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

# The streaming test: the smoke test, shared C (windows/tools/smoke).
$(BUILD)/stream_test: $(REPO)/windows/tools/smoke/emusbk_stream.c $(ENGINE_OBJ) $(OS_OBJ)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS) $(FRAMEWORKS)

# ---- the hub (shared C++) and the model (shared C), as static libraries ----
# They are what the hub host (the Mac's emusbk-hubd) and the control app
# link; built here so a shared-code change that breaks the Mac is seen.
HUB_SRC := $(wildcard $(HUB)/emusbk_hub*.cpp) $(HUB)/emusbk_resampler.cpp \
           $(HUB)/emusbk_resampler_var.cpp $(HUB)/emusbk_wavwriter.cpp
HUB_OBJ := $(patsubst $(HUB)/%.cpp,$(BUILD)/hub/%.o,$(HUB_SRC)) $(BUILD)/hub/emusbk_aggregate_cfg_posix.o
MODEL_OBJ := $(BUILD)/model/emusbk_model.o $(BUILD)/model/emusbk_presets.o

$(BUILD)/hub/%.o: $(HUB)/%.cpp $(wildcard $(HUB)/*.h) | $(BUILD)/hub
	$(CXX) $(HUB_CXXFLAGS) -c $< -o $@
$(BUILD)/hub/emusbk_aggregate_cfg_posix.o: os/emusbk_aggregate_cfg_posix.c | $(BUILD)/hub
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/model/%.o: $(MODEL)/%.c $(wildcard $(MODEL)/*.h) | $(BUILD)/model
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libemusbk_hub.a: $(HUB_OBJ)
	libtool -static -o $@ $^
$(BUILD)/libemusbk_model.a: $(MODEL_OBJ)
	libtool -static -o $@ $^

libs: $(BUILD)/libemusbk_hub.a $(BUILD)/libemusbk_model.a

# ---- the Vaux core (net/, docs/vaux-plan.md): hubd's agent and the
# Player link it; defined here, before either rule reads it.
NET_DIR := ../net
NET_C   := $(NET_DIR)/emusbk_netsys_posix.c $(NET_DIR)/emusbk_netctl.c $(NET_DIR)/emusbk_netrecv.c $(NET_DIR)/emusbk_rtp.c
NET_OBJ := $(patsubst $(NET_DIR)/%.c,$(BUILD)/net/%.o,$(NET_C))
# The panel's Find endpoints needs only the sockets and the control codec.
NET_CTL_OBJ := $(BUILD)/net/emusbk_netsys_posix.o $(BUILD)/net/emusbk_netctl.o

# EVERY hubd and panel object depends on the shared headers: hubd_xpc.o and
# hubclient.o carry EmusbkHubStatus across XPC, and when the struct grew
# (2026-12-07, the Vaux status) stale copies of them left the panel saying
# the service was not running while it played. Rebuilding a little more
# than needed beats a struct of two sizes.
SHARED_H := $(wildcard $(ENGINE)/*.h) $(wildcard $(HUB)/*.h) $(wildcard $(MODEL)/*.h) $(wildcard $(NET_DIR)/*.h) $(wildcard shared/*.h)

# VERSIONS: engine/emusbk_version.h is the one source (CLAUDE1.md,
# *Versioning*). A bundle's Info.plist figures are placeholders; each bundle
# is stamped here from its part's EMUSBK_<PART>_VERSION_STR and _REV:
#   $(call stamp,<Info.plist, quoted if it has spaces>,<PART>)   PART: MAC_PANEL MAC_HAL MAC_MIDI NETPLAYD
VERSION_H := $(ENGINE)/emusbk_version.h
verstr = $(shell sed -n 's/^\#define EMUSBK_$(1)_VERSION_STR *"\(.*\)".*/\1/p' $(VERSION_H))
verrev = $(shell sed -n 's/^\#define EMUSBK_$(1)_VERSION_REV *\([0-9]*\).*/\1/p' $(VERSION_H))
stamp  = plutil -replace CFBundleShortVersionString -string "$(call verstr,$(2))" $(1) && \
         plutil -replace CFBundleVersion -string "$(call verrev,$(2))" $(1)

# ---- emusbk-hubd: the hub host (docs/macos-plan.md, order of work step 1) --
# Owns the boxes (both directions, IOKit hotplug), runs the hub in-process.
# Linked with the C++ driver for the hub library.
$(BUILD)/hubd/emusbk_hubd.o: hubd/emusbk_hubd.c hubd/hal_box.h hubd/hubd_xpc.h hubd/vdev.h hubd/adev.h shared/emusbk_hal_region.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/hal_box.o: hubd/hal_box.c hubd/hal_box.h shared/emusbk_hal_region.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/hubd_xpc.o: hubd/hubd_xpc.c hubd/hubd_xpc.h hubd/desc_dump.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/fw_flash.o: hubd/fw_flash.c hubd/fw_flash.h $(ENGINE)/emusbk_fwupdate.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/desc_dump.o: hubd/desc_dump.c hubd/desc_dump.h $(ENGINE)/emusbk_descfmt.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/emusbk_descfmt.o: $(ENGINE)/emusbk_descfmt.c $(ENGINE)/emusbk_descfmt.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/adev.o: hubd/adev.c hubd/adev.h hubd/hal_box.h hubd/hubd_xpc.h shared/emusbk_hal_region.h shared/emusbk_latency.h $(HUB)/emusbk_ring_io.h $(HUB)/emusbk_aggregate_cfg.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/vdev.o: hubd/vdev.c hubd/vdev.h hubd/hal_box.h hubd/hubd_xpc.h shared/emusbk_hal_region.h $(HUB)/emusbk_ring_io.h $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubd/hub_glue.o: hubd/hub_glue.cpp $(wildcard $(HUB)/*.h) $(SHARED_H) | $(BUILD)/hubd
	$(CXX) $(HUB_CXXFLAGS) -c $< -o $@
# A Vaux whose far side is a device of this Mac (docs/vaux-plan.md, item 7)
# plays it with the Mac Netplay's own Core Audio backend, as the Windows hub
# links the Netplay's Windows-audio one.
$(BUILD)/hubd/np_coreaudio.o: netplayd/emusbk_netplayd_coreaudio.c netplayd/emusbk_netplayd.h $(wildcard $(NET_DIR)/*.h) $(SHARED_H) | $(BUILD)/hubd
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/emusbk-hubd: $(BUILD)/hubd/emusbk_hubd.o $(BUILD)/hubd/hal_box.o $(BUILD)/hubd/hubd_xpc.o $(BUILD)/hubd/desc_dump.o $(BUILD)/hubd/emusbk_descfmt.o $(BUILD)/hubd/fw_flash.o $(BUILD)/hubd/vdev.o $(BUILD)/hubd/adev.o $(BUILD)/hubd/hub_glue.o $(BUILD)/hubd/np_coreaudio.o $(BUILD)/libemusbk_hub.a $(BUILD)/libemusbk_model.a $(ENGINE_OBJ) $(OS_OBJ) $(NET_OBJ)
	$(CXX) $^ -o $@ $(LDFLAGS) $(FRAMEWORKS) -framework CoreAudio -framework AudioToolbox -framework AVFoundation
	codesign --force -s "$(SIGN_ME)" -i com.emusbk.hubd $@

hubd: $(BUILD)/emusbk-hubd

# A stand-in for the HAL plug-in's IO cycle, against a running hubd's box
# region (step 2's test: the clock, the placement, the round trip).
$(BUILD)/hal_sim: tools/hal_sim.c shared/emusbk_hal_region.h $(ENGINE_OBJ) $(OS_OBJ)
	$(CC) $(CFLAGS) tools/hal_sim.c $(ENGINE_OBJ) $(OS_OBJ) -o $@ $(LDFLAGS) $(FRAMEWORKS)

hal_sim: $(BUILD)/hal_sim

# ---- the HAL plug-in (step 3): build/emusbk.driver, ad-hoc signed ------------
# Not installed by this Makefile: step 3c's install script does that, with
# the owner's go-ahead (it needs admin rights and restarts coreaudiod).
HAL_BUNDLE := $(BUILD)/emusbk.driver
HAL_EXE    := $(HAL_BUNDLE)/Contents/MacOS/emusbk
$(HAL_EXE): hal/emusbk_hal.c hal/hal_source.c hal/hal_source.h shared/emusbk_hal_region.h shared/emusbk_latency.h $(VERSION_H) $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o
	mkdir -p $(HAL_BUNDLE)/Contents/MacOS
	$(CC) $(CFLAGS) -bundle hal/emusbk_hal.c hal/hal_source.c $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o \
	    -o $@ $(LDFLAGS) -framework CoreFoundation -framework CoreAudio
$(HAL_BUNDLE)/Contents/Info.plist: hal/Info.plist $(VERSION_H)
	mkdir -p $(HAL_BUNDLE)/Contents
	cp $< $@
	$(call stamp,$@,MAC_HAL)
$(BUILD)/emusbk.driver.signed: $(HAL_EXE) $(HAL_BUNDLE)/Contents/Info.plist
	codesign --force --sign - $(HAL_BUNDLE)
	codesign --verify --strict $(HAL_BUNDLE)
	touch $@

hal: $(BUILD)/emusbk.driver.signed

# Loads the bundle the way coreaudiod does, outside it, and drives its IO.
$(BUILD)/hal_host: tools/hal_host.c shared/emusbk_hal_region.h $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o
	$(CC) $(CFLAGS) tools/hal_host.c $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o -o $@ $(LDFLAGS) \
	    -framework CoreFoundation -framework CoreAudio

hal_host: $(BUILD)/hal_host

# A real Core Audio client of the INSTALLED plug-in (step 3c).
$(BUILD)/ca_test: tools/ca_test.c shared/emusbk_hal_region.h $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o
	$(CC) $(CFLAGS) tools/ca_test.c $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o -o $@ $(LDFLAGS) \
	    -framework CoreFoundation -framework CoreAudio

ca_test: $(BUILD)/ca_test
$(BUILD)/rt_test: tools/rt_test.c
	$(CC) $(CFLAGS) tools/rt_test.c -o $@ $(LDFLAGS) -framework CoreFoundation -framework CoreAudio
rt_test: $(BUILD)/rt_test

# ---- the Netplay's shared parts (docs/vaux-plan.md) ---------------------
# The shared net/ core on the POSIX socket shim and the hub's resampler (the
# receiver's converter, as the Windows Netplay links it). The program is the
# Netplay app (netplay: below); until 2026-12-07 it was emusbk-netplayd, a
# command-line Player.
$(BUILD)/net:
	mkdir -p $@
$(BUILD)/net/%.o: $(NET_DIR)/%.c $(wildcard $(NET_DIR)/*.h) | $(BUILD)/net
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/net/np_resampler.o: $(HUB)/emusbk_resampler.cpp $(wildcard $(HUB)/*.h) | $(BUILD)/net
	$(CXX) $(CXXFLAGS) -Wno-unknown-pragmas -Wno-missing-field-initializers -c $< -o $@
$(BUILD)/net/np_resampler_var.o: $(HUB)/emusbk_resampler_var.cpp $(wildcard $(HUB)/*.h) | $(BUILD)/net
	$(CXX) $(CXXFLAGS) -Wno-unknown-pragmas -Wno-missing-field-initializers -c $< -o $@

# ---- MIDI: the 0404's MIDI In / Out in CoreMIDI -----------------------------
# A MIDI driver plug-in MIDIServer loads (midi/emusbk_midi.c); it claims only
# the MIDI interface, so it runs beside hubd. The same enumeration as hubd
# (the transport's, for the identity rule) - nothing of it is opened.
MIDI_BUNDLE := $(BUILD)/emusbk.plugin
MIDI_EXE    := $(MIDI_BUNDLE)/Contents/MacOS/emusbk_midi

$(BUILD)/usbmidi.o: midi/usbmidi.c midi/usbmidi.h | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(MIDI_EXE): midi/emusbk_midi.c midi/usbmidi.h shared/emusbk_midi_hold.h shared/emusbk_box_label.h $(BUILD)/usbmidi.o \
             $(BUILD)/emusbk_transport_iokit.o $(OS_OBJ)
	mkdir -p $(MIDI_BUNDLE)/Contents/MacOS
	$(CC) $(CFLAGS) -bundle midi/emusbk_midi.c $(BUILD)/usbmidi.o $(BUILD)/emusbk_transport_iokit.o \
	    $(OS_OBJ) -o $@ $(LDFLAGS) \
	    -framework CoreFoundation -framework IOKit -framework CoreMIDI
$(MIDI_BUNDLE)/Contents/Info.plist: midi/Info.plist $(VERSION_H)
	mkdir -p $(MIDI_BUNDLE)/Contents
	cp $< $@
	$(call stamp,$@,MAC_MIDI)
$(BUILD)/emusbk.plugin.signed: $(MIDI_EXE) $(MIDI_BUNDLE)/Contents/Info.plist
	codesign --force --sign - $(MIDI_BUNDLE)
	codesign --verify --strict $(MIDI_BUNDLE)
	touch $@

midi: $(BUILD)/emusbk.plugin.signed

# The codec's tests (make test), and the installed driver through CoreMIDI.
$(BUILD)/midi_test: tools/midi_test.c $(BUILD)/usbmidi.o
	$(CC) $(CFLAGS) tools/midi_test.c $(BUILD)/usbmidi.o -o $@ $(LDFLAGS) -framework CoreFoundation -framework CoreMIDI

midi_test: $(BUILD)/midi_test

# ---- the control app's client of hubd (step 4) -----------------------------
# app/hubclient.c fills the model's EmuHubApi over XPC; the Swift app links it
# (step 5). tools/hubctl drives every entry from a shell.
$(BUILD)/app/hubclient.o: app/hubclient.c app/hubclient.h hubd/hubd_xpc.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/hubctl: tools/hubctl.c $(BUILD)/app/hubclient.o $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o
	$(CC) $(CFLAGS) tools/hubctl.c $(BUILD)/app/hubclient.o $(BUILD)/emusbk_os_posix.o $(BUILD)/emusbk_os_mac.o \
	    -o $@ $(LDFLAGS) -framework CoreFoundation

hubctl: $(BUILD)/hubctl

# ---- the control app (step 5): SwiftUI over the shared model ------------------
# app/panel_core.c wraps the model for Swift (UTF-8, plain ints); the Swift
# sources import it through the bridging header. swiftc once per
# architecture, lipo into one binary, a hand-made bundle (Command Line Tools,
# no Xcode), ad-hoc signed like the plug-in.
PANEL      := $(BUILD)/emusbk-panel.app
PANEL_SWIFT := $(wildcard app/swift/*.swift)
PANEL_C    := $(BUILD)/app/panel_core.o $(BUILD)/app/panel_mixer.o $(BUILD)/app/latcal.o $(BUILD)/app/panel_agg.o $(BUILD)/app/panel_net.o $(BUILD)/app/np_list.o $(BUILD)/hub/emusbk_aggregate_cfg_posix.o $(BUILD)/app/hubclient.o $(BUILD)/libemusbk_model.a $(ENGINE_OBJ) $(OS_OBJ) $(NET_CTL_OBJ)
SWIFTFLAGS := -O -parse-as-library -import-objc-header app/Panel-Bridging.h \
              -Xcc -I$(ENGINE) -Xcc -I$(HUB) -Xcc -I$(MODEL) -Xcc -I$(REPO)/third_party

$(BUILD)/app/panel_core.o: app/panel_core.c app/panel_core.h app/panel_internal.h app/hubclient.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/app/panel_agg.o: app/panel_agg.c app/panel_agg.h app/panel_core.h app/panel_internal.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
# The Vaux dialog's "device of this computer" lists: the Mac Netplay's
# Core Audio backend, NpCaList alone (NP_LIST_ONLY) - the ids hubd opens.
$(BUILD)/app/np_list.o: netplayd/emusbk_netplayd_coreaudio.c netplayd/emusbk_netplayd.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -DNP_LIST_ONLY -c $< -o $@
$(BUILD)/app/panel_net.o: app/panel_net.c app/panel_net.h app/panel_core.h app/panel_internal.h $(wildcard $(NET_DIR)/*.h) $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/app/latcal.o: app/latcal.c app/latcal.h app/panel_core.h app/panel_internal.h app/hubclient.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/app/panel_mixer.o: app/panel_mixer.c app/panel_mixer.h app/panel_internal.h $(HUB)/emusbk_strips.h $(SHARED_H) | $(BUILD)/app
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/app/emusbk-panel-arm64: $(PANEL_SWIFT) app/Panel-Bridging.h $(PANEL_C)
	swiftc $(SWIFTFLAGS) -target arm64-apple-macos13.0 $(PANEL_SWIFT) $(PANEL_C) -o $@ \
	    -framework CoreFoundation -framework IOKit -framework CoreAudio
$(BUILD)/app/emusbk-panel-x86_64: $(PANEL_SWIFT) app/Panel-Bridging.h $(PANEL_C)
	swiftc $(SWIFTFLAGS) -target x86_64-apple-macos13.0 $(PANEL_SWIFT) $(PANEL_C) -o $@ \
	    -framework CoreFoundation -framework IOKit -framework CoreAudio
# The icon is the Windows panel's (windows/panel/emusbk_icon.svg, the source
# of emusbk_panel.ico), drawn by tools/render-icon.swift: AppIcon.icns for
# Finder and the alerts, the SVG itself for the menu bar item (drawn at its
# size there, as Windows' tray icon is).
ICON_SVG := $(REPO)/windows/panel/emusbk_icon.svg
$(BUILD)/render-icon: tools/render-icon.swift | $(BUILD)
	swiftc -O $< -o $@
$(BUILD)/app/AppIcon.icns: $(ICON_SVG) $(BUILD)/render-icon | $(BUILD)/app
	$(BUILD)/render-icon --svg $(ICON_SVG) --icns $@

$(BUILD)/emusbk-panel.signed: $(BUILD)/app/emusbk-panel-arm64 $(BUILD)/app/emusbk-panel-x86_64 app/Info.plist $(VERSION_H) $(BUILD)/app/AppIcon.icns
	rm -rf $(PANEL)
	mkdir -p $(PANEL)/Contents/MacOS $(PANEL)/Contents/Resources
	lipo -create $(BUILD)/app/emusbk-panel-arm64 $(BUILD)/app/emusbk-panel-x86_64 -output $(PANEL)/Contents/MacOS/emusbk-panel
	cp app/Info.plist $(PANEL)/Contents/Info.plist
	$(call stamp,$(PANEL)/Contents/Info.plist,MAC_PANEL)
	cp $(BUILD)/app/AppIcon.icns $(PANEL)/Contents/Resources/AppIcon.icns
	cp $(ICON_SVG) $(PANEL)/Contents/Resources/emusbk_icon.svg
	codesign --force -s "$(SIGN_ME)" $(PANEL)
	touch $@

panel: $(BUILD)/emusbk-panel.signed

# ---- the Netplay (docs/vaux-plan.md): build/emusbk Netplay.app -------------
# The Windows Netplay's program on the Mac: the session and the
# configuration in C (netplayd/), the menu bar item, its menu, dialogs and
# panel in Swift (netplay/swift/) through the bridging header. Built as the
# panel is: swiftc per architecture, lipo, a hand-made bundle, ad-hoc
# signed. Its own app, apart from the suite's - as on Windows, it is
# installed on computers without the suite.
NETPLAY      := $(BUILD)/emusbk Netplay.app
NETPLAY_Q    := "$(NETPLAY)"
NETPLAY_SWIFT := $(wildcard netplay/swift/*.swift)
NETPLAY_C    := $(BUILD)/netplay/session.o $(BUILD)/netplay/cfg.o $(BUILD)/netplay/coreaudio.o $(NET_OBJ) $(BUILD)/net/np_resampler.o $(BUILD)/net/np_resampler_var.o
NETPLAY_SWIFTFLAGS := -O -parse-as-library -import-objc-header netplay/Netplay-Bridging.h \
              -Xcc -I$(ENGINE) -Xcc -I$(HUB) -Xcc -I$(MODEL) -Xcc -I$(REPO)/third_party
NETPLAY_H    := netplayd/emusbk_netplayd.h netplayd/emusbk_netplayd_app.h $(SHARED_H)
$(BUILD)/netplay:
	mkdir -p $@
$(BUILD)/netplay/session.o: netplayd/emusbk_netplayd.c $(NETPLAY_H) | $(BUILD)/netplay
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/netplay/cfg.o: netplayd/emusbk_netplayd_cfg.c $(NETPLAY_H) | $(BUILD)/netplay
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/netplay/coreaudio.o: netplayd/emusbk_netplayd_coreaudio.c $(NETPLAY_H) | $(BUILD)/netplay
	$(CC) $(CFLAGS) -c $< -o $@
NETPLAY_LIBS := -framework CoreFoundation -framework CoreAudio -framework AudioToolbox -framework AVFoundation -framework SystemConfiguration -lc++
$(BUILD)/netplay/emusbk-netplayd-arm64: $(NETPLAY_SWIFT) netplay/Netplay-Bridging.h $(NETPLAY_C)
	swiftc $(NETPLAY_SWIFTFLAGS) -target arm64-apple-macos13.0 $(NETPLAY_SWIFT) $(NETPLAY_C) -o $@ $(NETPLAY_LIBS)
$(BUILD)/netplay/emusbk-netplayd-x86_64: $(NETPLAY_SWIFT) netplay/Netplay-Bridging.h $(NETPLAY_C)
	swiftc $(NETPLAY_SWIFTFLAGS) -target x86_64-apple-macos13.0 $(NETPLAY_SWIFT) $(NETPLAY_C) -o $@ $(NETPLAY_LIBS)
NETPLAY_SVG := $(REPO)/windows/netplayd/emusbk_netplayd_icon.svg
$(BUILD)/netplay/AppIcon.icns: $(NETPLAY_SVG) $(BUILD)/render-icon | $(BUILD)/netplay
	$(BUILD)/render-icon --svg $(NETPLAY_SVG) --icns $@
# The bundle's version is the program's - the one number Windows and the
# Mac share (EMUSBK_NETPLAYD_*).
$(BUILD)/netplay.signed: $(BUILD)/netplay/emusbk-netplayd-arm64 $(BUILD)/netplay/emusbk-netplayd-x86_64 netplay/Info.plist $(VERSION_H) $(BUILD)/netplay/AppIcon.icns
	rm -rf $(NETPLAY_Q)
	mkdir -p $(NETPLAY_Q)/Contents/MacOS $(NETPLAY_Q)/Contents/Resources
	lipo -create $(BUILD)/netplay/emusbk-netplayd-arm64 $(BUILD)/netplay/emusbk-netplayd-x86_64 -output $(NETPLAY_Q)/Contents/MacOS/emusbk-netplayd
	cp netplay/Info.plist $(NETPLAY_Q)/Contents/Info.plist
	$(call stamp,$(NETPLAY_Q)/Contents/Info.plist,NETPLAYD)
	cp $(BUILD)/netplay/AppIcon.icns $(NETPLAY_Q)/Contents/Resources/AppIcon.icns
	codesign --force -s "$(SIGN_ME)" $(NETPLAY_Q)
	touch $@

netplay: $(BUILD)/netplay.signed

# ---- the installer package (step 6): build/EmuUsbAudioNG-Setup-<suite>.pkg ---
# One package with choices - Routing, E-MU MIDI, Netplay (item 9); the
# Netplay's own package is retired.
pkg:
	packaging/build-pkg.sh

packages: pkg

# ---- next (docs/macos-plan.md, "Order of work") ----------------------------
# hal:  ...    the AudioServerPlugIn bundle (Contents/MacOS + Info.plist)
# app:  ...    the control panel

os_test:     $(BUILD)/os_test
ident_test:  $(BUILD)/ident_test
stream_test: $(BUILD)/stream_test

test: os_test ident_test midi_test
	./$(BUILD)/os_test
	./$(BUILD)/ident_test
	./$(BUILD)/midi_test

$(BUILD) $(BUILD)/hub $(BUILD)/model $(BUILD)/hubd $(BUILD)/app:
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: all libs hubd hal_sim hal hal_host ca_test rt_test hubctl panel midi midi_test netplay pkg packages os_test ident_test stream_test test clean
