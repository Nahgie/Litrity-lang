# Build Litrity from source

Start in the repository root, alongside `CMakeLists.txt`. The compiler, VM,
runtime and Unicode tables build from the checked-in sources. Choose
[CMake and Ninja](#cmake-and-ninja) for a development build or
[direct compilation](#direct-compilation) if you have only a hosted C++23 toolchain.

## CMake and Ninja

Use CMake 3.28 or newer, Ninja and a compiler with the
[required C++23 library features](#compiler-requirements). On Windows with MSVC,
open the x64 Native Tools Command Prompt or an x64 Developer PowerShell.

```sh
cmake -S . -B .build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .build-release --target litrity
```

The second command produces the CLI in `.build-release/` as `litrity`
(`litrity.exe` on Windows). Keep the output directory
distinct from `Build/`, which contains the native preparation sources. On a
case-insensitive filesystem, `build/` and `Build/` name the same directory.

## Portable compiler bundle

After the CMake build, run this command from the repository root.

```sh
cmake --install .build-release --component compiler --prefix .build-release/portable
```

The resulting `portable/` directory contains the CLI in `bin/`. Keep the
`bin/`, `lib/` and `share/`
directories together so native project builds can find the compiler archives,
build scripts and runtime sources. The data notices are under `share/litrity/notices/`.

## Direct compilation

The response files list every translation unit for each executable, including
its entry point. From the repository root in an MSVC **Developer Command Prompt**
(`cmd.exe`), build the Release CLI with the following commands.

```bat
mkdir build-direct
cl /nologo /std:c++23preview /permissive- /EHsc /MT /utf-8 /fp:strict /O2 /DNDEBUG ^
   /D_ITERATOR_DEBUG_LEVEL=0 /D_MSVC_STL_HARDENING=1 /D_CRT_SECURE_NO_WARNINGS ^
   /I. @sources/cli.rsp /Fobuild-direct/ /Febuild-direct/litrity.exe ^
   /link /MANIFEST:EMBED /MANIFESTINPUT:cmake/LongPaths.manifest
```

This produces `build-direct\litrity.exe`. To try it, save the
[example program](../README.md#run-a-program) as `main.lits` in the repository
root and run `build-direct\litrity.exe run main.lits`. Expect `Hello, Litrity!`.

### Source lists by executable

For a different executable, substitute its response file and give the
executable its own output name. With a compiler that takes individual sources,
combine [the shared source list](../sources/common.txt) with one target list.

| Executable | Complete response file | Target list to add to `common.txt` |
| --- | --- | --- |
| Command-line compiler and VM | [cli.rsp](../sources/cli.rsp) | [cli.txt](../sources/cli.txt) |
| Native preparation tool | [native-build.rsp](../sources/native-build.rsp) | [native-build.txt](../sources/native-build.txt) |

Paths in all lists are relative to the repository root. Add the root to the
include path and link the objects with the C++ compiler and its thread and
runtime libraries. Give objects unique names when source basenames coincide.
The response files include wrappers for duplicate basenames and the three
Unicode components. The native preparation tool runs the file-processing stages
of a native build.

## Compiler requirements

Use a hosted C++23 compiler and standard library. Enable UTF-8 source input and
strict floating-point behavior, and disable fast math. CMake checks the selected
toolchain during configuration. For a direct build, select equivalent compiler
settings and check the following facilities.

| Area | Required facilities |
| --- | --- |
| Standard library | `std::expected`, `std::mdspan`, ostream overloads of `std::print` and `std::println`, and array allocation through `std::pmr::polymorphic_allocator` |
| Flat containers | `std::flat_map`, `std::flat_multimap`, `std::flat_set` and `std::flat_multiset` with PMR storage and `extract` / `replace` |
| Concurrency | Standard threads, atomics and hardware interference sizes |
| Numeric representation | 8-bit bytes, exact-width integers, IEEE binary32 and binary64, and floating-point environment control |

### MSVC settings and paths

The direct example uses `/std:c++23preview`, the C++23 switch for the example
toolchain. Use its equivalent with another compiler. Keep
`_ITERATOR_DEBUG_LEVEL=0`, `_MSVC_STL_HARDENING=1` and the runtime-library
selection consistent across translation units, including Debug. The supplied
build uses the static release CRT (`/MT`). `_CRT_SECURE_NO_WARNINGS` suppresses
SDK warnings for the ISO functions `getenv` and `tmpfile`.

The MSVC command embeds the long-path manifest, as does the CMake build on
MSVC. This allows paths longer than 259 characters on Windows systems configured
for them. If an external compiler reports `C1083` for an existing generated
header, try compiling the generated bundle from a shorter path.

### 32-bit x86 builds

For direct GCC builds, enable `-mstackrealign` for the runtime and generated
code. GCC 16 can otherwise emit an aligned SIMD load from an underaligned
stack slot. CMake probes and applies the flag on 32-bit GNU targets. The tested
SSE2 profile also uses `-msse2` and `-mfpmath=sse` for per-operation binary32
and binary64 evaluation.

On Linux i386, use a standard library whose directory iterators handle 64-bit
inode numbers if the project volume uses them. A 32-bit directory reader can
return `EOVERFLOW` even when the source file opens normally. To run the
filesystem probe on that volume during a native CMake build, place the build
directory there. [Filesystem probe](../cmake/probes/FilesystemAllocationProbe.cpp)
