project(
  'seaside',
  'c',
  'cpp',
  version: '2.4.0',
  license: 'MIT',
  license_files: 'LICENSE',
  meson_version: '>=1.3.0',
  default_options: ['c_std=c17', 'cpp_std=c++23', 'warning_level=3', 'werror=true', 'wrap_mode=nodownload'],
)

if host_machine.system() != 'linux'
  error('Seaside requires a Linux build environment.')
endif

fs = import('fs')
archive_revision = fs.read('packaging/source-revision').strip()
if archive_revision.startswith('$Format:')
  archive_revision = 'unknown'
endif
git = find_program('git', required: false)
in_checkout = git.found() and fs.exists('.git')
package_version = get_option('package_version')
build_info_data = configuration_data()
build_info_data.set_quoted('SEASIDE_BUILD_VERSION', package_version == '' ? meson.project_version() : package_version)
revision_placeholder = 'SEASIDE_REVISION_PLACEHOLDER'
build_info_data.set_quoted('SEASIDE_BUILD_REVISION', in_checkout ? revision_placeholder : archive_revision)
build_info = configure_file(input: 'src/build_info.hpp.in',
  output: in_checkout ? 'build_info.hpp.in' : 'build_info.hpp',
  configuration: build_info_data,
)
if in_checkout
  build_info = vcs_tag(input: build_info, output: 'build_info.hpp',
    command: [git, 'rev-parse', '--verify', 'HEAD'], fallback: archive_revision,
    replace_string: revision_placeholder,
  )
endif

add_project_arguments('-DWLR_USE_UNSTABLE', language: ['c', 'cpp'])

# The private scene implementation separates transform and DMA-BUF feedback,
# and rounds window corners. Both the installed compositor and its headless
# fixtures use this dependency.
wlroots_tree = 'subprojects/wlroots-0.20.2'
foreach wlroots_patch : ['scanout-transform.patch', 'rounded-corners.patch']
  applied_patch = wlroots_tree / wlroots_patch
  current_patch = fs.read('subprojects/packagefiles/wlroots' / wlroots_patch)
  if fs.exists(wlroots_tree) and (not fs.is_file(applied_patch) or fs.read(applied_patch) != current_patch)
    error('Stale private wlroots extraction: move subprojects/wlroots-0.20.2 aside, then rerun Meson. See docs/CONTRIBUTING.md for the non-destructive refresh.')
  endif
endforeach
private_wlroots = subproject('wlroots', default_options: [
  'examples=false', 'backends=drm,libinput,x11', 'renderers=gles2,vulkan',
  'xwayland=enabled', 'session=enabled', 'color-management=enabled', 'libliftoff=enabled',
])
wlroots = private_wlroots.get_variable('wlroots').as_system('system')
wayland_server = dependency('wayland-server')
wayland_client = dependency('wayland-client')
wayland_protocols = dependency('wayland-protocols', version: '>=1.45')
wayland_protocol_dir = wayland_protocols.get_variable(pkgconfig: 'pkgdatadir').replace('//', '/')
wlr_protocols = dependency('wlr-protocols', method: 'pkg-config', required: false)
if wlr_protocols.found()
  wlr_protocol_dir = wlr_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'unstable'
  layer_xml = wlr_protocol_dir / 'wlr-layer-shell-unstable-v1.xml'
  legacy_capture_xml = wlr_protocol_dir / 'wlr-screencopy-unstable-v1.xml'
else
  bundled_protocols = private_wlroots.get_variable('seaside_wlr_protocol_sources')
  layer_xml = bundled_protocols['wlr-layer-shell-unstable-v1']
  legacy_capture_xml = bundled_protocols['wlr-screencopy-unstable-v1']
