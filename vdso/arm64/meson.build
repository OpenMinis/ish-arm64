# ARM64 VDSO Build Configuration
#
# The VDSO gets inserted into the address space of emulated processes, so it
# needs to be compiled as an aarch64 ELF shared library. This requires a cross
# compiler and linker.
#
# On macOS, you need an aarch64 cross-compiler toolchain.
# On Linux, you can use the native compiler if running on arm64, or a cross compiler.

# Try to find an aarch64 compiler. There is no doing without: a guest's C library
# reads the vdso at start, and one that is empty makes every program crash there.
# In a cross build it is the `clang` of the cross file.
clang = find_program('/usr/local/opt/llvm/bin/clang', '/opt/homebrew/opt/llvm/bin/clang', '/opt/local/bin/clang', 'clang')

# Check if the compiler supports aarch64 target
check_cc = find_program('./check-cc-arm64.sh', required: false)
if check_cc.found()
    result = run_command(check_cc, clang, check: false)
    if result.returncode() != 0
        message('ARM64 VDSO: Cross-compiler check failed')
        message(result.stdout() + result.stderr())
    endif
endif

vdso_compiler = [clang, '-target', 'aarch64-linux-gnu', '-fuse-ld=lld']

vdso = custom_target('vdso-arm64',
    input: ['vdso.S', 'vdso.c', 'vdso.lds'],
    output: 'libvdso.so.elf',
    command: vdso_compiler + [
        '-o', '@OUTPUT@', '@INPUT0@', '@INPUT1@',
        '-nostdlib', '-Wl,-T,@INPUT2@', '-Wl,--hash-style,sysv',
        '-shared', '-fPIC', '-ffreestanding'
    ] + get_option('vdso_c_args').split())
