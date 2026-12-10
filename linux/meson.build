# Copyright (C) 2026 bouncyball
# Licensed under the GNU General Public License v3.0 or later; see the LICENSE file at the project's root.
# SPDX-License-Identifier: GPL-3.0-or-later

# linux/meson.build - the Linux build of emu-usb (docs/linux-plan.md).
#
# Day one:   cd linux && meson setup build && meson compile -C build
#            ./build/os_test
# Everything under linux/ is Linux-specific; the shared sources are
# referenced in place from ../engine, ../hub and ../model.

project('emu-usb', 'c', 'cpp',
        version: '0.1',
        default_options: ['c_std=c11', 'cpp_std=c++17', 'warning_level=2', 'werror=true',
                          'buildtype=debugoptimized'])

repo   = meson.current_source_dir() / '..'
engine = repo / 'engine'
hub    = repo / 'hub'
model  = repo / 'model'

inc = include_directories('../engine', '../hub', '../model', '../third_party')

cc = meson.get_compiler('c')
common_c_args = ['-D_GNU_SOURCE', '-Wno-unused-parameter']

libsystemd = dependency('libsystemd', required: false)
os_c_args = common_c_args
if libsystemd.found()
  os_c_args += ['-DEMU_HAVE_SDBUS']
endif
threads = dependency('threads')
rt      = cc.find_library('rt', required: false)

# ---- the portability layer -----------------------------------------------
os_srcs = files(
  '../engine/emusbk_os_posix.c',
  'os/emusbk_os_linux.c',
  '../engine/emusbk_settings_file.c',
)
os_lib = static_library('emusbk_os', os_srcs,
  include_directories: inc,
  c_args: os_c_args,
  dependencies: [threads, rt, libsystemd])

# The tests are built where their sources are: the public source tree
# carries none of them, and builds the products alone.
fs = import('fs')

# ---- the day-one test: the OS layer and the settings store round-tripped -
if fs.exists('../macos/tools/os_test.c')
  os_test = executable('os_test', files('../macos/tools/os_test.c'),
    include_directories: inc,
    c_args: common_c_args,
    link_with: os_lib,
    dependencies: [threads, rt])
  test('os_test', os_test)
endif

# ---- the identity rule (engine/emusbk_identity.h) -------------------------
# Header-only and OS-neutral, so it needs nothing linked. Its point is rule
# 3, which needs two boxes of one model with no serial - a configuration
# this project's hardware cannot produce, so the table is the only place it
# is ever exercised.
if fs.exists('../engine/emusbk_identity_test.c')
  ident_test = executable('ident_test', files('../engine/emusbk_identity_test.c'),
    include_directories: inc,
    c_args: common_c_args)
  test('ident_test', ident_test)
endif

# ---- the engine on the usbfs transport ------------------------------------
libm = cc.find_library('m', required: false)
engine_srcs = files(
  '../engine/emusbk_engine.c',
  # The vendor controls on the wire, shared with Windows. Only the firmware
  # READ is called from here so far - the daemon still writes its controls
  # through its own EngineSetExtensionUnit calls - but the file compiles
  # whole, so switching those over is now a call change and not a build one.
  '../engine/emusbk_boxctl.c',
  'transport/emusbk_transport_usbfs.c',
)
engine_lib = static_library('emusbk_engine', engine_srcs,
  include_directories: inc,
  c_args: common_c_args,
  link_with: os_lib,
  dependencies: [threads, rt, libm])

# ---- the streaming test: the smoke test, shared C -------------------------
if fs.exists('../windows/tools/smoke/emusbk_stream.c')
  stream_test = executable('stream_test', files('../windows/tools/smoke/emusbk_stream.c'),
    include_directories: inc,
    c_args: common_c_args,
    link_with: [engine_lib, os_lib],
    dependencies: [threads, rt, libm, libsystemd])
endif

