# 라이트리티 컴파일러

[English](README.md)

이 저장소에서 라이트리티의 독립 명령행 컴파일러 `litrity`를 빌드할 수 있습니다.
컴파일러에 포함된 가상 머신(VM)은 `.lits` 소스와 `.litb` 바이트코드를 실행합니다.
프로젝트를 표준 C++23 소스로 변환해 네이티브 실행 파일이나 라이브러리를 빌드할 수도
있습니다. 라이트리티는 정적 타입 언어이며 현재 1.0을 개발 중입니다.

## CLI 빌드

C++23 컴파일러와 표준 라이브러리를 사용할 수 있는 셸을 엽니다. Windows에서 MSVC를
쓴다면 x64 개발자 PowerShell을 사용합니다. CMake 3.28 이상과 Ninja를 준비한 뒤
`CMakeLists.txt`가 있는 저장소 루트에서 다음 명령을 실행합니다.

```sh
cmake -S . -B .build-release -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build .build-release --target litrity
```

실행 파일은 `.build-release/`의 `litrity`입니다. Windows에서는 이름이
`litrity.exe`입니다. [컴파일러 요구 사항(영문)](docs/BUILDING.md#compiler-requirements) · [컴파일러 번들 구성(영문)](docs/BUILDING.md#portable-compiler-bundle)

### CMake 없이 직접 컴파일

C++23 도구만으로 빌드하려면 저장소에 포함된 소스 목록을 사용합니다. 런타임과
Unicode 테이블도 목록에 들어 있습니다. [직접 빌드 절차와 MSVC 명령(영문)](docs/BUILDING.md#direct-compilation)

## 첫 프로그램 실행

저장소 루트에 `main.lits`를 만들고 아래 내용을 UTF-8로 저장합니다.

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

**Linux 또는 macOS 셸**

```sh
./.build-release/litrity check main.lits
./.build-release/litrity run main.lits
```

`check`는 소스 검사를 통과하면 종료 코드 `0`을 반환합니다. `run`은 아래 한 줄을
출력합니다. 진입 함수의 마지막 `return 0;`을 생략해도 실행이 `main end`에 도달하면
종료 코드는 `0`입니다. 출력에 실패하면 `return 1;`에서 종료 코드 `1`로 끝납니다.

```text
Hello, Litrity!
```

빌드된 CLI만 있으면 일반 소스와 바이트코드를 VM에서 실행할 수 있습니다.
같은 예제를 VM의 quickened 모드로 실행하려면 `run --vm-tier=quickened main.lits`를 사용합니다.

## 프로젝트 빌드와 실행

`MyApp.litsproj`가 있는 디렉터리에서 다음 명령을 실행합니다. `litrity`가 PATH에
없으면 실행 파일 경로를 지정합니다.

```sh
litrity build MyApp.litsproj
litrity run MyApp.litsproj
```

`build`는 프로젝트 설정에 따라 VM 또는 네이티브 결과물의 경로를 출력합니다.
`run`은 그 결과물을 실행합니다. 결과물이 없거나 최신 상태가 아니면 `LTR3210`과
다시 빌드할 명령이 표시됩니다. [프로젝트 예제와 설정 파일(영문)](docs/PROJECTS.md)

### C 또는 C++ 함수 호출

`native include`로 C 또는 C++ 헤더를 가져옵니다. 빌드할 때 Clang이 헤더의 선언을 읽고
선택한 C++ 도구로 프로그램을 컴파일하고 링크합니다. [헤더와 호출 예제(영문)](docs/PROJECTS.md#import-a-header)

## 써드파티 데이터 고지

[Unicode](licenses/unicode.txt) · [IANA 시간대 데이터](licenses/tzdata.txt)
