#
# Henge accelerator: an ARM64->ARM64 dynamic binary translator in user space.
#
# Three targets, and the split is not cosmetic:
#
#   henge-engine  the vendored engine (engine/), compiled with its own c_args and
#                 include paths so that none of its Darwin shims or its own
#                 cpu.h/machine.h leak into QEMU's compile units.
#   henge-mmu     engine/core/mmu.c alone, because it must be built with
#                 -mgeneral-regs-only: hv_tlb_refill runs while the guest's
#                 SIMD registers are live, so the compiler must not touch them.
#   henge_ss      the QEMU-side files, compiled as part of the target.
#
# The two static libraries only exist when this host can actually run the
# accelerator (host_arch == aarch64, which is also what gates CONFIG_HENGE).
# Declaring them unconditionally would try to assemble enter_elf.S on x86_64
# builds, where nothing would ever link against it.
#

henge_ss = ss.source_set()

if 'CONFIG_HENGE' in accelerators
  henge_engine_dir = meson.current_source_dir() / 'engine'

  # The engine was written against Darwin and is ported with shim headers
  # (engine/compat).  -include forces the POSIX shim in front of every file that
  # needs it; engine/compat is also on the include path because machine.h spells
  # <TargetConditionals.h> with angle brackets.
  henge_engine_args = [
    '-include', henge_engine_dir / 'compat' / 'hv_posix_compat.h',
    '-D_GNU_SOURCE',
  ]

  henge_engine_inc = include_directories(
    'engine/core',
    'engine/host',
    'engine/compat',
    'engine/devices',
  )

  # mmu.c is deliberately not in this list; it gets its own library below.
  henge_engine_lib = static_library('henge-engine',
    files(
      'engine/core/classify.c',
      'engine/core/dispatch.c',
      'engine/core/exception.c',
      'engine/core/machine.c',
      'engine/core/memop.c',
      'engine/core/operands.c',
      'engine/core/sysreg.c',
      'engine/core/translate.c',
      # 复原基线、未接管：见 engine/devices/gicv3.c 头部注释
      'engine/devices/gicv3.c',
      'engine/host/jit_region_linux.c',
      'engine/compat/plat_linux.c',
      'henge-engine.c',
    ),
    include_directories: henge_engine_inc,
    c_args: henge_engine_args,
    # Built only when a binary actually links the accelerator: `accelerators`
    # is a host-level list, so an aarch64 host building a different guest
    # (ia64/x86) would otherwise compile the whole engine for nothing.
    build_by_default: false,
  )

  henge_mmu_lib = static_library('henge-mmu',
    files('engine/core/mmu.c'),
    include_directories: henge_engine_inc,
    c_args: henge_engine_args + ['-mgeneral-regs-only'],
    build_by_default: false,
  )

  # sourceset.add() takes files, generated files and Dependency objects, not
  # build targets, so the two libraries are wrapped.  (Same reason
  # hw/meson.build adds libslirp as a declare_dependency.)
  # enter_elf.S gets its own library because it must NOT be given
  # henge_engine_args: -include hv_posix_compat.h drags <fcntl.h> and friends
  # into a .S file, and the assembler reads them as mnemonics ("unknown
  # mnemonic `typedef'").  Anything added to that library's c_args will hit the
  # assembler, so keep it empty.
  henge_asm_lib = static_library('henge-asm',
    files('engine/host/enter_elf.S'),
    build_by_default: false,
  )

  henge_ss.add(declare_dependency(
    link_with: [henge_engine_lib, henge_mmu_lib, henge_asm_lib],
    # engine/core/memop.c does 16-byte compare-and-swap (the exclusive monitor's
    # STXP/CASP path works on register pairs), which is __atomic_*_16 --
    # a libatomic call on aarch64, not an inline ldxp/stxp sequence, because
    # 16-byte atomics are not lock-free at every -march.  QEMU itself never
    # needs libatomic, so nothing else in the tree pulls it in.
    dependencies: cc.find_library('atomic'),
  ))
endif

henge_ss.add(files(
  'henge-accel.c',
  'henge-accel-ops.c',
  'henge-cpu.c',
))

# specific_ss, not system_ss: henge-cpu.c/henge-accel-ops.c include target/arm
# headers, and CONFIG_HENGE is a per-target switch (accelerator_targets maps it
# to aarch64-softmmu only).  system_ss sources are compiled once into libsystem
# with config-host and CONFIG_* poisoned, which is exactly what this avoids.
specific_ss.add_all(when: 'CONFIG_HENGE', if_true: henge_ss)

# The stubs must live here too, NOT in accel/stubs (which feeds libqemuutil).
# libqemuutil.a is a plain archive on the link line, while libqemu-<target>.a is
# pulled in with --whole-archive; if both define henge_accel_machine() the stub
# member is extracted first and the real definition then collides with it.
# Keeping the stub in specific_ss with if_false means exactly one of the two
# goes into the target archive.  Same shape as target/arm/meson.build's
# CONFIG_KVM if_false kvm-stub.c.
specific_ss.add(when: 'CONFIG_HENGE', if_false: files('henge-stub.c'))
