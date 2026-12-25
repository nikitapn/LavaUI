gtest_dep = dependency('gtest', required: false)
gmock_dep = dependency('gmock', required: false)
vulkan_dep = dependency('vulkan', required: false)

if vulkan_dep.found()
  zstd_dep = dependency('libzstd')
  xxhash_dep = dependency('libxxhash', version: '>=0.8.0')
  # Root meson.build sets `subproject_dir: 'third-party'` for wlroots.wrap,
  # so pass header-only submodules under third-party/ via -isystem rather
  # than include_directories() to avoid Meson's subproject sandbox violation.
  cms_third_party = meson.project_source_root() / 'third-party'
  cms_third_party_args = [
    '-isystem', cms_third_party / 'unordered_dense/include',
    '-isystem', cms_third_party / 'vma/include',
    '-isystem', cms_third_party / 'hlslpp/include',
    '-isystem', cms_third_party / 'tracy/public',
    '-isystem', cms_third_party / 'taskflow',
    '-isystem', cms_third_party / 'glaze/include',
  ]
  # Its zones, where canvas brings the one Tracy client that they go to.
  if is_variable('tracy_defines')
    cms_third_party_args += tracy_defines
  endif
  cms_inc = include_directories(
    '.',
    'include',
  )

  cms_sources = [
    'lava_forge_cms.cpp',
    'voxel/cms/brick_cut.cpp',
    'voxel/cms/brick_mesh.cpp',
    'voxel/cms/loops.cpp',
    'voxel/cms/field.cpp',
    'voxel/cms/field_sources.cpp',
    'voxel/cms/procedural.cpp',
    'voxel/cms/planet_asset.cpp',
    'voxel/cms/field_io.cpp',
    'voxel/cms/snapshot.cpp',
    'voxel/cms/page_cache.cpp',
    'voxel/cms/erosion.cpp',
    'voxel/cms/erosion_tile.cpp',
    'voxel/cms/erosion_refine.cpp',
    'voxel/cms/gpu_erosion.cpp',
    'voxel/cms/compute_device.cpp',
    'voxel/cms/gpu_brick_mesh.cpp',
    'voxel/cms/stamp.cpp',
    'voxel/cms/biome.cpp',
    'voxel/cms/water_map.cpp',
    'voxel/cms/rivers.cpp',
    'voxel/cms/live_rivers.cpp',
    'voxel/cms/water_pages.cpp',
    'voxel/cms/water_basins.cpp',
    'voxel/cms/surface_flow.cpp',
    'voxel/cms/volume_flow.cpp',
    'voxel/cms/volume_surface.cpp',
    'voxel/cms/gpu_volume_flow.cpp',
    'voxel/cms/solids.cpp',
    'voxel/cms/layered_flow.cpp',
    'voxel/cms/water_tiles.cpp',
    'voxel/cms/water_view.cpp',
    'voxel/cms/gpu_layered_flow.cpp',
    'voxel/cms/gpu_mpm_splash.cpp',
    'voxel/cms/hybrid_water.cpp',
    'voxel/cms/pipe_network.cpp',
    'voxel/cms/gpu_buffer.cpp',
    'voxel/cms/parallel.cpp',
    # The renderer's copy, for the tests and tools (CLavaVma in SwiftPM).
    '../CLavaVma/vma_impl.cpp',
  ]

  # The Forge runtime (forge/) links it, and the tests and tools here.
  cms_lib = static_library(
    'forge_cms', cms_sources,
    cpp_args: cms_third_party_args,
    include_directories: cms_inc,
    dependencies: [vulkan_dep, zstd_dep, xxhash_dep, dependency('threads')],
    override_options: ['optimization=2'],
  )
  cms_dep = declare_dependency(
    link_with: cms_lib,
    include_directories: include_directories('include'),
    dependencies: [vulkan_dep, zstd_dep, xxhash_dep, dependency('threads')],
  )
endif

if vulkan_dep.found() and gtest_dep.found() and gmock_dep.found()
  cms_test_exe = executable(
    'cms_tests',
    [
      'tests/test_main.cpp',
      'tests/headless_gpu.cpp',
      'tests/test_cms.cpp',
      'tests/test_procedural.cpp',
      'tests/test_planet_asset.cpp',
      'tests/test_gpu_brick_mesh.cpp',
      'tests/test_stamp.cpp',
      'tests/test_streaming.cpp',
      'tests/test_commit.cpp',
      'tests/test_erosion.cpp',
      'tests/test_erosion_tile.cpp',
      'tests/test_erosion_refine.cpp',
      'tests/test_gullies.cpp',
      'tests/test_dual_contour.cpp',
      'tests/test_biome.cpp',
      'tests/test_water_map.cpp',
      'tests/test_rivers.cpp',
      'tests/test_live_rivers.cpp',
      'tests/test_surface_flow.cpp',
      'tests/test_volume_flow.cpp',
      'tests/test_volume_surface.cpp',
      'tests/test_volume_exchange.cpp',
      'tests/test_volume_gpu.cpp',
      'tests/test_volume_levels.cpp',
      'tests/test_layered_flow.cpp',
      'tests/test_solids.cpp',
      'tests/test_mpm_splash.cpp',
      'tests/test_hybrid_water.cpp',
      'tests/test_pipe_network.cpp',
      'tests/test_collision_mesh.cpp',
    ],
    link_with: cms_lib,
    cpp_args: cms_third_party_args + ['-DFORGE_RECIPE_DIR="' + (meson.project_source_root() / 'Examples/ForgeProcedural') + '"'],
    include_directories: cms_inc,
    dependencies: [vulkan_dep, zstd_dep, xxhash_dep, gtest_dep, gmock_dep, dependency('threads')],
    override_options: ['optimization=2'],
  )

  # The renderer's part that needs no GPU: simpler models for far away.
  test('forge_render_tests', executable(
    'forge_render_tests',
    '../CLavaForgeRender/tests/test_simplify.cpp',
    '../CLavaForgeRender/simplify.cpp',
    '../CLavaForgeRender/tests/meshoptimizer.cpp',
    include_directories: include_directories('../CLavaForgeRender/include'),
    cpp_args: ['-isystem', cms_third_party / 'meshoptimizer/src'],
    dependencies: [dependency('gtest', main: true), dependency('threads')],
    override_options: ['optimization=2'],
  ))

  executable(
    'cms_descent',
    'tests/bench_descent.cpp',
    link_with: cms_lib,
    include_directories: cms_inc,
    cpp_args: cms_third_party_args,
    dependencies: [vulkan_dep, zstd_dep, xxhash_dep, dependency('threads')],
    override_options: ['optimization=2'],
    build_by_default: false,
  )

  executable(
    'planet_bake',
    'tools/planet_bake.cpp',
    link_with: cms_lib,
    include_directories: cms_inc,
    cpp_args: cms_third_party_args,
    dependencies: [vulkan_dep, zstd_dep, xxhash_dep, dependency('threads')],
    override_options: ['optimization=2'],
    build_by_default: false,
  )

  # The LOD and terrain cases bake 128^3 and 256^3 fields; allow extra time.
  test('cms_tests', cms_test_exe, timeout: 300)
endif
