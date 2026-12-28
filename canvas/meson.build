# The canvas engine, built for C++ consumers.
#
# Mirrors `canvasEngineSources` in Package.swift — same files, same include paths,
# same defines. If you add a source there, add it here. The two lists are
# deliberately not generated from one another: a generator would need a build
# step SwiftPM has no way to run, and the list changes rarely enough that
# keeping it in two places costs less than the machinery to keep it in one.

canvas_engine_sources = files(
  'src/application.cpp',
  'src/bridge/canvas_engine.cpp',
  'src/ipc/draw_arena.cpp',
  'src/ipc/pixel_arena.cpp',
  'src/menu/app_menu.cpp',
  'src/menu/glib_wait.cpp',
  'src/menu/menu_import.cpp',
  'src/menu/notification.cpp',
  'src/menu/status_notifier.cpp',
  'src/render/blur_pass.cpp',
  'src/render/dmabuf_image.cpp',
  'src/render/exif.cpp',
  'src/render/imported_dmabuf.cpp',
  'src/render/font.cpp',
  'src/render/font_key.cpp',
  'src/render/frame_damage.cpp',
  'src/render/gpu_trace.cpp',
  'src/render/gpu_ledger.cpp',
  'src/render/gpu_report.cpp',
  'src/render/image_atlas.cpp',
  'src/render/image_load.cpp',
  'src/render/png_encode.cpp',
  'src/render/quad_renderer.cpp',
  'src/render/raw_preview.cpp',
  'src/render/shaders.cpp',
  'src/render/svg_image.cpp',
  'src/render/text_renderer.cpp',
  'src/render/texture_manager.cpp',
  'src/render/vma_impl.cpp',
  'src/render/render_device.cpp',
  'src/render/render_window.cpp',
  'src/util/cout_ext.cpp',
  'src/util/stack_trace.cpp',
  'src/util/util.cpp',
  'src/window/app_window.cpp',
  'src/window/canvas_window.cpp',
  'src/window/window_platform.cpp',
)

# The process's one Tracy client and the C shim over it. Always compiled:
# without -Dtracy it is a handful of empty functions, and Tracy.hpp's macros
# in the engine expand to nothing. See trace/lava_trace.cpp.
canvas_engine_sources += files('trace/lava_trace.cpp')

# Header-only / submodule trees under third-party/ are passed with -isystem
# rather than include_directories(): root meson.build sets
# `subproject_dir: 'third-party'` for wlroots.wrap, so Meson treats direct
# include_directories() into third-party/ as a subproject sandbox violation.
third_party_root = meson.project_source_root() / 'third-party'
canvas_third_party_args = [
  '-isystem', third_party_root / 'stb',
  '-isystem', third_party_root / 'vma/include',
  '-isystem', third_party_root / 'tracy/public',
]

canvas_includes = include_directories(
  'src',
  'src/bridge',
  'trace/include',
)

canvas_deps = [
  dependency('vulkan'),
  # <drm_fourcc.h> only: the FourCC/modifier vocabulary an exported image is
  # described in. Nothing here talks to a DRM device.
  dependency('libdrm'),
  dependency('freetype2'),
  dependency('harfbuzz'),
  # Linked but not initialised when the engine runs headless. `glfwInit` is
  # called only under `presentCapable`, so a compositor pays the link and
  # nothing else — see `RenderDevice::init`.
  dependency('glfw3'),
  dependency('x11'),
  dependency('gio-2.0'),
  dependency('dbusmenu-glib-0.4'),
  # Icon themes ship SVG; a dock rendering one at the size it draws beats
  # unpacking a PNG chosen for a different size.
  dependency('librsvg-2.0'),
  dependency('cairo'),
  # The stack trace printed by the VR() macro when a Vulkan call fails.
  meson.get_compiler('cpp').find_library('boost_stacktrace_basic'),
  meson.get_compiler('cpp').find_library('m'),
  # Tracy's listener thread and its symbol lookup; harmless without it.
  dependency('threads'),
  meson.get_compiler('cpp').find_library('dl'),
]

