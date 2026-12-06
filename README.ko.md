# 라이트리티

[English](README.md) · [따라해보는 라이트리티 기본 문법](docs/language.ko.md)

라이트리티는 정적 타입 언어입니다. 이 저장소에는 Windows x64용 컴파일러가 들어 있습니다.

## 기본출력 해보기

`bin` 옆에 `practice` 폴더를 만들고 다음 코드를 `practice\main.lits`에 UTF-8로 저장합니다.

```text
entry fn main() -> i32
    io.println("Hello, World!");
main end
```

`bin`이 있는 폴더에서 PowerShell을 엽니다.

```powershell
.\bin\litrity.exe check .\practice\main.lits
.\bin\litrity.exe run .\practice\main.lits
```

검사를 통과하면 `check`는 아무 메시지 없이 끝납니다. `run`은 `Hello, World!`를 출력합니다.
`main end`에 도달하면 종료 코드는 0이므로 마지막 `return 0;`은 생략할 수 있습니다.

## 프로젝트로 빌드하기

`main.lits` 옆에 `practice.litsproj`를 만듭니다.

```toml
[project]
name = "practice"
kind = "executable"
entry = "main"
source_root = "."

[build]
target = "vm"
configuration = "release"
```

```powershell
.\bin\litrity.exe build .\practice\practice.litsproj
.\bin\litrity.exe run .\practice\practice.litsproj
```

빌드 결과는 `practice\build\release\practice.litb`입니다. 소스를 수정하면 다시 빌드합니다.

`.exe`를 만들 때는 `target = "native"`로 바꾸고 CMake, Ninja, C++23 컴파일러가 있는 셸에서 빌드합니다.
`bin`, `lib`, `share`는 같은 폴더에 둡니다. C/C++ 헤더를 가져올 때는 Clang도 필요합니다. [프로젝트 설정과 C/C++ 연동(영문)](share/litrity/core/docs/PROJECTS.md)

## 써드파티 데이터 고지

[Unicode](share/litrity/notices/unicode-license.txt) · [IANA 시간대 데이터](share/litrity/notices/tzdata.txt)
