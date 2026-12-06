# 따라해보는 라이트리티 기본 문법

[처음 실행하기](../README.ko.md) · [English](language.md)

예제는 `practice\main.lits`에 저장하고, `bin`이 있는 폴더에서 실행합니다.

```powershell
.\bin\litrity.exe run .\practice\main.lits
```

## 서가와 책 제목 출력하기

```text
const Shelf:string = "B-2";

entry fn main() -> i32
    local title:string = "별자리 지도";
    io.println("[{}] {}", Shelf, title);
main end
```

`const`는 상수를, `local`은 지역 변수를 선언합니다. 두 값이 `{}`에 차례로 들어가 `[B-2] 별자리 지도`가 출력됩니다.

## 책 목록 읽기

```text
entry fn main() -> i32
    local titles:string[] = ["별자리 지도", "새 관찰 노트", "나무 도감"];
    foreach title in titles
        io.println("{}", title);
    foreach end
main end
```

`string[]`는 문자열 배열입니다. `foreach`는 책 제목을 앞에서부터 하나씩 읽습니다. 세 제목이 한 줄씩 출력됩니다.

인덱스가 필요하면 `foreach` 블록을 다음 `for` 문으로 바꿉니다. 첫 번째 책은 `titles[0]`입니다.

```text
for i:u64 = 0; i < titles.length; i++
    io.println("{}", titles[i]);
for end
```

## 책 대출하기

대출 함수를 `practice\catalog.lits`에 저장합니다. `global fn`으로 선언하면 다른 파일에서 호출할 수 있습니다.

```text
global fn borrowOne(copies:ref i32) -> bool
    if copies <= 0
        return false;
    if end
    copies -= 1;
    return true;
borrowOne end
```

`practice\main.lits`에서 `include catalog;`로 함수를 불러옵니다. 책 제목과 남은 수량은 `Book` 구조체에 담습니다.

```text
include catalog;

struct Book
    title:string;
    copies:i32;
Book end

entry fn main() -> i32
    local book:Book
        title = "별자리 지도";
        copies = 2;
    book end

    if catalog.borrowOne(ref(book.copies))
        io.println("{} (남은 수량 {}권)", book.title, book.copies);
    if end
main end
```

`ref(book.copies)`로 수량을 넘기면 대출 함수가 그 값을 직접 바꿉니다.
출력은 `별자리 지도 (남은 수량 1권)`입니다. 수량이 0이면 함수가 `false`를 반환하므로 출력 없이 끝납니다.