canvas_defines = canvas_third_party_args + [
  '-DCANVAS_HAVE_X11',
  '-DCANVAS_HAVE_DBUSMENU',
  '-DCANVAS_HAVE_RSVG',
]
if get_option('tracy') != 'off'
  if not import('fs').exists(meson.project_source_root() / 'third-party/tracy/public/TracyClient.cpp')
    error('-Dtracy needs the Tracy submodule: git submodule update --init third-party/tracy')
  endif
  # Localhost only: the client otherwise listens on every interface, serving
  # the process's strings and timings to anyone who connects.
  tracy_defines = ['-DTRACY_ENABLE', '-DTRACY_ONLY_LOCALHOST']
  if get_option('tracy') == 'on'
    tracy_defines += ['-DTRACY_ON_DEMAND']
  endif
  # rdtsc only where the kernel trusts the TSC itself; otherwise zones jump by
  # the warp between cores. See `tracyTimer` in Package.swift for why
  # DISALLOW_HW_TIMER and not TIMER_FALLBACK.
  clocksource = run_command('cat',
    '/sys/devices/system/clocksource/clocksource0/current_clocksource',
    check: false).stdout().strip()
  if clocksource != '' and clocksource != 'tsc'
    tracy_defines += ['-DTRACY_DISALLOW_HW_TIMER']
  endif
  canvas_defines += tracy_defines
endif

libcanvas = static_library(
  'canvas',
  canvas_engine_sources,
  include_directories: canvas_includes,
  dependencies: canvas_deps,
  cpp_args: canvas_defines,
)

canvas_dep = declare_dependency(
  link_with: libcanvas,
  include_directories: canvas_includes,
  dependencies: canvas_deps,
  compile_args: canvas_defines,
)

# Tests. `meson test -C build`.
#
# Compiled from the sources under test rather than linked against libcanvas, so
# a test costs nothing but the code it actually exercises — the draw arena is
# shared memory and needs no Vulkan, no window and no display, and a test that
# dragged the GPU stack in would stop being runnable in the places this one is.
draw_arena_test = executable(
  'draw_arena_test',
  ['tests/draw_arena_test.cpp', 'src/ipc/draw_arena.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('draw arena', draw_arena_test)

pixel_arena_test = executable(
  'pixel_arena_test',
  ['tests/pixel_arena_test.cpp', 'src/ipc/pixel_arena.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('pixel arena', pixel_arena_test)

font_digest_test = executable(
  'font_digest_test',
  ['tests/font_digest_test.cpp', 'src/render/font_key.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('font digest', font_digest_test)

exif_test = executable(
  'exif_test',
  ['tests/exif_test.cpp', 'src/render/exif.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('exif', exif_test)

raw_preview_test = executable(
  'raw_preview_test',
  ['tests/raw_preview_test.cpp', 'src/render/raw_preview.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('raw preview', raw_preview_test)

frame_damage_test = executable(
  'frame_damage_test',
  ['tests/frame_damage_test.cpp', 'src/render/frame_damage.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  build_by_default: false,
)
test('frame damage', frame_damage_test)

# Rasterizes real font files, so it takes FreeType and HarfBuzz — still no GPU.
# The faces are named here because what is being tested is what is in their
# tables: Figtree is an unhinted Google Fonts build, OpenSans has bytecode.
font_hinting_test = executable(
  'font_hinting_test',
  ['tests/font_hinting_test.cpp', 'src/render/font.cpp', 'src/render/font_key.cpp'],
  include_directories: canvas_includes,
  cpp_args: canvas_third_party_args,
  dependencies: [dependency('freetype2'), dependency('harfbuzz')],
  build_by_default: false,
)
bundled_fonts = meson.project_source_root() / 'Sources/LavaUIResources/Resources/fonts'
test('font hinting', font_hinting_test, args: [
  bundled_fonts / 'Figtree-SemiBold.ttf',
  bundled_fonts / 'Figtree-Regular.ttf',
  bundled_fonts / 'OpenSans-Regular.ttf',
  bundled_fonts / 'NotoSansSymbols2-Regular.ttf',
])
