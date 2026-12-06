# Litrity Compiler

[한국어](README.ko.md)

This repository builds `litrity`, the standalone command-line compiler for the
Litrity language. It runs `.lits` source and `.litb` bytecode on its portable
virtual machine (VM) and builds native applications and libraries through C++23
source generation. Litrity is statically typed. Version 1.0 is under development.

## Build the CLI

Open a shell configured for your C++23 compiler and standard library. On Windows
with MSVC, use an x64 developer shell. With CMake 3.28 or newer and Ninja
available, run these commands from the repository root.

```sh
cmake -S . -B .build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .build-release --target litrity
```

The CLI is in `.build-release/` as `litrity` (`litrity.exe` on Windows).
[Compiler requirements](docs/BUILDING.md#compiler-requirements) · [Portable compiler bundle](docs/BUILDING.md#portable-compiler-bundle)

### Direct compilation

To build with just a C++23 toolchain, use the supplied source lists. They include
the runtime and Unicode tables. [Direct build instructions and MSVC command](docs/BUILDING.md#direct-compilation)

## Run a program

Save this program as `main.lits` in the repository root using UTF-8.

```text
entry fn main() -> i32
    if !io.println("Hello, Litrity!")
        return 1;
    if end
    return 0;
main end
```

**Windows PowerShell**

```powershell
.\.build-release\litrity.exe check main.lits
.\.build-release\litrity.exe run main.lits
```

**Linux or macOS shell**

```sh
./.build-release/litrity check main.lits
./.build-release/litrity run main.lits
```

`check` exits with code `0` when the program passes. `run` prints the line below.
The entry function exits with code `0` if it reaches `main end`, so its final
`return 0;` is optional. The early `return 1;` reports a write failure.

```text
Hello, Litrity!
```

The CLI can run ordinary source or bytecode on its own. To try the VM's
quickened execution mode with this example, use `run --vm-tier=quickened main.lits`.

## Build a project

From the directory containing `MyApp.litsproj`, run the commands below. Use
the path to your CLI if `litrity` is outside your PATH.

```sh
litrity build MyApp.litsproj
litrity run MyApp.litsproj
```

`build` prints the path to the VM or native artifact selected by the manifest.
`run` executes that build. If the artifact is missing or stale, `run` reports
`LTR3210` and prints the command to rebuild it. [Example project and manifest](docs/PROJECTS.md)

### Call native code with the ordinary build

Import a C or C++ header with `native include`. The build uses Clang to read
the declarations and your C++ toolchain to compile and link the application.
[Example header and Litrity call](docs/PROJECTS.md#import-a-header)

## Third-party notices

[Unicode](licenses/unicode.txt) · [IANA time-zone data](licenses/tzdata.txt)
