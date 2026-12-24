# LavaForge's runtime in C++: the model everybody shares and the simulation
# (docs/forge-cpp-rewrite.md). Nothing here draws, opens a window or needs Swift.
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

forge_model_dep = declare_dependency(
  include_directories: include_directories('include'),
  compile_args: ['-isystem', forge_root / 'third-party/hlslpp/include'],
)

forge_gtest_dep = dependency('gtest', main: true, required: false)
if forge_gtest_dep.found()
  test('forge_math_tests', executable(
    'forge_math_tests', 'tests/test_math.cpp',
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
  'simulation/checkpoint.cpp', 'simulation/flow.cpp', 'simulation/ground.cpp', 'simulation/lakes.cpp', 'simulation/loose.cpp',
  'simulation/players.cpp', 'simulation/power.cpp', 'simulation/parts.cpp', 'simulation/scene.cpp',
  'simulation/simulation.cpp', 'simulation/water.cpp',
  cpp_args: ['-isystem', forge_root / 'third-party/entt/src', '-isystem', forge_root / 'third-party/glaze/include'],
  include_directories: forge_physics_inc,
  link_with: forge_physics_lib,
  dependencies: [forge_model_dep, stvm_dep, cms_dep],
  override_options: ['warning_level=3'],
)
forge_simulation_dep = declare_dependency(link_with: forge_simulation_lib, dependencies: forge_model_dep)

if forge_gtest_dep.found()
  test('forge_simulation_tests', executable(
    'forge_simulation_tests', 'tests/test_lakes.cpp', 'tests/test_players.cpp', 'tests/test_power.cpp',
    'tests/test_scene.cpp', 'tests/test_world.cpp',
    # To bake small planets.
    cpp_args: ['-DFORGE_EXAMPLES="' + (forge_root / 'Examples') + '"',
               '-DFORGE_PARTS="' + (forge_root / 'Sources/LavaForgeCore/Resources/parts.json') + '"'] + cms_third_party_args,
    include_directories: cms_inc,
    dependencies: [forge_simulation_dep, forge_gtest_dep],
    override_options: ['warning_level=3'],
  ), timeout: 300)
endif