# ---- the hub (shared C++): the mixer bus, members, destinations, capture,
#      the recorder; the aggregate config stub (no aggregates off Windows)
hub_srcs = files(
  '../hub/emusbk_hub.cpp', '../hub/emusbk_hub_agg.cpp', '../hub/emusbk_hub_bus.cpp',
  '../hub/emusbk_hub_capture.cpp', '../hub/emusbk_hub_config.cpp', '../hub/emusbk_hub_dest.cpp',
  '../hub/emusbk_hub_members.cpp', '../hub/emusbk_hub_rec.cpp', '../hub/emusbk_hub_supervisor.cpp',
  '../hub/emusbk_hub_shared.cpp',
  '../hub/emusbk_resampler.cpp', '../hub/emusbk_resampler_var.cpp', '../hub/emusbk_wavwriter.cpp',
  '../macos/os/emusbk_aggregate_cfg_posix.c',
)
hub_lib = static_library('emusbk_hub', hub_srcs,
  include_directories: inc,
  c_args: common_c_args,
  cpp_args: ['-D_GNU_SOURCE', '-DEMU_DEBUG', '-Wno-format-truncation', '-Wno-error=format', '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-unknown-pragmas'],
  link_with: [engine_lib, os_lib],
  dependencies: [threads, rt, libm])

# ---- the model (shared C): devices, per-device settings keys, presets ---
model_lib = static_library('emusbk_model', files('../model/emusbk_model.c', '../model/emusbk_presets.c'),
  include_directories: inc,
  c_args: common_c_args + ['-Wno-format-truncation'],
  link_with: [engine_lib, os_lib],
  dependencies: [threads, rt, libm])

# ---- the hub daemon: every box a PipeWire device -------------------------
pipewire = dependency('libpipewire-0.3')
libudev  = dependency('libudev')
hubd = executable('emusbk-hubd',
  files('hubd/emusbk_hubd.c', 'hubd/vaudio.c', 'hubd/vaudio_in.cpp', '../hub/emusbk_hub_host_posix.cpp',
        'hubd/dbus.c', 'hubd/rates.c'),
  include_directories: inc,
  c_args: common_c_args,
  cpp_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter', '-Wno-missing-field-initializers'],
  link_with: [hub_lib, model_lib, engine_lib, os_lib],
  dependencies: [pipewire, libudev, threads, rt, libm, libsystemd],
  install: true)

# ---- install: the daemon, its user service, the udev rule ---------------
systemd = dependency('systemd', required: false)
user_unit_dir = systemd.found() ? systemd.get_variable(pkgconfig: 'systemd_user_unit_dir') : get_option('prefix') / 'lib/systemd/user'
install_data('packaging/emusbk-hubd.service', install_dir: user_unit_dir)
install_data('packaging/70-emusbk.rules', install_dir: get_option('prefix') / 'lib/udev/rules.d')
# The graph must be allowed to run at the boxes' rates - see hubd/rates.h.
install_data('packaging/70-emusbk-rates.conf',
             install_dir: get_option('prefix') / 'share/pipewire/pipewire.conf.d')

# ---- the control app: Qt 6 Widgets over the model (item 6) ---------------
# It links the MODEL, the engine (enumeration only - a sysfs walk, no
# device is opened) and the OS layer. Not the hub: that runs in the
# daemon, and the model's EmuHubApi is filled with D-Bus calls instead.
qt6  = import('qt6')
qtdep = dependency('qt6', modules: ['Core', 'Gui', 'Widgets', 'DBus'], required: false)
if qtdep.found()
  app_moc = qt6.preprocess(
    moc_headers: files('app/mainwindow.h', 'app/hubproxy.h', 'app/matrixwidget.h',
                       'app/routerpage.h', 'app/devicespage.h', 'app/statuspage.h'),
    dependencies: qtdep)
  executable('emusbk-panel',
    files('app/main.cpp', 'app/mainwindow.cpp', 'app/hubproxy.cpp',
          'app/matrixwidget.cpp', 'app/routerpage.cpp', 'app/devicespage.cpp',
          'app/statuspage.cpp') + app_moc,
    include_directories: inc,
    cpp_args: ['-D_GNU_SOURCE', '-Wno-unused-parameter'],
    link_with: [model_lib, engine_lib, os_lib],
    dependencies: [qtdep, threads, rt, libm, libsystemd],
    install: true)
else
  warning('Qt 6 (Widgets, DBus) not found - emusbk-panel is not built')
endif

# ---- next (docs/linux-plan.md order of work) ------------------------------
# the app's Mixer page and tray                                        (item 6)
# packaging on a second distribution                                     (item 7)
