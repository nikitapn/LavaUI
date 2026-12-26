# LavaForge's runtime in C++: the model everybody shares and the simulation
# (docs/forge-cpp-rewrite.md), what shows it, and the engine LavaForge starts.
# Nothing here needs Swift.
forge_root = meson.project_source_root()

# Box3D, as SwiftPM's CBox3D: C17, for large worlds. Meson takes no files from
# under third-party (its subproject_dir), so each is included by one made here.
box3d_src = forge_root / 'third-party/box3d/src'
box3d_files = [
  'aabb', 'arena_allocator', 'bitset', 'block_allocator', 'body', 'broad_phase',
  'capsule', 'compound', 'constraint_graph', 'contact', 'contact_solver',
  'convex_manifold', 'core', 'distance', 'distance_joint', 'dynamic_tree',
  'height_field', 'hull', 'id_pool', 'island', 'joint', 'manifold',
  'math_functions', 'mesh', 'mesh_contact', 'motion_lock_joint', 'motor_joint',
  'mover', 'mover_joint', 'name_cache', 'parallel_for', 'parallel_joint',
  'physics_world', 'pogo_joint', 'prismatic_joint', 'recording', 'replay',
  'revolute_joint', 'scheduler', 'sensor', 'shape', 'simd', 'solver',
  'solver_set', 'sphere', 'spherical_joint', 'table', 'timer', 'tire_joint',
  'triangle_manifold', 'types', 'weld_joint', 'wheel_joint', 'wide4', 'wide8',
  'world_snapshot',
]
box3d_sources = []
foreach name : box3d_files
  box3d_sources += configure_file(
    input: 'box3d/include.c.in',
    output: 'box3d_@0@.c'.format(name),
    configuration: {'file': box3d_src / name + '.c'},
  )
endforeach
forge_physics_args = ['-DBOX3D_DOUBLE_PRECISION', '-isystem', forge_root / 'third-party/box3d/include']
box3d_lib = static_library(
  'box3d', box3d_sources,
  c_args: forge_physics_args + ['-I' + box3d_src, '-w'],
  override_options: ['c_std=gnu17', 'optimization=2'],
  dependencies: dependency('threads'),
)

# The one user of Box3D's headers.
forge_physics_inc = include_directories('../Sources/CLavaForgePhysics/include')
forge_physics_lib = static_library(
  'forge_physics', '../Sources/CLavaForgePhysics/lava_forge_physics.cpp',
  cpp_args: forge_physics_args,
  include_directories: forge_physics_inc,
  link_with: box3d_lib,
  override_options: ['optimization=2'],
)

# The VM that in-game controllers run on.
stvm_lib = static_library(
  'stvm', '../stvm/vm/stvm.c',
  include_directories: include_directories('../stvm/include', '../stvm/include/stvm'),
  override_options: ['c_std=c99', 'optimization=2'],
)
stvm_dep = declare_dependency(link_with: stvm_lib, include_directories: include_directories('../stvm/include'))

# With -Dtracy. Canvas has the client.
forge_trace_args = []
forge_trace_deps = []
if is_variable('tracy_defines')
  forge_trace_args = tracy_defines + ['-isystem', forge_root / 'third-party/tracy/public']
  forge_trace_deps = [canvas_dep]
endif

forge_model_dep = declare_dependency(
  include_directories: include_directories('include'),
  compile_args: ['-isystem', forge_root / 'third-party/hlslpp/include'] + forge_trace_args,
  dependencies: forge_trace_deps,
)

