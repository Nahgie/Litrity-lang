# Build a Litrity project

A `.litsproj` manifest tells the CLI which sources to build and whether to
produce VM bytecode or native code. This example starts on the VM.

Create a directory for your application. Inside it, save the
[quick-start program](../README.md#run-a-program) as `src/main.lits` and the
manifest below as `MyApp.litsproj`.

```text
MyApp.litsproj
src/
  main.lits
```

## Choose a target

Paths in the manifest are relative to the directory that contains it.

```toml
[project]
name = "MyApp"
kind = "executable"
entry = "main"
source_root = "src"

[build]
target = "vm"
configuration = "release"
output_dir = "build"

[build.release]
optimize = true
debug_info = true
```

| Setting | Choices |
| --- | --- |
| `project.kind` | `executable` or `library`. Libraries have no entry function. |
| `build.target` | `vm` produces bytecode. `native` generates a C++23 source bundle and compiles it. |
| `build.configuration` | `debug` uses fixed defaults. `release` accepts `optimize` and `debug_info`. |

The manifest accepts the project, build and release settings shown above. Select
the C++ compiler in your toolchain shell. Libraries use static output by default.

## Build and run

Run these commands in the directory containing `MyApp.litsproj`. If the CLI
is outside your PATH, replace `litrity` with its path.

```sh
litrity build MyApp.litsproj
litrity run MyApp.litsproj
```

`build` prints the path to `build/release/MyApp.litb`. With the quick-start
source, `run` prints `Hello, Litrity!` and exits with code `0`. To pass program
arguments, put them after `--`. If `run` reports `LTR3210`, run the build
command in the diagnostic and try again.

| What you want to do | What you need |
| --- | --- |
| Run ordinary `.lits` source or `.litb` bytecode | The Litrity CLI |
| Build a native project | The CMake-built CLI or complete portable bundle, CMake, Ninja and a C++23 toolchain. Add Clang for native header imports. |
| Run a built native project with `litrity run` | The CLI and CMake. The program receives the arguments after `--` and inherits the caller's streams and working directory. |
| Launch the finished native executable directly | The application and its runtime dependencies |

## Import a header

To call a C++ function from the same project, change `target` to `"native"`
in the manifest's `[build]` section. Make Clang available in your toolchain
shell, then save this header as `native_src/math/answer.h` beside the source tree.

```cpp
#pragma once

inline int answer()
{
    return 42;
}
```

Replace `src/main.lits` with the following program.

```text
native include "math/answer.h" using math_api;

entry fn main() -> i32
    return math_api.answer();
main end
```

Run `litrity build MyApp.litsproj`, then `litrity run MyApp.litsproj`. This
time the program returns the header function's value as exit code `42`.

Clang reads the header declarations. The build generates adapters, compiles the
native sources and links the selected libraries. A compatible Clang toolchain
can also serve as the C++ compiler. All native source files, including `.c`
files, use the selected C++23 or compatible newer mode. Actual `extern "C"`
declarations retain C linkage.

An import without an alias exposes the functions under `native`, for example
`native.answer()`. Use distinct aliases for headers with colliding function
names and nested relative paths for headers with the same basename.

Native imports accept supported scalar and void types and scalar `T&` or
`const T&` parameters. Wrap raw pointers, classes, templates or callback-based
interfaces in a function with supported types. Calls run synchronously on the
current task thread, including parallel workers. The integrator owns thread
safety and the lifetime of references retained by external code.

## Link prebuilt libraries

The build searches the following optional directories recursively. Their paths
are relative to the project that declares the import.

| Directory | Contents |
| --- | --- |
| `native_src/` | Headers and C/C++ implementation files. Header-only code can live here. |
| `native_lib/` | Vendor headers and matching static or shared libraries, including nested SDK directories. |

On Windows, supply the import `.lib` and runtime `.dll` for a shared library.
On Linux, supply the matching `.a` or `.so`, including versioned library links
where applicable. The build stages discovered shared runtime files beside the
application and probes. Match the OS, architecture, compiler ABI and runtime.
Windows and Linux are the current native integration validation priorities.

When discovery finds competing static or shared libraries, select the exact
file or a logical library name in the import.

```text
native include "vendor.h": "native_lib/vendor/lib/vendor.a";
```

## Use a Litrity library from C++

For a static native library, set `kind = "library"` in `[project]` and
`target = "native"` in `[build]`. Library source has no entry function.
Root-global `global fn` declarations and supported global static methods define
the C++ interface. The generated header preserves module and static-owner
namespaces under `exports`, mapping `main::answer` to `exports::main::answer`.
Local functions and functions from dependency libraries stay private.

Use the generated library's `Object` and check each returned `Status`.
The generated header and bundle README describe ownership and failure handling.
The build diagnoses unsupported public types, reserved C++ names and colliding
mapped signatures. Consumers compile against the generated C++23 source interface.

## Build tools and generated sources

Keep `bin/`, `lib/litrity/` and `share/litrity/` in the compiler bundle.
The build reuses compatible compiler archives or builds and
caches compatible tools from the bundled sources. Diagnostics identify a
missing or incompatible tool and give the build-log path.

Use `LITRITY_CMAKE` to select a particular CMake executable. Its path must use
the shell-safe ASCII characters accepted by the launcher. Project paths use
UTF-8 JSON. Automatic-build paths cannot contain semicolons because CMake treats
them as list separators.

To integrate with an existing CMake build, configure this repository with
`-DLITRITY_PROJECT=/absolute/path/MyApp.litsproj`, then build `litrity_project`
or `litrity_project-run`. A parent project can add this repository and call
`litrity_add_project(NAME App PROJECT /path/MyApp.litsproj)`. These workflows
expose `LITRITY_NATIVE_INSPECTOR` and normal CMake toolchain settings.

The generated C++ bundle can also be compiled independently with its
`sources.txt` and `build-settings.json`. The CLI's build launcher and compiled
program runner invoke CMake through `std::system`. The compiler and runtime
libraries stay inside the current process.
