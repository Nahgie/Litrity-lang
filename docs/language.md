# A Hands-On Guide to Litrity Basics

[Getting started](../README.md) · [한국어](language.ko.md)

Save each example as `practice\main.lits` and run it from the folder containing `bin`.

```powershell
.\bin\litrity.exe run .\practice\main.lits
```

## Print a shelf label

```text
const Shelf:string = "B-2";

entry fn main() -> i32
    local title:string = "Star Atlas";
    io.println("[{}] {}", Shelf, title);
main end
```

`const` declares a constant and `local` declares a local variable. Each `{}` takes the next value, producing `[B-2] Star Atlas`.

## List the books

```text
entry fn main() -> i32
    local titles:string[] = ["Star Atlas", "Bird Notes", "Tree Guide"];
    foreach title in titles
        io.println("{}", title);
    foreach end
main end
```

`string[]` is an array of strings. The `foreach` loop prints each title on its own line in array order.

When you need the index, replace the `foreach` block with this `for` loop. The first book is `titles[0]`.

```text
for i:u64 = 0; i < titles.length; i++
    io.println("{}", titles[i]);
for end
```

## Check out a book

Save the checkout function in `practice\catalog.lits`. The `global fn` declaration makes it available to other files.

```text
global fn borrowOne(copies:ref i32) -> bool
    if copies <= 0
        return false;
    if end
    copies -= 1;
    return true;
borrowOne end
```

In `practice\main.lits`, import the module with `include catalog;`. The `Book` structure holds the title and the number of available copies.

```text
include catalog;

struct Book
    title:string;
    copies:i32;
Book end

entry fn main() -> i32
    local book:Book
        title = "Star Atlas";
        copies = 2;
    book end

    if catalog.borrowOne(ref(book.copies))
        io.println("{} ({} available)", book.title, book.copies);
    if end
main end
```

Passing `ref(book.copies)` lets the function update the count directly. The output is `Star Atlas (1 available)`.
With zero copies, the function returns `false` and the program exits without printing.