endif
pixman = dependency('pixman-1')
libdrm = dependency('libdrm')
libinput = dependency('libinput')
threads = dependency('threads')
python = import('python').find_installation('python3')
gtest = dependency('gtest_main', version: '>=1.14.0', method: 'pkg-config')
tomlplusplus = dependency('tomlplusplus', version: '>=3.4.0', method: 'pkg-config')
nlohmann_json = dependency('nlohmann_json', version: '>=3.11.0', method: 'pkg-config')
xkbcommon = dependency('xkbcommon', method: 'pkg-config')
xau = dependency('xau', method: 'pkg-config')
systemd = dependency('libsystemd', method: 'pkg-config')
pipewire = dependency('libpipewire-0.3', method: 'pkg-config', include_type: 'system')
libpng = dependency('libpng')
turbojpeg = dependency('libturbojpeg', version: '>=2.1.0')
jpeg_cpp_args = turbojpeg.version().version_compare('>=3.0.0') ? ['-DSEASIDE_TURBOJPEG3'] : []
libwebp = dependency('libwebp')
pangocairo = dependency('pangocairo', include_type: 'system')
glib = dependency('glib-2.0', include_type: 'system')
gio_unix = dependency('gio-unix-2.0', include_type: 'system')
find_program('dbus-daemon')
find_program('pipewire')
wayland_scanner = find_program('wayland-scanner')
layer_server = custom_target(
  'layer-shell-server-header', input: layer_xml, output: 'wlr-layer-shell-unstable-v1-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)
layer_client = custom_target(
  'layer-shell-client-header', input: layer_xml, output: 'wlr-layer-shell-unstable-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
layer_client_code = custom_target(
  'layer-shell-client-code', input: layer_xml, output: 'wlr-layer-shell-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
idle_inhibit_xml = wayland_protocol_dir / 'unstable/idle-inhibit/idle-inhibit-unstable-v1.xml'
idle_inhibit_client = custom_target(
  'idle-inhibit-client-header', input: idle_inhibit_xml, output: 'idle-inhibit-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
idle_inhibit_code = custom_target(
  'idle-inhibit-client-code', input: idle_inhibit_xml, output: 'idle-inhibit-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
display_protocols = {}
foreach protocol : ['stable/presentation-time/presentation-time', 'staging/fractional-scale/fractional-scale-v1',
                    'staging/tearing-control/tearing-control-v1', 'stable/viewporter/viewporter',
                    'staging/content-type/content-type-v1',
                    'staging/linux-drm-syncobj/linux-drm-syncobj-v1',
                    'unstable/xdg-decoration/xdg-decoration-unstable-v1',
                    'staging/alpha-modifier/alpha-modifier-v1',
                    'staging/security-context/security-context-v1',
                    'staging/ext-workspace/ext-workspace-v1',
                    'staging/ext-idle-notify/ext-idle-notify-v1',
                    'staging/ext-session-lock/ext-session-lock-v1',
                    'staging/ext-background-effect/ext-background-effect-v1',
                    'staging/xdg-toplevel-icon/xdg-toplevel-icon-v1']
  name = protocol.split('/')[-1]
  xml = wayland_protocol_dir / (protocol + '.xml')
  header = custom_target(
    name + '-client-header', input: xml, output: name + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  code = custom_target(
    name + '-private-code', input: xml, output: name + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
  display_protocols += {name: [header, code]}
endforeach
background_effect_server = custom_target(
  'background-effect-server-header',
  input: wayland_protocol_dir / 'staging/ext-background-effect/ext-background-effect-v1.xml',
  output: 'ext-background-effect-v1-server-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)
xdg_shell_xml = wayland_protocol_dir / 'stable/xdg-shell/xdg-shell.xml'
xdg_shell_client_header = custom_target(
  'xdg-shell-client-header', input: xdg_shell_xml, output: 'xdg-shell-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
xdg_shell_private_code = custom_target(
  'xdg-shell-private-code', input: xdg_shell_xml, output: 'xdg-shell-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
activation_xml = wayland_protocol_dir / 'staging/xdg-activation/xdg-activation-v1.xml'
activation_client_header = custom_target(
  'xdg-activation-client-header', input: activation_xml, output: 'xdg-activation-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
activation_private_code = custom_target(
  'xdg-activation-private-code', input: activation_xml, output: 'xdg-activation-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
seat_protocol_code = {}
foreach name : ['pointer-constraints', 'relative-pointer', 'primary-selection']
  xml = wayland_protocol_dir / 'unstable' / name / (name + '-unstable-v1.xml')
  header = custom_target(
    name + '-client-header', input: xml, output: name + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  code = custom_target(
    name + '-private-code', input: xml, output: name + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
  seat_protocol_code += {name: [header, code]}
endforeach
seat_protocols = seat_protocol_code['pointer-constraints'] + seat_protocol_code['relative-pointer'] + seat_protocol_code['primary-selection']

foreach protocol : ['staging/cursor-shape/cursor-shape-v1', 'stable/tablet/tablet-v2']
  name = protocol.split('/')[-1]
  xml = wayland_protocol_dir / (protocol + '.xml')
  seat_protocols += custom_target(
    name + '-client-header', input: xml, output: name + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  seat_protocols += custom_target(
    name + '-private-code', input: xml, output: name + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
endforeach

capture_source_xml = wayland_protocol_dir / 'staging/ext-image-capture-source/ext-image-capture-source-v1.xml'
capture_source_server = custom_target(
  'capture-source-server-header', input: capture_source_xml,
  output: 'ext-image-capture-source-v1-server-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)
capture_source_code = custom_target(
  'capture-source-private-code', input: capture_source_xml,
  output: 'ext-image-capture-source-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
foreign_toplevel_xml = wayland_protocol_dir / 'staging/ext-foreign-toplevel-list/ext-foreign-toplevel-list-v1.xml'
foreign_toplevel_code = custom_target(
  'foreign-toplevel-private-code', input: foreign_toplevel_xml,
  output: 'ext-foreign-toplevel-list-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
foreign_toplevel_client = custom_target(
  'foreign-toplevel-client-header', input: foreign_toplevel_xml,
  output: 'ext-foreign-toplevel-list-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
legacy_capture_server = custom_target(
  'legacy-capture-server-header', input: legacy_capture_xml,
  output: 'wlr-screencopy-unstable-v1-server-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'],
)
legacy_capture_client = custom_target(
  'legacy-capture-client-header', input: legacy_capture_xml,
  output: 'wlr-screencopy-unstable-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
legacy_capture_code = custom_target(
  'legacy-capture-private-code', input: legacy_capture_xml,
  output: 'wlr-screencopy-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
capture_foundation = static_library(
  'seaside-capture-foundation',
  ['src/output_capture.cpp', 'src/legacy_capture.cpp', capture_source_server, capture_source_code,
   foreign_toplevel_code, legacy_capture_server, legacy_capture_code],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, libdrm], install: false,
)

capture_copy_xml = wayland_protocol_dir / 'staging/ext-image-copy-capture/ext-image-copy-capture-v1.xml'
capture_source_client = custom_target(
  'capture-source-client-header', input: capture_source_xml,
  output: 'ext-image-capture-source-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
capture_copy_client = custom_target(
  'capture-copy-client-header', input: capture_copy_xml,
  output: 'ext-image-copy-capture-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
capture_copy_code = custom_target(
  'capture-copy-private-code', input: capture_copy_xml,
  output: 'ext-image-copy-capture-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
xdg_output_xml = wayland_protocol_dir / 'unstable/xdg-output/xdg-output-unstable-v1.xml'
xdg_output_client = custom_target(
  'xdg-output-client-header', input: xdg_output_xml,
  output: 'xdg-output-unstable-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
xdg_output_code = custom_target(
  'xdg-output-private-code', input: xdg_output_xml,
  output: 'xdg-output-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
cpp = meson.get_compiler('cpp')
if get_option('cpp_std') != 'c++23'
  error('Reconfigure the legacy build with -Dcpp_std=c++23; the core now requires C++23.')
endif
if not cpp.compiles('''
  #include <expected>
  #include <thread>
  int main() { std::expected<int, int> value{1}; std::jthread worker; return *value - 1; }
''', args: ['-std=c++23'], name: 'C++23 expected and jthread')
  error('Seaside requires C++23 std::expected and std::jthread support.')
endif

work_foundation = static_library(
  'seaside-work-foundation', 'src/work_queue.cpp',
  include_directories: include_directories('src'),
  dependencies: [wayland_server, threads], install: false,
)

blur_gpu_sources = []
gles_dependencies = []
if wlroots.get_variable('have_gles2_renderer') == 'true'
  blur_gpu_sources = ['src/scene_blur_gles.cpp']
  gles_dependencies = [dependency('egl'), dependency('glesv2')]
endif

core = static_library(
  'seaside-core',
  ['src/server.cpp', 'src/wlroots_bridge.cpp',
   'src/animation.cpp', 'src/scene.cpp', 'src/scene_bridge.cpp', 'src/scene_blur.cpp', 'src/layer_scene.cpp', 'src/lock_scene.cpp', 'src/popup_grab.cpp', layer_server,
   'src/background_effect.cpp', background_effect_server, display_protocols['ext-background-effect-v1'][1],
   'src/window_capture.cpp', 'src/window_corners.cpp', 'src/render_assets.cpp', 'src/workspace_launch.cpp', 'src/workspace_runtime.cpp'] + blur_gpu_sources,
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, threads, libdrm, libpng, turbojpeg, libwebp, pangocairo, glib] + gles_dependencies,
  cpp_args: jpeg_cpp_args,
  link_with: work_foundation,
  install: false,
)

blur_test = executable(
  'seaside-scene-blur-test', ['tests/integration/scene_blur.cpp', 'src/scene_blur.cpp'],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_client, wayland_server, pixman, libdrm, glib, cpp.find_library('m')],
  # Keep the call to the modeled attachment separate from its definition so
  # the fixture's linker wrap still observes it with Arch's global LTO flags.
  cpp_args: ['-fno-lto'],
  link_args: ['-Wl,--wrap=wlr_allocator_create_buffer', '-Wl,--wrap=wlr_texture_read_pixels',
              '-Wl,--wrap=wlr_linux_drm_syncobj_v1_get_surface_state',
              '-Wl,--wrap=seaside_wlr_attachment_sync'],
  link_with: core, install: false,
)
test('part11-backdrop-blur', blur_test, suite: ['integration', 'part11'], timeout: 10)

if blur_gpu_sources.length() > 0
  blur_gles_test = executable(
    'seaside-scene-blur-gles-test', 'tests/integration/scene_blur_gles.cpp',
    include_directories: include_directories('src'),
    dependencies: [wlroots, wayland_server, libdrm] + gles_dependencies,
    link_with: core, install: false,
  )
  test('part11-gles-blur-parity', blur_gles_test, suite: ['integration', 'part11'], timeout: 15)
endif

capture_test = executable(
  'seaside-output-capture-test',
  ['tests/integration/output_capture.cpp', 'tests/integration/capture_fence_fixture.cpp',
   'src/window_screenshot.cpp', capture_source_client, capture_copy_client, capture_copy_code,
   xdg_output_client, xdg_output_code, xdg_shell_client_header, xdg_shell_private_code,
   foreign_toplevel_client, legacy_capture_client, display_protocols['tearing-control-v1'], display_protocols['viewporter']],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, libpng, threads],
  link_args: ['-Wl,--wrap=wlr_linux_drm_syncobj_v1_get_surface_state',
              '-Wl,--wrap=seaside_wlr_attachment_sync',
              '-Wl,--wrap=wlr_linux_drm_syncobj_v1_state_add_release_point',
              '-Wl,--wrap=wlr_drm_syncobj_timeline_create', '-Wl,--wrap=wlr_drm_syncobj_timeline_unref',
              '-Wl,--wrap=wlr_drm_syncobj_timeline_waiter_init', '-Wl,--wrap=wlr_drm_syncobj_timeline_waiter_finish',
              '-Wl,--wrap=wlr_drm_syncobj_timeline_check', '-Wl,--wrap=wlr_renderer_begin_buffer_pass',
              '-Wl,--wrap=wlr_render_pass_add_texture', '-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--wrap=wlr_output_is_drm', '-Wl,--wrap=drmGetCap'],
  link_with: [capture_foundation, core], install: false,
)
test('part11-blur-sync-recovery', capture_test, args: ['blur-recovery'], suite: ['integration', 'part11'], timeout: 10)
window_capture_pacing = executable(
  'seaside-window-capture-pacing',
  ['tests/integration/window_capture_pacing.cpp', xdg_shell_client_header, xdg_shell_private_code],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: ['-Wl,--wrap=wl_event_loop_add_timer', '-Wl,--wrap=wl_event_source_timer_update'],
  link_with: core, install: false,
)
test('part3-window-capture-pacing', window_capture_pacing, suite: ['integration', 'part3'],
  timeout: 20, env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,7'},
)
test('part3-output-capture', capture_test, suite: ['integration', 'part3'], timeout: 25,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,7,12.2b'},
)
test('part7-selected-capture', capture_test, args: ['part7'], suite: ['integration', 'part7'],
  timeout: 25, env: {'SEASIDE_TEST_PART': '7', 'SEASIDE_REQUIREMENTS': '7.2,11,12.2b'},
)
grim = find_program('grim', required: false)
if grim.found()
  test('part13-window-png', capture_test, args: ['part13'], suite: ['integration', 'part13'],
    timeout: 25, env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.2'},
  )
endif

cairo = dependency('cairo', include_type: 'system')
cursor_art = static_library(
  'seaside-cursor-art', 'src/cursor_art.cpp',
  dependencies: cairo, install: false,
)
# Writes the same artwork as an XCursor theme for applications.
cursor_theme_tool = executable(
  'seaside-cursor-theme', 'tools/cursor-theme.cpp',
  include_directories: include_directories('src'),
  dependencies: cairo, link_with: cursor_art, install: false,
)
meson.add_install_script(cursor_theme_tool,
  get_option('prefix') / get_option('datadir') / 'icons' / 'Seaside')

tty_dependencies = [wlroots, wayland_server, pixman, libdrm, libinput, xkbcommon, glib, systemd,
                    cpp.find_library('m')]
tty_foundation = static_library(
  'seaside-tty-foundation', ['src/tty_drm.cpp', 'src/tty_input.cpp', 'src/text_input.cpp', 'src/cursor_layout.cpp', 'src/cursor_theme.cpp'],
  include_directories: include_directories('src'),
  dependencies: tty_dependencies, link_with: cursor_art, install: false,
)

# GCC's data-flow warnings differ between debug, -O2 and -O3. Exercise the DRM
# cursor path at both shipped optimization levels during ordinary test builds.
foreach level : ['2', '3']
  if get_option('optimization') != level
    static_library(
      'seaside-tty-compile-o' + level, 'src/tty_drm.cpp',
      dependencies: tty_dependencies, override_options: ['optimization=' + level],
      install: false,
    )
  endif
endforeach

cursor_layout_tests = executable(
  'seaside-cursor-layout-tests', 'tests/unit/cursor_layout_test.cpp',
  include_directories: include_directories('src'),
  dependencies: gtest, link_with: tty_foundation, install: false,
)
test('part6-cursor-layout', cursor_layout_tests, suite: ['unit', 'part6'], timeout: 10,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '5.2,6.2,12.2b'},
)

window_corners_tests = executable(
  'seaside-window-corners-tests', ['tests/unit/window_corners_test.cpp', 'src/window_corners.cpp'],
  include_directories: include_directories('src'),
  dependencies: [gtest, wlroots, wayland_server, pixman, libdrm], install: false,
)
test('part4-window-corners', window_corners_tests, suite: ['unit', 'part4'], timeout: 10,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '4,12.2b'},
)

cursor_theme_tests = executable(
  'seaside-cursor-theme-tests', 'tests/unit/cursor_theme_test.cpp',
  include_directories: include_directories('src'),
  dependencies: [gtest, wlroots, wayland_server], link_with: tty_foundation, install: false,
)
test('part6-cursor-theme', cursor_theme_tests, suite: ['unit', 'part6'], timeout: 20,
  env: {'SEASIDE_CURSOR_THEME_TOOL': cursor_theme_tool.full_path(), 'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '5.2,12.2b'},
  depends: cursor_theme_tool,
)

drm_mode_tests = executable(
  'seaside-part8-drm-modes', 'tests/unit/part8_drm_modes.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, libdrm, libinput, pixman],
  link_with: tty_foundation, install: false,
)
test('part8-drm-modes', drm_mode_tests, suite: ['unit', 'part8'], timeout: 10,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '5.2,8.2'},
)

tty_fixture = executable(
  'seaside-tty-fixture', ['tests/integration/tty_fixture.cpp', 'tests/integration/tty_terminal.cpp'],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, libdrm, threads, xkbcommon],
  link_with: [core, tty_foundation], install: false,
)
test('part3-tty-guard', python, args: [files('tests/integration/test_tty_guard.py'), tty_fixture],
  suite: ['integration', 'part3'], timeout: 15,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3,12.2b'},
)

tty_input_test = executable(
  'seaside-tty-input-test', ['tests/unit/tty_input_test.cpp', seat_protocols],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, xkbcommon],
  link_with: tty_foundation, install: false,
)
test('part3-tty-input', tty_input_test, args: ['keyboard'], suite: ['unit', 'part3'], timeout: 10,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3,12.2b'},
)
test('part4-pointer-seat', tty_input_test, args: ['pointer'], suite: ['integration', 'part4'], timeout: 10,
  env: {'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '4.4,6.2,12.2b'},
)
test('preview2-cursor-input', tty_input_test, args: ['cursor'], suite: ['integration', 'preview2'], timeout: 10,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.2,12.2b'},
)
test('part7-data-device', tty_input_test, args: ['data-device'], suite: ['integration', 'part7'], timeout: 15,
  env: {'SEASIDE_TEST_PART': '7', 'SEASIDE_REQUIREMENTS': '7.3,11,12.2b'},
)

tty_terminal_test = executable(
  'seaside-tty-terminal-tests', ['tests/unit/tty_terminal_test.cpp', 'tests/integration/tty_terminal.cpp'],
  include_directories: include_directories('tests/unit', 'tests/integration'),
  dependencies: [gtest, threads], install: false,
)
test('part3-tty-terminal-child', tty_terminal_test, suite: ['unit', 'part3'], timeout: 15,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '2.1,3,12.2b'},
)

config_foundation = static_library(
  'seaside-config-foundation',
  ['src/config.cpp', 'src/bindings.cpp', 'src/config_edit.cpp', 'src/config_store.cpp',
   'src/config_transaction.cpp', 'src/live_config.cpp', 'src/state.cpp'],
  include_directories: include_directories('src'),
  dependencies: [tomlplusplus, xkbcommon, wayland_server, threads],
  cpp_args: ['-DTOML_ENABLE_UNRELEASED_FEATURES=0'],
  link_with: work_foundation,
  install: false,
)

desktop_foundation = static_library(
  'seaside-desktop-foundation',
  ['src/desktop.cpp', 'src/layout.cpp', 'src/session_lock.cpp', 'src/update_limiter.cpp', 'src/window_list.cpp',
   'src/window_manager.cpp', 'src/workspace_list.cpp'],
  include_directories: include_directories('src'), dependencies: [wlroots, wayland_server],
  install: false,
)

update_limiter_tests = executable(
  'seaside-update-limiter-tests', 'tests/unit/update_limiter_test.cpp',
  include_directories: include_directories('src'),
  dependencies: [gtest, wayland_server], link_with: desktop_foundation, install: false,
)
test('part13-update-limiter', update_limiter_tests, suite: ['unit', 'part13'], timeout: 15,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '11'},
)

animation_tests = executable(
  'seaside-animation-tests', ['tests/unit/animation_test.cpp', 'src/animation.cpp'],
  include_directories: include_directories('src'),
  dependencies: gtest, install: false,
)
test('part5-animation', animation_tests, suite: ['unit', 'part5'], timeout: 15,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.5'},
)

window_manager_tests = executable(
  'seaside-window-manager-tests', 'tests/unit/window_manager_test.cpp',
  include_directories: include_directories('src'),
  dependencies: gtest, link_with: [desktop_foundation, config_foundation], install: false,
)
test('part4-window-policy', window_manager_tests, suite: ['unit', 'part4'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '2.2,4,5,12.2b'},
)

layout_tests = executable(
  'seaside-layout-tests', 'tests/unit/layout_test.cpp',
  include_directories: include_directories('src'),
  dependencies: gtest, link_with: [desktop_foundation, config_foundation], install: false,
)
test('part5-layout-engines', layout_tests, suite: ['unit', 'part5'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.2,4.3,4.5,12.2b'},
)

layout_policy_tests = executable(
  'seaside-layout-policy-tests', 'tests/unit/part5_window_manager_test.cpp',
  include_directories: include_directories('src'),
  dependencies: gtest, link_with: [desktop_foundation, config_foundation], install: false,
)
test('part5-layout-policy', layout_policy_tests, suite: ['unit', 'part5'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.1,4.5,5,8.2,12.2b'},
)

bridge_name = 'seaside-xwayland-satellite'
bridge_dir = get_option('libexecdir') / 'seaside'
bridge_path = get_option('xwayland_bridge')
if bridge_path == ''
  located = run_command(files('tools/prepare-xwayland-bridge'), '--locate', check: false)
  if located.returncode() != 0
    error('Prepare the private Xwayland bridge with tools/prepare-xwayland-bridge, or pass -Dxwayland_bridge=/absolute/path/to/' + bridge_name)
  endif
  bridge_path = located.stdout().strip()
endif
if not fs.is_absolute(bridge_path) or not fs.is_file(bridge_path)
  error('xwayland_bridge must be the absolute path to a prepared bridge executable: ' + bridge_path)
endif
bridge_program = find_program(bridge_path)
bridge_version = run_command(bridge_program, '-version', check: false)
bridge_patches = files('packaging/xwayland-bridge/data-control.patch',
  'packaging/xwayland-bridge/tearing-control.patch', 'packaging/xwayland-bridge/background-input.patch',
  'packaging/xwayland-bridge/active-window.patch',
  'packaging/xwayland-bridge/unparented-popups.patch',
  'packaging/xwayland-bridge/selection-owner.patch')
# Track each input so Meson rechecks even a user-supplied helper when a patch changes.
patch_hashes = []
foreach patch : bridge_patches
  digest = run_command(find_program('sha256sum'), patch, check: true).stdout().split()[0]
  patch_hashes += digest.substring(0, 12)
endforeach
bridge_revision = '+seaside.' + '.'.join(patch_hashes)
if bridge_version.returncode() != 0 or not bridge_version.stdout().strip().endswith(bridge_revision)
  error('The selected Xwayland bridge does not report the required Seaside patches: ' + bridge_path)
endif
bridge_binary = custom_target('private-xwayland-bridge',
  input: bridge_path, output: bridge_name,
  command: [find_program('install'), '-m', '0755', '@INPUT@', '@OUTPUT@'],
  install: true, install_dir: bridge_dir, install_mode: 'rwxr-xr-x',
)
bridge_config = configuration_data()
bridge_config.set_quoted('SEASIDE_XWAYLAND_BRIDGE_NAME', bridge_name)
bridge_config.set_quoted('SEASIDE_XWAYLAND_BRIDGE_DIR', get_option('prefix') / bridge_dir)
bridge_config.set_quoted('SEASIDE_INSTALL_BINDIR', get_option('prefix') / get_option('bindir'))
bridge_paths = configure_file(output: 'bridge_paths.hpp', configuration: bridge_config)

session_foundation = static_library(
  'seaside-session-foundation',
  ['src/deadline.cpp', 'src/file_limit.cpp', 'src/idle_policy.cpp', 'src/media_playback.cpp', 'src/service_retry.cpp', 'src/session_activation.cpp',
   'src/session_bus.cpp', 'src/session_idle.cpp', 'src/session_pipewire.cpp',
   'src/session_portal.cpp', 'src/session_preferences.cpp', 'src/session_services.cpp', 'src/session_systemd.cpp',
   'src/session_commands.cpp', 'src/startup_gate.cpp', 'src/satellite.cpp', bridge_paths],
  include_directories: include_directories('src'),
  dependencies: [systemd, pipewire, wayland_server, threads, xau, nlohmann_json],
  install: false,
)

executable(
  'seaside-session-check', 'tests/integration/session_services.cpp',
  include_directories: include_directories('src'),
  dependencies: [systemd, pipewire, wayland_server, threads],
  link_with: session_foundation, install: false,
)

startup_gate_tests = executable(
  'seaside-startup-gate-tests',
  'tests/unit/startup_gate_test.cpp',
  include_directories: include_directories('src'),
  dependencies: [systemd, pipewire, wayland_server, threads, gtest],
  link_with: session_foundation,
  link_args: ['-Wl,--wrap=wl_event_loop_add_timer', '-Wl,--wrap=wl_event_source_timer_update',
              '-Wl,--wrap=wl_event_loop_add_idle'],
  install: false,
)
test('part3-startup-gate', startup_gate_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3,12.2b'},
)

deadline_tests = executable(
  'seaside-deadline-tests', 'tests/unit/deadline_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, wayland_server],
  link_with: session_foundation, install: false,
)
test('part3-deadline', deadline_tests, suite: ['unit', 'part3'], timeout: 60,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '11'},
)

session_commands_tests = executable(
  'seaside-session-commands-tests', 'tests/unit/session_commands_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, nlohmann_json, wayland_server],
  link_with: session_foundation, install: false,
)
test('part3-session-commands', session_commands_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3,12.2b'},
)

session_bus_tests = executable(
  'seaside-session-bus-tests', 'tests/unit/session_bus_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [systemd, wayland_server, threads, gtest],
  link_with: session_foundation,
  link_args: ['-Wl,--wrap=write', '-Wl,--wrap=wl_event_source_timer_update'],
  install: false,
)
test('part3-session-bus', session_bus_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '2.1,3.1,12.2b'},
)
session_pipewire_tests = executable(
  'seaside-session-pipewire-tests', 'tests/unit/session_pipewire_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [pipewire, wayland_server, threads, gtest],
  link_with: session_foundation,
  link_args: ['-Wl,--wrap=wl_event_source_timer_update', '-Wl,--wrap=wl_event_loop_add_fd'],
  install: false,
)
test('part3-session-pipewire', session_pipewire_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '2.1,3.1,12.2b'},
)

session_portal_tests = executable(
  'seaside-session-portal-tests', 'tests/unit/session_portal_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [systemd, wayland_server, threads, gtest],
  link_with: session_foundation, install: false,
)
test('part3-session-portal', session_portal_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,12.2b'},
)
session_activation_tests = executable(
  'seaside-session-activation-tests', 'tests/unit/session_activation_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [systemd, wayland_server, threads, gtest],
  link_with: session_foundation,
  link_args: ['-Wl,--wrap=access'],
  install: false,
)
test('part3-session-activation', session_activation_tests, suite: ['unit', 'part3', 'part9'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,12.2b'},
)

satellite_tests = executable(
  'seaside-satellite-tests', 'tests/unit/satellite_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [wayland_server, xau, gtest],
  link_with: session_foundation, install: false,
)
test('part7-satellite', satellite_tests, suite: ['unit', 'part7'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '7', 'SEASIDE_REQUIREMENTS': '3,11,12.2b'},
)

x11_client = executable(
  'seaside-part7-x11-client', 'tests/integration/part7_x11_client.cpp',
  dependencies: [dependency('xcb', method: 'pkg-config'), dependency('xcb-xfixes', method: 'pkg-config'),
                 dependency('xcb-xinput', method: 'pkg-config')],
  install: false,
)

ipc_foundation = static_library(
  'seaside-ipc-foundation', ['src/ipc.cpp', 'src/ipc_protocol.cpp'],
  include_directories: include_directories('src'),
  dependencies: [nlohmann_json, wayland_server],
  link_with: config_foundation, install: false,
)
automation_foundation = static_library(
  'seaside-automation-foundation', 'src/automation.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, xkbcommon, nlohmann_json],
  install: false,
)
seasidectl = executable(
  'seasidectl', ['src/seasidectl.cpp', 'src/window_screenshot.cpp', build_info],
  include_directories: include_directories('src'),
  dependencies: nlohmann_json, link_with: ipc_foundation, install: true,
)
ipc_tests = executable(
  'seaside-ipc-tests', ['tests/unit/ipc_test.cpp', 'tests/unit/lock_policy_test.cpp'],
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, nlohmann_json, wayland_server], link_with: ipc_foundation, install: false,
)
test('part6-ipc', ipc_tests, suite: ['unit', 'part6', 'part9'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '10,12.2b'},
)
ipc_docs_tests = executable(
  'seaside-ipc-docs-tests', 'tests/unit/ipc_docs_test.cpp',
  include_directories: include_directories('src'),
  dependencies: [gtest, nlohmann_json, wayland_server],
  cpp_args: '-DSEASIDE_SOURCE_ROOT="' + meson.project_source_root() + '"',
  link_with: ipc_foundation, install: false,
)
test('part6-ipc-docs', ipc_docs_tests, suite: ['unit', 'part6'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '10,12.2b'},
)
bench_loop_hold = executable(
  'seaside-bench-loop-hold',
  ['tests/bench/loop_hold.cpp', xdg_shell_client_header, xdg_shell_private_code],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, nlohmann_json, pixman, libdrm, threads],
  link_args: ['-Wl,--wrap=wlr_scene_output_build_state'],
  link_with: [ipc_foundation, core], install: false,
)
benchmark('loop-hold', bench_loop_hold, timeout: 30)
test('part6-cli', python, args: [files('tests/integration/test_seasidectl.py'), seasidectl],
  suite: ['integration', 'part6'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '10,12.2b'},
)

idle_foundation = static_library(
  'seaside-idle-foundation', ['src/idle_power.cpp', 'src/gamepad_activity.cpp',
    'src/selection_keeper.cpp'],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server], install: false,
)
idle_tests = executable(
  'seaside-part9-idle-tests',
  ['tests/unit/idle_power_test.cpp', idle_inhibit_client, idle_inhibit_code,
   display_protocols['ext-idle-notify-v1']],
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, wlroots, wayland_server, wayland_client],
  link_with: [idle_foundation, core], install: false,
)
idle_policy_tests = executable(
  'seaside-part9-idle-policy-tests', 'tests/unit/idle_policy_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, systemd, wlroots, wayland_server, threads],
  link_with: [session_foundation, idle_foundation], install: false,
)
test('part9-idle-policy', idle_policy_tests, suite: ['unit', 'part9'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '7.4,12.2b'},
)
test('part9-idle-power', idle_tests, suite: ['unit', 'part9'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '7.4,11,12.2b'},
)
selection_keeper_tests = executable(
  'seaside-selection-keeper-tests', 'tests/unit/selection_keeper_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, wlroots, wayland_server],
  link_with: [idle_foundation], install: false,
)
test('part12-selection-keeper', selection_keeper_tests, suite: ['unit', 'part12'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '12'},
)

trace_foundation = static_library(
  'seaside-trace-foundation', 'src/trace.cpp',
  include_directories: include_directories('src'),
  dependencies: [nlohmann_json, wayland_server, threads],
  link_with: [work_foundation, config_foundation], install: false,
)
trace_tests = executable(
  'seaside-part9-trace-tests', 'tests/unit/trace_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, nlohmann_json, wayland_server, threads],
  link_with: trace_foundation, install: false,
)
test('part9-trace', trace_tests, suite: ['unit', 'part9'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '10.5,10.6,12.1,12.2b'},
)

executable('seaside-part9-panel',
  ['tests/integration/part9_panel.cpp', layer_client, layer_client_code, xdg_shell_private_code],
  include_directories: include_directories('src'),
  dependencies: wayland_client, install: false,
)

browser_test = executable(
  'seaside-browser-preferences-test',
  ['tests/integration/browser_preferences.cpp', 'src/session_browser.cpp'],
  include_directories: include_directories('src'),
  dependencies: [gio_unix, nlohmann_json], link_with: config_foundation, install: false,
)
test('part12-browser-preferences', python,
  args: [files('tests/integration/test_browser_preferences.py'), browser_test],
  suite: ['integration', 'part12'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '12'},
)
test('part12-clipboard-history', python,
  args: [files('tests/integration/test_clipboard_history.py', 'tools/seaside-clipboard')],
  suite: ['integration', 'part12'], timeout: 60,
  env: {'SEASIDE_TEST_PART': '12'},
)
test('part12-open-with', python,
  args: [files('tests/integration/test_open_with.py'), browser_test],
  suite: ['integration', 'part12'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '12'},
)

seaside = executable(
  'seaside', ['src/session_entry.cpp', 'src/palette.cpp', 'src/session_environment.cpp', 'src/session_control.cpp', 'src/session_browser.cpp', 'src/output_config.cpp', build_info],
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, libdrm, systemd, pipewire, xkbcommon, xau, threads, nlohmann_json, gio_unix],
  link_with: [core, tty_foundation, config_foundation, capture_foundation, session_foundation,
              desktop_foundation, ipc_foundation, idle_foundation, trace_foundation,
              automation_foundation],
  # Installation runs the cursor theme tool.
  link_depends: [bridge_binary, cursor_theme_tool],
  install_rpath: '$ORIGIN' / fs.relative_to(get_option('prefix') / get_option('libdir') / 'seaside',
                                           get_option('prefix') / get_option('bindir')),
  install: true,
)
install_data('packaging/seaside-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('packaging/seaside.portal', install_dir: get_option('datadir') / 'xdg-desktop-portal' / 'portals')
install_data('tools/seaside-clipboard', 'tools/seaside-screenshot', install_dir: get_option('bindir'),
  install_mode: 'rwxr-xr-x')
install_data('packaging/black.png', install_dir: get_option('datadir') / 'seaside' / 'wallpapers')
install_data('packaging/xdg-desktop-portal-wlr/Seaside',
  install_dir: get_option('sysconfdir') / 'xdg' / 'xdg-desktop-portal-wlr',
)
install_data('packaging/xwayland-bridge/LICENSE', 'packaging/xwayland-bridge/OFL.txt',
  'packaging/xwayland-bridge/NOTICE.md', 'packaging/xwayland-bridge/THIRD-PARTY.txt',
  install_dir: get_option('datadir') / 'licenses' / 'seaside' / 'xwayland-satellite')
install_data(bridge_patches,
  install_dir: get_option('datadir') / 'doc' / 'seaside' / 'xwayland-bridge')
install_data('LICENSE', install_dir: get_option('datadir') / 'licenses' / 'seaside')
wlroots_license_dir = get_option('datadir') / 'licenses/seaside/wlroots'
wayland_protocol_copyright = fs.parent(wayland_protocol_dir) / 'doc/wayland-protocols/copyright'
wlroots_notice_sources = private_wlroots.get_variable('seaside_notice_sources')
if fs.is_file(wayland_protocol_copyright)
  wlroots_notice_sources += files(wayland_protocol_copyright)
endif
configure_file(
  input: wlroots_notice_sources,
  output: 'THIRD-PARTY.txt',
  command: [python, files('packaging/wlroots/notices.py'), '--protocol-dir', wayland_protocol_dir, '@INPUT@'],
  capture: true, install_dir: wlroots_license_dir,
)
install_data('packaging/wlroots/HWDATA.txt', 'packaging/wlroots/LGPL-2.1.txt',
  install_dir: wlroots_license_dir)
install_data('docs/config.example.toml',
  rename: 'config.example.toml', install_dir: get_option('datadir') / 'doc' / 'seaside',
)
test('part3-session-entry-guard', python,
  args: [files('tests/integration/test_session_entry.py'), seaside],
  suite: ['integration', 'part3'], timeout: 15,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3,12.2b'},
)
test('part10-installed-payload', python,
  args: [files('tests/packaging/test_installed_payload.py'), meson.project_source_root(), meson.project_build_root()],
  depends: [seaside, seasidectl], suite: ['integration', 'part10'], timeout: 45,
  env: {'SEASIDE_TEST_PART': '10', 'SEASIDE_REQUIREMENTS': '3,11.1,12.2b'},
)

headless_fixture = executable(
  'seaside-headless-fixture',
  'tests/integration/headless.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, threads],
  link_with: core,
  install: false,
)

part3_fixture = executable(
  'seaside-part3-fixture',
  ['tests/integration/part3.cpp', 'tests/integration/part3_bridge.cpp', 'tests/integration/part8_frame_fault.cpp',
   xdg_shell_client_header, xdg_shell_private_code,
   display_protocols['presentation-time'], display_protocols['fractional-scale-v1']],
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, threads],
  link_args: ['-Wl,--wrap=wlr_output_commit_state'],
  link_with: core, install: false,
)
test('part3-headless-session', part3_fixture, suite: ['integration', 'part3'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '2.1,2.2,3,12.2b'},
)
test('part8-display-protocols', part3_fixture, args: ['--display-protocols'],
  suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,8.2,11,12.2b'},
)

# Interposes sendmsg to time client socket writes; keep it out of LTO so the
# definition stays exported for libwayland.
input_flush_bench = executable(
  'seaside-bench-input-flush', 'tests/bench/input_flush.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, xkbcommon],
  cpp_args: ['-fno-lto'], link_args: ['-Wl,--export-dynamic-symbol=sendmsg'],
  link_with: [core, tty_foundation], install: false,
)
benchmark('input-flush', input_flush_bench, timeout: 30)
input_before_frame = executable(
  'seaside-input-before-frame', 'tests/integration/input_before_frame.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, xkbcommon],
  link_args: ['-Wl,--wrap=wl_client_flush', '-Wl,--wrap=wl_display_flush_clients',
              '-Wl,--wrap=wl_event_loop_add_idle', '-Wl,--wrap=wl_event_source_remove',
              '-Wl,--wrap=wlr_output_commit_state', '-Wl,--export-dynamic-symbol=sendmsg'],
  # Keep the sendmsg interposer out of LTO so libwayland binds to it.
  cpp_args: ['-fno-lto'],
  link_with: [core, tty_foundation], install: false,
)
test('part8-input-before-frame', input_before_frame, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,6.2,12.2b'},
)
# A fake DRM output whose driver rejects asynchronous commits, shared by the
# tearing benchmark and tests. It drives frames and the monotonic clock itself.
tearing_fixture_sources = [
  'tests/integration/tearing_fixture.cpp', 'tests/integration/part8_frame_fault.cpp',
  xdg_shell_client_header, xdg_shell_private_code, display_protocols['tearing-control-v1'],
  display_protocols['content-type-v1'], layer_client, layer_client_code,
  display_protocols['ext-background-effect-v1'][0],
]
tearing_fixture_link_args = [
  '-Wl,--wrap=wlr_output_commit_state', '-Wl,--wrap=wlr_output_is_drm', '-Wl,--wrap=drmGetCap',
  '-Wl,--wrap=wlr_scene_output_build_state', '-Wl,--wrap=wlr_scene_output_send_frame_done',
  '-Wl,--wrap=clock_gettime', '-Wl,--wrap=drmSetClientCap',
]
tearing_reject_bench = executable(
  'seaside-bench-tearing-reject', ['tests/bench/tearing_reject.cpp'] + tearing_fixture_sources,
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: tearing_fixture_link_args,
  link_with: core, install: false,
)
benchmark('tearing-reject', tearing_reject_bench, timeout: 60)
tearing_mode_bench = executable(
  'seaside-bench-tearing-mode', ['tests/bench/tearing_mode.cpp'] + tearing_fixture_sources,
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: tearing_fixture_link_args,
  link_with: core, install: false,
)
benchmark('tearing-mode', tearing_mode_bench, timeout: 60)
part8_tearing_fallback = executable(
  'seaside-part8-tearing-fallback',
  ['tests/integration/part8_tearing_fallback.cpp'] + tearing_fixture_sources,
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: tearing_fixture_link_args,
  link_with: core, install: false,
)
test('part8-tearing-fallback', part8_tearing_fallback, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,12.2b'},
)
part8_tearing_mode = executable(
  'seaside-part8-tearing-mode',
  ['tests/integration/part8_tearing_mode.cpp'] + tearing_fixture_sources,
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: tearing_fixture_link_args,
  link_with: core, install: false,
)
test('part8-tearing-mode', part8_tearing_mode, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,12.2b'},
)

part8_night_light = executable(
  'seaside-part8-night-light', 'tests/integration/part8_night_light.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server],
  link_args: ['-Wl,--wrap=wlr_output_commit_state', '-Wl,--wrap=wlr_output_get_gamma_size'],
  link_with: core, install: false,
)
test('part8-night-light', part8_night_light, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '8.2,11,12.2b'},
)

scanout_release = executable(
  'seaside-scanout-release', 'tests/integration/scanout_release.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, libdrm],
  link_args: ['-Wl,--wrap=wlr_output_commit_state', '-Wl,--wrap=wlr_scene_output_build_state'],
  link_with: core, install: false,
)
test('part8-scanout-release', scanout_release, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,12.2b'},
)

# Cursor-only frames on a static composed output. wlroots acquires swapchain
# buffers and begins render passes inside its shared library, so the bench
# interposes those exported symbols; the bridge's commit goes through a wrap.
cursor_frame_bench = executable(
  'seaside-bench-cursor-frame', 'tests/bench/cursor_frame.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman],
  link_args: ['-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--export-dynamic-symbol=wlr_renderer_begin_buffer_pass',
              '-Wl,--export-dynamic-symbol=wlr_swapchain_acquire'],
  link_with: core, install: false,
)
benchmark('cursor-frame', cursor_frame_bench, timeout: 30)

reuse_frame_test = executable(
  'seaside-reuse-frame', 'tests/integration/reuse_frame.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, libdrm],
  link_args: ['-Wl,--wrap=wlr_output_commit_state', '-Wl,--wrap=wlr_scene_output_build_state',
              '-Wl,--export-dynamic-symbol=wlr_renderer_begin_buffer_pass',
              '-Wl,--export-dynamic-symbol=wlr_swapchain_acquire'],
  link_with: core, install: false,
)
test('part8-reuse-undamaged-frame', reuse_frame_test, suite: ['integration', 'part8'], timeout: 20)

feedback_debounce = executable(
  'seaside-feedback-debounce', 'tests/integration/feedback_debounce.cpp',
  include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, libdrm],
  link_args: ['-Wl,--wrap=wlr_scene_output_build_state'],
  link_with: core, install: false,
)
test('part8-feedback-debounce', feedback_debounce, suite: ['integration', 'part8'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,12.2b'},
)

appearance_tests = executable(
  'seaside-appearance-tests',
  ['tests/unit/render_assets_test.cpp', 'tests/integration/part6_appearance.cpp',
   'tests/integration/part3_bridge.cpp'],
  include_directories: include_directories('src', 'tests/unit', 'tests/integration'),
  dependencies: [gtest, wlroots, wayland_server, pixman, libdrm, libpng, turbojpeg, libwebp],
  link_with: core, install: false,
)
palette_tests = executable(
  'seaside-palette-tests', ['tests/unit/palette_test.cpp', 'src/palette.cpp'],
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [gtest, nlohmann_json, wayland_server, xkbcommon],
  install: false,
)
test('part6-palette', palette_tests, suite: ['unit', 'part6'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '12.2b'},
)
test('part6-scene-appearance', appearance_tests, suite: ['integration', 'part6'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '2,8.1,12.2b'},
)

part6_output_tests = executable(
  'seaside-part6-output-tests',
  ['tests/integration/part6_outputs.cpp', 'tests/integration/part3_bridge.cpp',
   'src/output_config.cpp', 'src/session_control.cpp'],
  include_directories: include_directories('src', 'tests/unit', 'tests/integration'),
  dependencies: [gtest, wlroots, wayland_server, pixman, libdrm, nlohmann_json],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, ipc_foundation, trace_foundation],
  install: false,
)
test('part8-output-policy', part6_output_tests, suite: ['integration', 'part6', 'part8'], timeout: 20,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '5.2,5.3,6.1,8.1,8.2,10.6,12.2b'},
)

# Adaptive-sync transitions on a modelled capable display. The rig wraps the
# output commit because the headless backend rejects adaptive sync.
adaptive_sync_rig = ['tests/bench/adaptive_sync_rig.cpp', 'tests/integration/part3_bridge.cpp',
                     'src/output_config.cpp', xdg_shell_client_header, xdg_shell_private_code,
                     display_protocols['tearing-control-v1']]
adaptive_sync_wraps = ['-Wl,--wrap=wlr_output_commit_state', '-Wl,--wrap=wlr_output_is_drm',
                       '-Wl,--wrap=drmGetCap', '-Wl,--wrap=drmSetClientCap']
adaptive_sync_bench = executable(
  'seaside-bench-adaptive-sync', ['tests/bench/adaptive_sync_bench.cpp'] + adaptive_sync_rig,
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_args: adaptive_sync_wraps,
  link_with: [desktop_foundation, core, tty_foundation, config_foundation], install: false,
)
benchmark('adaptive-sync', adaptive_sync_bench, timeout: 30)
adaptive_sync_tests = executable(
  'seaside-adaptive-sync-tests',
  ['tests/integration/adaptive_sync_test.cpp', 'src/session_control.cpp'] + adaptive_sync_rig,
  include_directories: include_directories('src', 'tests/bench', 'tests/integration', 'tests/unit'),
  dependencies: [gtest, wlroots, wayland_server, wayland_client, pixman, libdrm, nlohmann_json],
  link_args: adaptive_sync_wraps,
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, ipc_foundation,
              trace_foundation], install: false,
)
test('part8-adaptive-sync', adaptive_sync_tests, suite: ['integration', 'part8'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,8.2,12.2b'},
)

if wlr_protocols.found()
  window_list_xml = wlr_protocol_dir / 'wlr-foreign-toplevel-management-unstable-v1.xml'
else
  foreach source : private_wlroots.get_variable('seaside_notice_sources')
    if fs.name(source) == 'wlr-foreign-toplevel-management-unstable-v1.xml'
      window_list_xml = source
    endif
  endforeach
endif
window_list_client = custom_target(
  'window-list-client-header', input: window_list_xml,
  output: 'wlr-foreign-toplevel-management-unstable-v1-client-protocol.h',
  command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
)
window_list_code = custom_target(
  'window-list-private-code', input: window_list_xml,
  output: 'wlr-foreign-toplevel-management-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
)
part4_fixture = executable(
  'seaside-part4-fixture',
  ['tests/integration/part4.cpp', 'tests/integration/part3_bridge.cpp', 'tests/integration/part8_frame_fault.cpp', 'src/window_screenshot.cpp',
   'src/output_config.cpp', 'src/session_control.cpp',
   capture_source_client, capture_copy_client, capture_copy_code, legacy_capture_client,
   xdg_shell_client_header, xdg_shell_private_code, activation_client_header, activation_private_code,
   layer_client, layer_client_code, display_protocols['xdg-decoration-unstable-v1'],
   display_protocols['viewporter'], display_protocols['linux-drm-syncobj-v1'],
   display_protocols['alpha-modifier-v1'], display_protocols['security-context-v1'],
   display_protocols['ext-workspace-v1'], window_list_client, window_list_code,
   foreign_toplevel_client, display_protocols['xdg-toplevel-icon-v1'],
   seat_protocol_code['pointer-constraints'], seat_protocol_code['relative-pointer']],
  include_directories: include_directories('src', 'tests/integration', 'tests/unit'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, libpng, xkbcommon, threads, gtest, nlohmann_json],
  link_args: ['-Wl,--wrap=wl_event_source_timer_update',
              '-Wl,--wrap=wl_event_source_remove', '-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--wrap=wlr_scene_rect_create', '-Wl,--wrap=wlr_scene_subsurface_tree_set_clip'],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, capture_foundation,
              automation_foundation, ipc_foundation, session_foundation, trace_foundation], install: false,
)
test('part4-headless-desktop', part4_fixture, suite: ['integration', 'part4'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '2.2,4,5,12.2b'},
)
# Prints one JSON object per metric: configures, projections and layer
# arranges caused by fullscreen transitions and hidden layer changes.
fullscreen_transition_bench = executable(
  'seaside-bench-fullscreen-transition',
  ['tests/bench/fullscreen_transition.cpp', 'tests/integration/part3_bridge.cpp',
   xdg_shell_client_header, xdg_shell_private_code, layer_client, layer_client_code],
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation], install: false,
)
benchmark('fullscreen-transition', fullscreen_transition_bench, timeout: 60)
# Reuses the headless desktop fixtures above, so it shares their sources and wraps.
pointer_path_bench = executable(
  'seaside-bench-pointer-path',
  ['tests/bench/pointer_path_bench.cpp', 'tests/integration/part3_bridge.cpp', 'tests/integration/part8_frame_fault.cpp', 'src/window_screenshot.cpp',
   'src/output_config.cpp', 'src/session_control.cpp',
   capture_source_client, capture_copy_client, capture_copy_code, legacy_capture_client,
   xdg_shell_client_header, xdg_shell_private_code, activation_client_header, activation_private_code,
   layer_client, layer_client_code, display_protocols['xdg-decoration-unstable-v1'],
   display_protocols['viewporter'], display_protocols['linux-drm-syncobj-v1'],
   display_protocols['alpha-modifier-v1'], display_protocols['security-context-v1'],
   display_protocols['ext-workspace-v1'], window_list_client, window_list_code,
   foreign_toplevel_client, display_protocols['xdg-toplevel-icon-v1'],
   seat_protocol_code['pointer-constraints'], seat_protocol_code['relative-pointer']],
  include_directories: include_directories('src', 'tests/integration', 'tests/unit'),
  cpp_args: ['-Wno-unused-function'],
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, libpng, xkbcommon, threads, gtest, nlohmann_json],
  link_args: ['-Wl,--wrap=wl_event_source_timer_update',
              '-Wl,--wrap=wl_event_source_remove', '-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--wrap=wlr_scene_rect_create', '-Wl,--wrap=wlr_scene_subsurface_tree_set_clip'],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, capture_foundation,
              automation_foundation, ipc_foundation, session_foundation, trace_foundation], install: false,
)
benchmark('pointer-path', pointer_path_bench, timeout: 60)
# Shares the headless desktop fixtures too.
backdrop_blur_test = executable(
  'seaside-backdrop-blur-test',
  ['tests/integration/backdrop_blur.cpp', 'tests/integration/part3_bridge.cpp', 'tests/integration/part8_frame_fault.cpp', 'src/window_screenshot.cpp',
   'src/output_config.cpp', 'src/session_control.cpp',
   capture_source_client, capture_copy_client, capture_copy_code, legacy_capture_client,
   xdg_shell_client_header, xdg_shell_private_code, activation_client_header, activation_private_code,
   layer_client, layer_client_code, display_protocols['xdg-decoration-unstable-v1'],
   display_protocols['viewporter'], display_protocols['linux-drm-syncobj-v1'],
   display_protocols['alpha-modifier-v1'], display_protocols['security-context-v1'],
   display_protocols['ext-workspace-v1'], window_list_client, window_list_code,
   foreign_toplevel_client, display_protocols['xdg-toplevel-icon-v1'],
   seat_protocol_code['pointer-constraints'], seat_protocol_code['relative-pointer'],
   display_protocols['ext-background-effect-v1'][0]],
  include_directories: include_directories('src', 'tests/integration', 'tests/unit'),
  cpp_args: ['-Wno-unused-function'],
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, libpng, xkbcommon, threads, gtest, nlohmann_json],
  link_args: ['-Wl,--wrap=wl_event_source_timer_update',
              '-Wl,--wrap=wl_event_source_remove', '-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--wrap=wlr_scene_rect_create', '-Wl,--wrap=wlr_scene_subsurface_tree_set_clip'],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, capture_foundation,
              automation_foundation, ipc_foundation, session_foundation, trace_foundation], install: false,
)
foreach scenario : ['windows', 'protocol', 'regions', 'transforms', 'content', 'over-fullscreen', 'window-regions', 'idle', 'edges', 'random']
  test('part11-backdrop-' + scenario, backdrop_blur_test, args: [scenario],
    suite: ['integration', 'part11'], timeout: 30)
endforeach
benchmark('backdrop-blur', backdrop_blur_test, args: ['cost'], timeout: 60)
projection_sync_model = shared_library('seaside-projection-sync-model',
  'tests/integration/projection_sync_model.cpp', include_directories: include_directories('src'),
  dependencies: [wlroots, wayland_server, pixman, libdrm], install: false)
if gles_dependencies.length() > 0
  shared_library('seaside-projection-export-failure', 'tests/integration/projection_export_failure.cpp',
    dependencies: gles_dependencies, build_by_default: false, install: false)
endif
test('part8-projection-sync', part4_fixture, args: ['projection-sync'],
  suite: ['integration', 'part8'], timeout: 20, depends: projection_sync_model,
  env: {'LD_PRELOAD': projection_sync_model.full_path(), 'SEASIDE_TEST_PART': '8',
        'SEASIDE_REQUIREMENTS': '6.1,6.2,11,12.2b'})
test('part13-workspace-launch', part4_fixture, args: ['workspace-launch'],
  suite: ['integration', 'part13'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.1'},
)
workspace_runtime_tests = executable(
  'seaside-workspace-runtime-tests', 'tests/unit/workspace_runtime_test.cpp',
  include_directories: include_directories('src'),
  dependencies: [gtest, wayland_server, threads], link_with: core,
  link_args: ['-Wl,--wrap=unlinkat', '-Wl,--wrap=socketpair'], install: false,
)
test('part13-workspace-runtime', workspace_runtime_tests, suite: ['unit', 'part13'], timeout: 15,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.1'},
)
test('part13-background-automation', part4_fixture, args: ['background-automation'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.3'},
)
# Starts the prepared bridge and the installed Xwayland.
test('part13-x11-automation', part4_fixture,
  args: ['x11-automation', bridge_binary, x11_client],
  suite: ['integration', 'part13'], timeout: 60,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.3'},
)
if grim.found()
  test('part13-background-acceptance', part4_fixture, args: ['background-acceptance'],
    suite: ['integration', 'part13'], timeout: 30,
    env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.5.1,13.5.2,13.5.3'},
  )
  test('part6-monitor-screenshot', part4_fixture,
    args: ['monitor-screenshot', files('tools/seaside-screenshot'), seasidectl],
    suite: ['integration', 'part6'], timeout: 30,
    env: {'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '10,12.2b'},
  )
endif
test('part4-rounded-corners', part4_fixture, args: ['rounded-corners'],
  suite: ['integration', 'part4'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '4,12.2b'},
)
test('part4-application-titlebars', part4_fixture, args: ['titlebars'],
  suite: ['integration', 'part4'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '4', 'SEASIDE_REQUIREMENTS': '4,8.1,12.2b'},
)
test('part5-headless-dwindle', part4_fixture, args: ['dwindle'], suite: ['integration', 'part5'],
  timeout: 30, env: {'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.1,4.2,4.5,6.2,12.2b'},
)
test('part5-fixed-size-windows', part4_fixture, args: ['fixed-size'],
  suite: ['integration', 'part5'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.1,4.5'},
)
test('part5-paused-client-resize', part4_fixture, args: ['paused-resize'],
  suite: ['integration', 'part5'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.1,4.2,4.5,6.2'},
)
test('part5-headless-scrolling', part4_fixture, args: ['scrolling'], suite: ['integration', 'part5'],
  timeout: 30, env: {'SEASIDE_TEST_PART': '5', 'SEASIDE_REQUIREMENTS': '4.3,4.4,5,6.2,12.2b'},
)
test('part6-headless-attention', part4_fixture, args: ['attention'], suite: ['integration', 'part6'],
  timeout: 30, env: {'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '6.1,8.1,10.4,12.2b'},
)
test('part8-fullscreen-aspect', part4_fixture, args: ['fullscreen-aspect'],
  suite: ['integration', 'part8'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,6.2,7.2,12.2b'},
)
test('part8-native-viewport', part4_fixture, args: ['native-viewport'],
  suite: ['integration', 'part8'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.1,6.2,7.2,12.2b'},
)
test('part8-scanout-transform', part4_fixture, args: ['scanout-transform'],
  suite: ['integration', 'part8'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '8', 'SEASIDE_REQUIREMENTS': '6.2,7.2,12.2b'},
)
test('part12-fullscreen-confinement', part4_fixture, args: ['fullscreen-confinement'],
  suite: ['integration', 'part12'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '12', 'SEASIDE_REQUIREMENTS': '6.1,6.2,7.2,12.2b'},
)
test('part12-fullscreen-lock', part4_fixture, args: ['fullscreen-lock'],
  suite: ['integration', 'part12'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '12', 'SEASIDE_REQUIREMENTS': '6.1,6.2,7.2,12.2b'},
)
test('part13-fullscreen-lock-cycle', part4_fixture, args: ['fullscreen-lock-cycle'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '13.4'},
)
test('part13-window-stacking', part4_fixture, args: ['window-stacking'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '4.1,4.4,6.1,6.2,7.2'},
)
test('part13-window-list', part4_fixture, args: ['window-list'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '4.1,4.4,11'},
)
test('part13-workspace-list', part4_fixture, args: ['workspace-list'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '4.1,4.4,11'},
)
test('part13-socket-windows', part4_fixture, args: ['socket-windows'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '4.1,10,11'},
)
test('part13-sandboxed-app', part4_fixture, args: ['sandboxed-app'],
  suite: ['integration', 'part13'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '13', 'SEASIDE_REQUIREMENTS': '4.4,11'},
)
test('part9-layer-shell', part4_fixture, args: ['layer-shell'], suite: ['integration', 'part9'],
  timeout: 30, env: {'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '4.4,6.1,7.1,11,12.2b'},
)
test('part9-overlays-over-fullscreen', part4_fixture, args: ['overlays-over-fullscreen'],
  suite: ['integration', 'part9'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '4.4,6.1,7.1'},
)
test('part9-fullscreen-stability', part4_fixture, args: ['fullscreen-stability'],
  suite: ['integration', 'part9'], timeout: 30,
  env: {'SEASIDE_TEST_PART': '9', 'SEASIDE_REQUIREMENTS': '4.4,6.1,7.1'},
)

test('part6-binding-reload-during-drag', part4_fixture, args: ['binding-reload'],
  suite: ['integration', 'part6'], timeout: 20,
  env: {'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '4.5,8.1,8.3,12.2b'},
)

portal_smoke = executable(
  'seaside-portal-smoke', ['tests/integration/portal_smoke.cpp', 'tests/integration/part3_bridge.cpp'],
  include_directories: include_directories('src', 'tests/integration'),
  dependencies: [wlroots, wayland_server, pixman, libdrm, systemd, pipewire, threads],
  link_with: [core, capture_foundation, session_foundation], install: false,
)
portal_stream = executable('seaside-portal-stream', 'tests/integration/portal_stream.cpp',
  dependencies: [systemd, pipewire], install: false,
)
part7_native_client = executable('seaside-part7-native-client',
  ['tests/integration/part7_native_client.cpp', xdg_shell_client_header, xdg_shell_private_code,
   seat_protocol_code['pointer-constraints'], seat_protocol_code['relative-pointer']],
  dependencies: wayland_client, install: false,
)
executable('seaside-frame-pacing-client',
  ['tests/integration/frame_pacing_client.cpp', xdg_shell_client_header, xdg_shell_private_code,
   display_protocols['presentation-time']],
  dependencies: wayland_client, install: false,
)
wayland_input_protocols = [xdg_shell_client_header, xdg_shell_private_code, display_protocols['xdg-toplevel-icon-v1']]
foreach protocol : [
  'unstable/text-input/text-input-unstable-v3',
  'tests/protocols/input-method-unstable-v2',
  'tests/protocols/virtual-keyboard-unstable-v1',
]
  name = protocol.split('/')[-1]
  xml = protocol.startswith('tests/') ? files(protocol + '.xml') : wayland_protocol_dir / (protocol + '.xml')
  wayland_input_protocols += custom_target(
    name + '-client-header', input: xml, output: name + '-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'],
  )
  wayland_input_protocols += custom_target(
    name + '-private-code', input: xml, output: name + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'],
  )
endforeach
wayland_input_client = executable('seaside-wayland-input-client',
  ['tests/integration/wayland_input_client.cpp', wayland_input_protocols],
  dependencies: [wayland_client], install: false,
)
# Reuses the headless desktop fixtures above, so it shares their sources and wraps.
session_lock_test = executable(
  'seaside-session-lock-test',
  ['tests/integration/session_lock.cpp', 'tests/integration/part3_bridge.cpp', 'tests/integration/part8_frame_fault.cpp', 'src/window_screenshot.cpp',
   'src/output_config.cpp', 'src/session_control.cpp', wayland_input_protocols,
   capture_source_client, capture_copy_client, capture_copy_code, legacy_capture_client,
   activation_client_header, activation_private_code,
   layer_client, layer_client_code, display_protocols['xdg-decoration-unstable-v1'],
   display_protocols['viewporter'], display_protocols['linux-drm-syncobj-v1'],
   display_protocols['alpha-modifier-v1'], display_protocols['security-context-v1'],
   display_protocols['ext-workspace-v1'], display_protocols['ext-session-lock-v1'],
   display_protocols['ext-background-effect-v1'][0],
   window_list_client, window_list_code, foreign_toplevel_client,
   seat_protocol_code['pointer-constraints'], seat_protocol_code['relative-pointer']],
  include_directories: include_directories('src', 'tests/integration', 'tests/unit'),
  cpp_args: ['-Wno-unused-function'],
  dependencies: [wlroots, wayland_server, wayland_client, pixman, libdrm, libpng, xkbcommon, threads, gtest, nlohmann_json],
  link_args: ['-Wl,--wrap=wl_event_source_timer_update',
              '-Wl,--wrap=wl_event_source_remove', '-Wl,--wrap=wlr_output_commit_state',
              '-Wl,--wrap=wlr_scene_subsurface_tree_set_clip', '-Wl,--wrap=wlr_scene_rect_create',
              '-Wl,--wrap=_Z24seaside_blur_finish_glesP12wlr_renderer',
              '-Wl,--wrap=_Z26seaside_blur_uses_cpu_glesP12wlr_renderer',
              '-Wl,--wrap=wlr_scene_output_build_state'],
  link_with: [desktop_foundation, core, tty_foundation, config_foundation, capture_foundation,
              automation_foundation, ipc_foundation, session_foundation, trace_foundation], install: false,
)
foreach scenario : ['unlock', 'confirmation', 'hotplug', 'crash', 'second-lock', 'held-input', 'grabs',
                    'drag-and-menu', 'input-method', 'requests', 'capture', 'scanout', 'overlays', 'blur',
                    'stuck-monitor', 'takeover', 'devices', 'teardown', 'random']
  test('session-lock-' + scenario, session_lock_test, args: [scenario], suite: 'integration', timeout: 30)
endforeach
test('native-wayland-input', part4_fixture, args: ['wayland-input', wayland_input_client],
  suite: 'integration', timeout: 15,
)
test('part3-real-portals', python,
  args: [files('tests/integration/test_real_portals.py'), portal_smoke,
         files('packaging/seaside-portals.conf')],
  suite: ['integration', 'part3'], timeout: 35,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,7,12.2b'},
)
test('part3-real-portals-zero-outputs', python,
  args: [files('tests/integration/test_real_portals.py'), portal_smoke,
         files('packaging/seaside-portals.conf'), '--no-outputs'],
  suite: ['integration', 'part3'], timeout: 35,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '3.1,5.2,7.2,12.2b'},
)
test('part7-headless-portal-stream', python,
  args: [files('tests/integration/test_real_portals.py'), portal_smoke,
         files('packaging/seaside-portals.conf'), '--stream-receiver', portal_stream,
         '--native-client', part7_native_client],
  suite: ['integration', 'part7'], timeout: 45,
  env: {'SEASIDE_TEST_PART': '7', 'SEASIDE_REQUIREMENTS': '7.2,11,12.2b'},
)

drm_probe = executable(
  'seaside-probe-drm',
  'tools/probe-drm.cpp',
  dependencies: libdrm,
  install: false,
)

drm_report_fixture = executable(
  'seaside-probe-report-fixture',
  'tests/probe/report-fixture.cpp',
  dependencies: libdrm,
  install: false,
)

test('headless-lifecycle', headless_fixture, suite: 'integration', timeout: 30)

wrapped_functions = [
  'wl_display_create', 'wl_display_destroy',
  'wlr_allocator_autocreate', 'wlr_renderer_init_wl_shm',
  'wlr_compositor_create', 'wlr_backend_start',
  'wlr_backend_destroy', 'wlr_allocator_destroy', 'wlr_renderer_destroy',
]
wrap_arguments = []
foreach function : wrapped_functions
  wrap_arguments += '-Wl,--wrap=' + function
endforeach
server_tests = executable(
  'seaside-server-tests',
  ['tests/unit/server_test.cpp', 'tests/unit/wlroots_fixture.cpp'],
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [wlroots, wayland_server, pixman, threads, gtest],
  link_with: core,
  link_args: wrap_arguments,
  install: false,
)
test('server-ownership', server_tests, suite: 'unit', timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '1', 'SEASIDE_REQUIREMENTS': '2.2,12.2b'},
)
server_loop_tests = executable(
  'seaside-server-loop-tests', 'tests/unit/server_loop_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [wlroots, wayland_server, pixman, threads, gtest],
  link_with: core, install: false,
)
test('part3-server-loop', server_loop_tests, suite: ['unit', 'part3'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '2.1,3,12.2b'},
)
config_tests = executable(
  'seaside-config-tests',
  ['tests/unit/config_test.cpp', 'tests/unit/bindings_test.cpp', 'tests/unit/config_store_test.cpp',
   'tests/unit/config_transaction_test.cpp'],
  include_directories: include_directories('src'),
  dependencies: [tomlplusplus, xkbcommon, wayland_server, threads, gtest],
  cpp_args: ['-DTOML_ENABLE_UNRELEASED_FEATURES=0', '-DSEASIDE_SOURCE_ROOT="' + meson.project_source_root() + '"'],
  link_with: config_foundation,
  install: false,
)
test('part2-config', config_tests, suite: ['unit', 'part2'], timeout: 60,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '2', 'SEASIDE_REQUIREMENTS': '8.1,8.2,8.3,9'},
)
live_config_tests = executable(
  'seaside-live-config-tests', 'tests/unit/live_config_test.cpp',
  include_directories: include_directories('src', 'tests/unit'),
  dependencies: [tomlplusplus, xkbcommon, wayland_server, threads, gtest],
  link_with: config_foundation, install: false,
)
test('part6-live-config', live_config_tests, suite: ['unit', 'part6'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '6', 'SEASIDE_REQUIREMENTS': '8.1,8.2,8.3,9'},
)
state_tests = executable(
  'seaside-state-tests',
  ['tests/unit/work_queue_test.cpp', 'tests/unit/state_test.cpp'],
  include_directories: include_directories('src'),
  dependencies: [tomlplusplus, xkbcommon, wayland_server, threads, gtest],
  link_with: config_foundation,
  install: false,
)
test('part2-state-workers', state_tests, suite: ['unit', 'part2'], timeout: 30,
  env: {'SEASIDE_GTEST': '1', 'SEASIDE_TEST_PART': '2', 'SEASIDE_REQUIREMENTS': '2.2,8.1,12.2b'},
)
test(
  'code-quality', python,
  args: [files('tools/check-code'), '--build-dir', meson.current_build_dir()],
  suite: 'quality', timeout: 480, is_parallel: false,
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '14.3'},
)
test(
  'runner',
  python,
  args: files('tests/runner/test_runner.py'),
  env: {'SEASIDE_HEADLESS_FIXTURE': headless_fixture.full_path(),
        'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '12.2b'},
  depends: headless_fixture,
  suite: 'runner',
  timeout: 90,
)
test(
  'bench-runner',
  python,
  args: files('tests/runner/test_bench.py'),
  env: {'SEASIDE_TEST_PART': '3', 'SEASIDE_REQUIREMENTS': '12.2b'},
  suite: 'runner',
  timeout: 60,
)
test('drm-capability-observation', drm_probe, suite: 'hardware', timeout: 10, is_parallel: false)
test(
  'drm-probe-contract',
  python,
  args: [
    files('tests/probe/test_probe.py'),
    '--probe', drm_probe.full_path(),
    '--fixture', drm_report_fixture.full_path(),
  ],
  suite: 'unit',
  depends: [drm_probe, drm_report_fixture],
  timeout: 15,
)

summary({
  'wlroots API family': wlroots.version(),
  'Wayland': wayland_server.version(),
  'Protocol XML package': wayland_protocols.version(),
  'libdrm': libdrm.version(),
  'Fixture renderer': 'pixman, offscreen tests only',
  'Installed product targets': 'seaside TTY session, seasidectl',
  'C++ standard': 'C++23',
  'GoogleTest': gtest.version(),
  'TOML parser (strict 1.0)': tomlplusplus.version(),
  'JSONL IPC library': nlohmann_json.version(),
  'Wallpaper codecs': [libpng.version(), turbojpeg.version(), libwebp.version()],
  'Configuration banner PangoCairo': pangocairo.version(),
  'XKB keysyms': xkbcommon.version(),
  'D-Bus client API': systemd.version(),
  'PipeWire client API': pipewire.version(),
}, section: 'Foundation build baseline')