forge_gtest_dep = dependency('gtest', main: true, required: false)
if forge_gtest_dep.found()
  test('forge_math_tests', executable(
    'forge_math_tests', 'tests/test_math.cpp',
    dependencies: [forge_model_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ))
endif

if forge_gtest_dep.found()
  test('forge_physics_tests', executable(
    'forge_physics_tests', 'tests/test_physics.cpp',
    include_directories: forge_physics_inc,
    link_with: forge_physics_lib,
    dependencies: [forge_model_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ))
endif

if not vulkan_dep.found()
  subdir_done()
endif

# EnTT is the simulation's own business: nobody else gets its headers.
forge_simulation_lib = static_library(
  'forge_simulation',
  'simulation/building.cpp', 'simulation/checkpoint.cpp', 'simulation/flow.cpp', 'simulation/flying.cpp', 'simulation/geology.cpp', 'simulation/oil.cpp', 'simulation/oil_lines.cpp', 'simulation/ore.cpp', 'simulation/groundwater.cpp', 'simulation/seismic.cpp', 'simulation/fire.cpp', 'simulation/radio.cpp', 'simulation/solar.cpp', 'simulation/map.cpp', 'simulation/map_hand.cpp', 'simulation/wells.cpp', 'simulation/ground.cpp', 'simulation/glb.cpp', 'simulation/items.cpp', 'simulation/wax.cpp', 'simulation/lakes.cpp', 'simulation/lay.cpp', 'simulation/levels.cpp', 'simulation/sky.cpp', 'simulation/loose.cpp', 'simulation/ships.cpp',
  'simulation/controller.cpp', 'simulation/players.cpp', 'simulation/programs.cpp', 'simulation/snap.cpp', 'simulation/power.cpp', 'simulation/parts.cpp', 'simulation/scene.cpp', 'simulation/scene_save.cpp', 'simulation/screens.cpp',
  'simulation/simulation.cpp', 'simulation/water.cpp',
  cpp_args: ['-isystem', forge_root / 'third-party/entt/src', '-isystem', forge_root / 'third-party/glaze/include',
             '-DFORGE_STC="' + (forge_root / 'third-party/llvm-opt-prebuilt/out/bin/stc') + '"'],
  include_directories: forge_physics_inc,
  link_with: forge_physics_lib,
  dependencies: [forge_model_dep, stvm_dep, cms_dep],
  override_options: ['warning_level=3'],
)
forge_simulation_dep = declare_dependency(link_with: forge_simulation_lib, dependencies: forge_model_dep)

# Playing in a world from somewhere else, over whatever carries it.
forge_net_lib = static_library(
  'forge_net', 'net/host.cpp', 'net/key.cpp', 'net/link.cpp', 'net/nearby.cpp', 'net/remote.cpp',
  include_directories: [include_directories('..'), forge_physics_inc],
  dependencies: [forge_simulation_dep, cms_dep, xxhash_dep],
  override_options: ['warning_level=3'],
)
forge_net_dep = declare_dependency(link_with: forge_net_lib, include_directories: include_directories('..'), dependencies: forge_simulation_dep)

executable('forge_net_bench', 'tests/bench_net.cpp', dependencies: forge_net_dep, build_by_default: false, override_options: ['warning_level=3'])

# What is seen of a world: the renderer, with the canvas for touchscreens where
# that is built.
libdrm_dep = dependency('libdrm', required: false)
nprpc_peers = nprpc_dep.found() and import('fs').exists('engine/gen/forge.cpp')
if libdrm_dep.found() and nprpc_peers
  render_src = '../Sources/CLavaForgeRender'
  forge_canvas = is_variable('canvas_dep') ? [canvas_dep] : []
  forge_render_lib = static_library(
    'forge_render',
    # Canvas has its own reader of pictures.
    forge_canvas.length() > 0 ? [render_src / 'canvas_bridge.cpp'] : ['client/no_canvas.cpp', render_src / 'stb_image_impl.cpp'],
    render_src / 'frame.cpp', render_src / 'gpu.cpp', render_src / 'groups.cpp', render_src / 'hot_reload.cpp',
    render_src / 'lods.cpp', render_src / 'materials.cpp', render_src / 'meshes.cpp', render_src / 'pipelines.cpp',
    render_src / 'post.cpp', render_src / 'renderer.cpp', render_src / 'shaders.cpp', render_src / 'shadows.cpp',
    render_src / 'simplify.cpp', render_src / 'skies.cpp', render_src / 'targets.cpp',
    render_src / 'textures.cpp', render_src / 'volumes.cpp', render_src / 'tests/meshoptimizer.cpp',
    cpp_args: [
      '-isystem', forge_root / 'third-party/vma/include', '-isystem', forge_root / 'third-party/stb',
      '-isystem', forge_root / 'third-party/hlslpp/include', '-isystem', forge_root / 'third-party/meshoptimizer/src',
    ],
    include_directories: include_directories(render_src, render_src / 'include'),
    dependencies: [vulkan_dep, libdrm_dep, xxhash_dep, dependency('threads')] + forge_canvas,
    override_options: ['optimization=2'],
  )
  forge_client_lib = static_library(
    'forge_client', 'client/figure.cpp', 'client/ground_view.cpp', 'client/held.cpp', 'client/map_sheet.cpp', 'client/part_models.cpp', 'client/screen_view.cpp', 'client/ship_model.cpp', 'client/view.cpp', 'client/water_view.cpp',
    cpp_args: ['-isystem', forge_root / 'third-party/glaze/include',
               '-DFORGE_MODELS="' + (forge_root / 'forge/models') + '"'],
    include_directories: include_directories('..', render_src / 'include'),
    link_with: forge_render_lib,
    dependencies: [forge_simulation_dep, cms_dep],
    override_options: ['warning_level=3'],
  )
  forge_client_dep = declare_dependency(
    link_with: forge_client_lib,
    include_directories: include_directories('..', render_src / 'include'),
    dependencies: [forge_simulation_dep, cms_dep],
  )

  # Made by scripts/gen_stubs.sh from idl/forge.npidl.
  forge_peers_lib = static_library(
    'forge_peers', 'engine/gen/forge.cpp',
    cpp_args: ['-w'], dependencies: nprpc_dep,
  )
  forge_engine_lib = static_library(
    'forge_engine', 'engine/agent.cpp', 'engine/arranger.cpp', 'engine/brush.cpp', 'engine/builder.cpp', 'engine/desk.cpp', 'engine/editor.cpp', 'engine/engine.cpp', 'engine/player.cpp', 'engine/scripts.cpp',
    cpp_args: ['-isystem', forge_root / 'third-party/glaze/include'],
    include_directories: include_directories('../ForgeSDK/Sources/CLavaForgeScriptABI/include'),
    link_with: forge_peers_lib,
    dependencies: [forge_client_dep, forge_net_dep, nprpc_dep],
    override_options: ['warning_level=3'],
  )
  forge_parts_args = ['-DFORGE_PARTS="' + (forge_root / 'Sources/LavaForgeCore/Resources/parts.json') + '"']
  forge_quic_lib = static_library(
    'forge_quic', 'net/quic.cpp', 'net/gen/forge_game.cpp',
    include_directories: include_directories('..'),
    cpp_args: ['-DNPRPC_ENABLE_QUIC'],
    dependencies: [forge_net_dep, nprpc_dep],
  )
  forge_quic_dep = declare_dependency(link_with: forge_quic_lib, dependencies: [forge_net_dep, nprpc_dep])
  forge_engine_exe = executable(
    'LavaForgeEngine', 'engine/main.cpp',
    cpp_args: forge_parts_args + ['-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"'],
    include_directories: include_directories('../ForgeSDK/Sources/CLavaForgeScriptABI/include'),
    link_with: forge_engine_lib,
    dependencies: [forge_client_dep, forge_quic_dep, nprpc_dep, libdrm_dep],
    override_options: ['warning_level=3'],
  )
  # A world for others to play in, and nothing to see of it here.
  forge_server_exe = executable(
    'LavaForgeServer', 'server/main.cpp',
    cpp_args: forge_parts_args,
    dependencies: forge_quic_dep,
    override_options: ['warning_level=3'],
  )
  if forge_gtest_dep.found()
    test('forge_quic_tests', executable(
      'forge_quic_tests', 'tests/test_quic.cpp',
      cpp_args: ['-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"'],
      dependencies: [forge_quic_dep, forge_gtest_dep],
      override_options: ['warning_level=3'],
    ), args: [forge_server_exe], timeout: 120)
  endif
  # By its agent, as anybody would. It needs a GPU, and none that is looked at.
  test('forge_engine_tests', find_program('tests/test_engine.py'), args: [forge_engine_exe], timeout: 300)
  # As a program would that has a scene in its window.
  if forge_gtest_dep.found()
    test('forge_player_tests', executable(
      'forge_player_tests', 'tests/test_player.cpp',
      cpp_args: ['-DFORGE_ENGINE="' + forge_engine_exe.full_path() + '"', '-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"'],
      include_directories: include_directories('..'),
      link_with: forge_peers_lib,
      dependencies: [nprpc_dep, libdrm_dep, forge_gtest_dep],
    ), depends: forge_engine_exe, timeout: 120)
  endif
endif

if forge_gtest_dep.found()
  # How parts look, without a GPU.
  test('forge_model_tests', executable(
    'forge_model_tests', 'tests/test_models.cpp', 'simulation/glb.cpp', 'client/part_models.cpp',
    cpp_args: ['-isystem', forge_root / 'third-party/glaze/include',
               '-DFORGE_MODELS="' + (forge_root / 'forge/models') + '"',
               '-DFORGE_PARTS="' + (forge_root / 'Sources/LavaForgeCore/Resources/parts.json') + '"'],
    include_directories: [include_directories('..'), include_directories('../Sources/CLavaForgeRender/include')],
    dependencies: [forge_simulation_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ))
  test('forge_net_tests', executable(
    'forge_net_tests', 'tests/test_net.cpp',
    # To bake small planets.
    cpp_args: ['-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"',
               '-DFORGE_PARTS="' + (forge_root / 'Sources/LavaForgeCore/Resources/parts.json') + '"'] + cms_third_party_args,
    include_directories: [forge_physics_inc, cms_inc],
    dependencies: [forge_net_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ), timeout: 300)
  test('forge_simulation_tests', executable(
    'forge_simulation_tests', 'tests/test_building.cpp', 'tests/test_geology.cpp', 'tests/test_wells.cpp', 'tests/test_ore.cpp', 'tests/test_groundwater.cpp', 'tests/test_seismic.cpp', 'tests/test_fire.cpp', 'tests/test_radio.cpp', 'tests/test_solar.cpp', 'tests/test_map.cpp', 'tests/test_lakes.cpp', 'tests/test_players.cpp', 'tests/test_power.cpp',
    'tests/test_scene.cpp', 'tests/test_ships.cpp', 'tests/test_sky.cpp', 'tests/test_world.cpp', 'tests/test_worlds.cpp',
    # To bake small planets.
    cpp_args: ['-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"',
               '-DFORGE_PARTS="' + (forge_root / 'Sources/LavaForgeCore/Resources/parts.json') + '"'] + cms_third_party_args,
    include_directories: [forge_physics_inc, cms_inc],
    dependencies: [forge_simulation_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ), timeout: 300)
endif
