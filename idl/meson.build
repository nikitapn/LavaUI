# NPRPC, for whatever speaks one of the interfaces here: the compositor, the
# file index and LavaForge's engine. The C++ peers of the IDL are made by
# scripts/gen_stubs.sh, into the trees that use them.
#
# Detected rather than required, the same way `Package.swift` treats it: a
# clone without it still builds, and loses what speaks it.
#
# Found by path rather than pkg-config: nprpc does not install a .pc the
# build can use, and the Swift package's one is ${pcfiledir}-relative.
# Search order matches scripts/lib/lava.sh and Package.swift:
#   -Dnprpc_root=…, then third-party/nprpc, then ../nprpc, then libnprpc
#   on the default linker path (a cmake --install).
#
# .build_relwith_debinfo is the one build: scripts/build-nprpc.sh configures
# it with every transport, and nprpc_swift's Package.swift links the same
# directory, so the compositor and every Swift client load one libnprpc.
nprpc_opt = get_option('nprpc_root')
nprpc_candidates = []
if nprpc_opt != ''
  nprpc_candidates += nprpc_opt
endif
nprpc_candidates += meson.project_source_root() / 'third-party/nprpc'
nprpc_candidates += meson.project_source_root() / '../nprpc'

fs = import('fs')
nprpc_root = ''
foreach c : nprpc_candidates
  if nprpc_root == '' and fs.exists(c / 'include/nprpc/nprpc.hpp')
    nprpc_root = c
  endif
endforeach

nprpc_dep = dependency('', required: false)
cpp = meson.get_compiler('cpp')

if nprpc_root != ''
  nprpc_lib_dirs = []
  foreach d : [
    nprpc_root / '.build_relwith_debinfo',
    nprpc_root / 'lib',
    nprpc_root / 'lib64',
    nprpc_root / 'lib/x86_64-linux-gnu',
    nprpc_root / 'lib/aarch64-linux-gnu',
  ]
    if fs.exists(d)
      nprpc_lib_dirs += d
    endif
  endforeach
  nprpc_lib = cpp.find_library('nprpc', dirs: nprpc_lib_dirs, required: false)
  if nprpc_lib.found()
    nprpc_rpath = nprpc_root
    foreach d : nprpc_lib_dirs
      if fs.exists(d / 'libnprpc.so') or fs.exists(d / 'libnprpc.so.1')
        nprpc_rpath = d
        break
      endif
    endforeach
    nprpc_dep = declare_dependency(
      dependencies: [nprpc_lib],
      # `-isystem` rather than `include_directories()` for two reasons: nprpc
      # often lives outside this source tree, and meson refuses to form an
      # absolute include path to anywhere it does not own; and system headers
      # are exempt from our warning level, which is at 3 and would otherwise
      # report another project's headers at us on every build.
      compile_args: ['-DLAVA_HAVE_NPRPC', '-isystem' + nprpc_root / 'include'],
      # In-tree builds put libnprpc.so next to the CMake cache, which is not
      # on the loader's search list. A cmake --install to /usr/local does not
      # need this, but an extra rpath is harmless.
      link_args: ['-Wl,-rpath,' + nprpc_rpath],
    )
    message('nprpc: found (at ' + nprpc_root + ')')
  else
    warning('nprpc: ' + nprpc_root \
      + ' has no libnprpc.so — run scripts/build-nprpc.sh')
  endif
else
  nprpc_lib = cpp.find_library('nprpc', required: false)
  if nprpc_lib.found()
    nprpc_dep = declare_dependency(
      dependencies: [nprpc_lib],
      compile_args: ['-DLAVA_HAVE_NPRPC'],
    )
    message('nprpc: found (system libnprpc)')
  else
    message('nprpc: not found (scripts/fetch-nprpc.sh)')
  endif
endif
