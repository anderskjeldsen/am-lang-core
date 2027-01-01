# AmLang AI Assistant Guide

This file is the agent-oriented reference for the AmLang programming language.
It ships with every amlc download (in `packages/am-lang-core/`). Every code
example here was compiled and run with both compilers (v1 and the self-hosted
V2) on linux-x64 before being written down. When this guide and the compiler
disagree, the compiler is right — please report the discrepancy.

AmLang is a statically-typed language that compiles to C and then to native
binaries. It has classes, interfaces, structs (value types), generics, lambdas,
exceptions, native (C) integration and a share-nothing threading model.

## A complete program

```amlang
namespace MyProject {
    class App {
        import Am.Lang

        static fun main(args: String[]) {
            "Hello, World!".println()
            "args: ${args.length()}".println()
        }
    }
}
```

- The entry point is a **`static fun main()`** (optionally with `args: String[]`)
  inside a class inside a `namespace { }` block. A non-static `fun main()` is
  wrong: v1 fails the build, V2 silently runs nothing.
- `import` sits **inside the class body** and names a **namespace**, never a
  single class: `import Am.Lang`, `import Am.Collections`. There is no
  `import Am.Collections.List`.
- Statements sit on **their own lines**. `;` is not a statement separator —
  `var a = 1; var b = 2` is a compile error. The only exception: a same-line
  postfix `++`/`--` step may be followed by `;` when another statement follows
  on that line (`i++; l++`).
- `"text".println()` prints a String. Primitive values have no `println()`:
  write `i.toString().println()`.

## Variables and constants

```amlang
namespace Probe {
    class Main {
        import Am.Lang

        static fun main() {
            var name = "Anders"          // type inferred
            var age: Int = 30            // explicit type
            var pi: Double = 3.14159D    // Double needs the floatingPoint feature (see below)

            const MAX_SIZE = 100         // immutable; `const var` is the deprecated spelling

            var count: Int? = null       // nullable: any type takes `?`, objects included
            var label = count ?? 0       // fallback when null
            count = 7
            var forced = count!!         // asserts non-null; on null throws an Exception (see below)

            "${name} ${age} ${MAX_SIZE}".println()
            label.toString().println()   // 0
            forced.toString().println()  // 7
        }
    }
}
```

Literal suffixes: `42` (Int), `42L` (Long), `42S` (Short), `42B` (Byte),
`42UI` (UInt — not `42U`), `42UL` (ULong), `42US` (UShort), `42UB` (UByte),
`3.14F` (Float), `3.14D` (Double). A hex literal takes **no** suffix and gets
its type from the context (or from `as`): `var esc: UByte = 0x1B` is 27 — `B`
is a hex digit, not a Byte suffix.

There is **no `Char` type**: a character literal is a `UShort` (`'A'` is 65).

## Functions and lambdas

```amlang
namespace Probe {
    class Greeter {
        import Am.Lang

        fun greet(name: String): String {
            return "Hello, ${name}!"
        }

        fun calculate(x: Int, y: Int = 10): Int {   // default values must be constants
            return x + y
        }

        static fun sign(x: Int): String = if (x < 0) "neg" else "pos"   // expression body
    }

    class Main {
        import Am.Lang

        static fun main() {
            var g = new Greeter()
            g.greet("Bob").println()
            g.calculate(5).toString().println()   // 15
            Greeter.sign(-3).println()
        }
    }
}
```

- Default parameters come after all required ones; callers may use named
  arguments: `calculate(5)`, `label("Hi", bold = true)`.
- A function type is written with **`=>`**: `(Int) => Int`, `(String, Int) => Bool`.
  A lambda value is `(x) => x * x` or `(x) => { ... }`. The `->` arrow does not
  exist — `(String) -> String` is a parse error.

```amlang
namespace Probe {
    class Main {
        import Am.Lang

        static fun main() {
            var square: (Int) => Int = (x) => x * x
            var add: (Int, Int) => Int = (a, b) => a + b
            square(7).toString().println()   // 49
            add(2, 3).toString().println()    // 5
        }
    }
}
```

## Classes, interfaces, inheritance

```amlang
namespace Shop {
    class Person(var name: String, private var age: Int) {
        import Am.Lang

        fun getName(): String {
            return this.name
        }

        init {
            "created ${this.name}".println()   // init blocks run after the parameters
        }

        override fun toString(): String {
            return "Person(${this.name}, ${this.age})"
        }
    }

    class Student(name: String, age: Int, var studentId: String) : Person(name, age) {
        fun getStudentId(): String {
            return this.studentId
        }
    }

    class Main {
        import Am.Lang

        static fun main() {
            var person = new Person("Alice", 25)       // `new` is required
            person.getName().println()
            person.toString().println()
            var student = new Student("Charlie", 20, "S12345")
            student.studentId.println()
        }
    }
}
```

- Class parameters with `var`/`const` become properties. There are **no
  `constructor() { }` blocks**; extra initialization goes in `init { }` blocks
  or property initializers, which run top to bottom in source order.
- Functions are closed by default: a base method must be `open`, `abstract` or
  itself an `override` before a subclass can `override` it.
- `data class Point(var x: Int, var y: Int)` generates `equals`, `hash`,
  `toString` and `copy()` from the constructor properties.

```amlang
namespace Geo {
    interface Drawable {
        fun draw()
        fun getArea(): Double
    }

    class Circle(private var radius: Double) : Drawable {
        import Am.Lang

        override fun draw() {
            "Drawing circle".println()
        }

        override fun getArea(): Double {
            return 3.14159D * this.radius * this.radius
        }
    }

    class Main {
        import Am.Lang

        static fun main() {
            var circle = new Circle(5.0D)
            circle.draw()
            circle.getArea().toString().println()   // 78.5397
        }
    }
}
```

**Floating point needs the `floatingPoint` feature.** `Double`/`Float`
arithmetic and literals only bind when the package enables it on its
am-lang-core dependency (or build target):

```yaml
dependencies:
  - id: am-lang-core
    type: local
    path: ../am-lang-core
    features: ["floatingPoint"]
```

Without it, `var pi = 3.14159` has no type and `*` on Doubles does not bind.

## Control flow

```amlang
namespace Probe {
    class Main {
        import Am.Lang
        import Am.Collections

        static fun main() {
            var age = 20
            if (age >= 18) { "Adult".println() } else { "Minor".println() }

            var x = 5
            when (x) {                 // statement form
                1, 2 -> "small".println()
                5 -> "five".println()
                else -> "other".println()
            }

            var sign = when {          // value form: branches are single expressions
                x < 0 -> -1
                else -> 1
            }
            sign.toString().println()

            var grade = "B"
            switch (grade) {           // switch with case and default
                case "A": "Excellent".println()
                case "B": "Good".println()
                default: "Other".println()
            }

            for (i = 1 to 3) {         // `to` INCLUDES the end: 1, 2, 3
                i.toString().print()
            }
            "".println()

            var list = new List<Int>()
            list.add(7)
            list.add(8)
            for (i = 0 until list.getSize()) {   // `until` EXCLUDES the end: indexes
                list.get(i).toString().print()
            }
            "".println()

            each(list, item) {         // every element of a collection
                item.toString().print()
            }
            "".println()
            each (item in list) {      // the same loop, other spelling
                item.toString().print()
            }
            "".println()

            var n = 0
            while (n < 3) {
                n++
            }
            n.toString().println()

            loop {                     // infinite loop; leave with break
                n++
                if (n > 5) { break }
            }
            n.toString().println()
        }
    }
}
```

There is **no `for (item in collection)`** — that is a parse error. Use `each`.
Loop labels exist: `outer@ for (...) { ... break@outer }`.

## Collections and arrays

```amlang
namespace Probe {
    class Main {
        import Am.Lang
        import Am.Collections

        static fun main() {
            var numbers = new List<Int>()
            numbers.add(1)
            numbers.set(0, 10)
            var item = numbers.get(0)
            item.toString().println()       // 10
            var size = numbers.getSize()
            size.toString().println()       // 1

            var scores = new HashMap<String, Int>()
            scores.set("Alice", 95)
            scores.get("Alice").toString().println()   // 95
            // scores.get("Bob")        // throws KeyNotFoundException on a missing key!
            scores.containsKey("Bob").toString().println()   // false
            (scores.getOrNull("Bob") == null).toString().println()   // true

            var sorted = new TreeSet<Int>((a, b) => a - b)   // TreeSet needs a compare lambda
            sorted.add(5)
            sorted.add(1)
            each (n in sorted.toList()) {
                n.toString().print()        // 15 (sorted)
            }
            "".println()

            var arr = new Int[5]           // fixed-size array
            arr[0] = 7
            arr[0].toString().println()     // 7
            arr.length().toString().println()   // 5
            var literal = [1, 2, 3]        // array literal
            literal.length().toString().println()   // 3
        }
    }
}
```

Core has `List`, `HashMap`, `HashSet`, `TreeSet`, `Set`, `Map`. There is no
`TreeMap` in am-lang-core.

## Strings

```amlang
namespace Probe {
    class Main {
        import Am.Lang

        static fun main() {
            var name = "World"
            "Hello, ${name}!".println()     // ${expression} interpolation
            "Hello $name!".println()        // $name interpolation

            var text = "Hello World"
            text.length().toString().println()        // 11 (or getLength())
            text.toUpperCase().println()              // HELLO WORLD — NOT toUpper()
            text.indexOf("World").toString().println()   // 6 — no contains(); compare >= 0
            text.substring(0UI, 5UI).println()        // Hello — substring(start, LENGTH), UInt args
            text.compareTo("Hello").toString().println()   // ordering: < on strings is a compile error

            var builder = new StringBuilder()
            builder.add("Hello")            // NOT append()
            builder.add(" ")
            builder.add("World")
            builder.toString().println()    // Hello World
        }
    }
}
```

- `+` joins **two Strings and nothing else**: `"a" + i` with an Int is a
  compile error. Use a template (`"a${i}"`) or `i.toString()`.
- A template part can't be nullable: `"Hi ${nick}"` with `nick: String?` is a
  compile error — write `${nick ?? "there"}` or `${nick!!}`.
- A struct in a template (`"${p}"`) is a compile error.

## Exceptions

```amlang
namespace Probe {
    class Main {
        import Am.Lang

        static fun risky(): Int {
            throw new Exception("boom")           // `new` is required
        }

        static fun main() {
            try {
                var result = risky()
                result.toString().println()
            } catch (e: Exception) {
                "Error: ${e.message}".println()   // `message` is a property, not getMessage()
            } finally {
                "always".println()
            }
        }
    }
}
```

Core exception classes live in `Am.Lang`: `Exception(var message: String)`,
`ArithmeticException(message: String)`, `NullReferenceException()`,
`IndexOutOfBoundsException(index: Int, length: UInt)`,
`KeyNotFoundException(key: String)` and `OutOfMemoryException()`. There is no
`NullAssertionError` class: a failed `!!` throws a plain `Exception` whose
message starts with `NullAssertionError:` — catch `Exception`, not a class
named `NullAssertionError` (a `catch (e: NullAssertionError)` does not
compile).

## Null safety and numeric comparisons

- Any type takes `?`: `Int?`, `String?`, `Person?`, `Point?` (struct). Use
  `?.` (safe call), `??` (fallback), `!!` (assert, throws on null).
- Comparing two values of different numeric types is a **compile error**
  (#1174), signed with unsigned included. With `var i: Int = 5` and
  `var l: Long = 5L` (each statement on its own line), `i == l` fails with
  "Can't compare Int with Long: convert one side" — write `i == (l as Int)`
  or `(i as Long) == l`. An `Int` compared with a `UInt` fails the same way
  ("Can't compare Int with UInt: convert one side, e.g. i as UInt"); there
  is no C-style wrap or warning. A fitting integer literal takes the other
  operand's type, so `u < 10` with `u: UInt` compares as UInt.

## Structs (value types)

```amlang
namespace Probe {
    struct Point {
        var x: Int
        var y: Int
        fun sum(): Int { return x + y }
    }

    class Main {
        import Am.Lang

        static fun main() {
            var p: Point = { x: 1, y: 2 }   // a literal makes a new struct
            var q: Point                     // all fields zero
            p.sum().toString().println()     // 3
            q.x.toString().println()         // 0
        }
    }
}
```

- Structs are value types: no header, no reference counting. Fields are
  primitives or other structs — not objects, Strings, arrays or `Point?`
  (a nullable struct field is a compile error).
- Assignment **shares within one block** (`var b = a; b.x = 5` changes `a`);
  storing into a field, static, array element or returning **copies**. A struct
  parameter is the caller's struct. Assigning to a variable of an outer block
  copies.
- A struct can be a class property (`var pt: Point`), a static, an array
  element (`new Point[10]`) and a type argument (`List<Point>`).
- `const` structs and structs captured by a lambda can't be changed. A
  `Point?` is a boxed nullable struct.
- Full rules: `docs/STRUCT_FEATURE.md` in the compiler repository.

## Generics and extension functions

```amlang
namespace Probe {
    class Box<T>(var value: T) {
        fun get(): T {
            return this.value
        }
    }

    class StringExtensions {
        import Am.Lang
        ext fun isEmail(s: String): Bool {     // receiver is the first parameter
            return s.indexOf("@") >= 0
        }
    }

    class Main {
        import Am.Lang

        static fun main() {
            var b = new Box<String>("hello")
            b.get().println()
            "a@b.c".isEmail().toString().println()   // true — called as a method
        }
    }
}
```

Type arguments must match exactly in v1: `List<Int>` is not `List<Int?>` and
`Int[]` is not `Long[]` (compile errors). V2 is more permissive here.

## Testing

Tests live in the package's `tests/` folder. A test class declares `test`
blocks (not `fun test...`), imports `Am.Tests`, and uses `Assert`. With this
`src/am-lang/Probe/Calculator.aml`:

```amlang
namespace Probe {
    class Calculator {
        fun add(a: Int, b: Int): Int {
            return a + b
        }
    }
}
```

and this `tests/CalculatorTest.aml`:

```amlang
namespace Probe {
    class CalculatorTest {
        import Am.Lang
        import Am.Tests

        test addition() {
            var calc = new Calculator()
            Assert.assertEquals(5, calc.add(2, 3))
            Assert.assertTrue(calc.add(2, 3) == 5)
        }

        test withMock() {
            mock Calculator {              // replaces the class in this scope
                fun add(a: Int, b: Int): Int {
                    return 100
                }
            }
            var calc = new Calculator()
            Assert.assertEquals(100, calc.add(5, 10))
        }
    }
}
```

Run them with `amlc test . -bt <target>`. The package needs am-tests as a
`testOnly: true` dependency. `Assert` has `assertEquals`, `assertTrue`,
`assertFalse`, `assertNull`, `assertNotNull`, `fail` and float/double
comparisons. Test builds check integer division by zero (`amlc build` and
`amlc run` do not, by default).

## Threading

```amlang
namespace Probe {
    class Worker : Runnable {
        import Am.Lang
        override fun run() {
            "Worker thread running".println()
        }
    }

    class Main {
        import Am.Lang
        import Am.Threading

        static fun main() {
            var thread = new Thread(new Worker())
            thread.start()
            thread.join()
            "done".println()
        }
    }
}
```

The model is share-nothing: a plain `static var` is one copy **per isolate**
(thread). `shared static var` is one copy for the whole process — primitives
only, no initializer, and **unsynchronised** (use `Am.Threading.Mutex` when a
race matters).

## Native (C) integration

```amlang
namespace Probe {
    native class Greeter {
        import Am.Lang
        native fun greet(name: String): String
        native static fun answer(): Int
    }

    class Main {
        import Am.Lang

        static fun main() {
            var g = new Greeter()
            g.greet("World").println()
            Greeter.answer().toString().println()
        }
    }
}
```

The implementation is a hand-written C file at
`src/native-c/<platform>/<Namespace/Path>/<Class>.c`. Which platform folder
counts comes from the package's platform chain (see `package.yml` below):
with no `#implementationPlatforms` directive on the class, the file is sought
at the chain's **base platform** — the oldest ancestor, `libc` in the example
below — so for a class in namespace `Probe` it is
`src/native-c/libc/Probe/Greeter.c`. Write it once there and every platform
extending `libc` uses it. Function names are
`<Namespace>_<Class>_<function>_0`, with the runtime's `function_result` ABI:

```c
#include <libc/core.h>
#include <Probe/Greeter.h>
#include <Am/Lang/String.h>

function_result Probe_Greeter_greet_0(aobject * const this, aobject * name)
{
	function_result __result = { .has_return_value = true };
	__result.return_value.value.object_value =
		__create_string_constant("Hello from C", &Am_Lang_String);
__exit: ;
	return __result;
}

function_result Probe_Greeter_answer_0()
{
	function_result __result = { .has_return_value = true };
	__result.return_value.value.int_value = 42;
__exit: ;
	return __result;
}

function_result Probe_Greeter__native_init_0(aobject * const this)
{
	return (function_result){ .has_return_value = false };
}

function_result Probe_Greeter__native_release_0(aobject * const this)
{
	return (function_result){ .has_return_value = false };
}

function_result Probe_Greeter__native_mark_children_0(aobject * const this)
{
	return (function_result){ .has_return_value = false };
}
```

The three `__native_*` lifecycle hooks are required; empty bodies like these
are fine when there is nothing to initialize, release or mark.

- On the first build the compiler **scaffolds** `<Class>.generated.c` and
  `<Class>.h` into `src/native-c/<platform>/...` (it never overwrites an
  existing file). Fill in a copy named `<Class>.c` — that is the file that
  counts as the implementation; the `.generated.c` stub is only a fallback.
- **v1** chooses the platform's file like this: the search starts at the
  deepest platform listed in the class's `#implementationPlatforms
  "linux-x64", "child"` directive that lies in the target's `extends`
  chain — or at the chain's base platform when there is no directive — and
  walks from there toward the base; the nearest platform with a hand-written
  `<Class>.c` wins, and when none has one the starting platform's own file
  (or generated stub) is used. **V2** makes the same walk (#1418): from the
  deepest listed platform, else the base, toward the base, and the nearest
  platform with a hand-written `<Class>.c` wins; when none has one the link
  fails with undefined references (V2 never compiles a `.generated.c` stub).
- A `<Class>.c` left behind by an amlc older than 0.19 that is still an
  untouched generated skeleton is **not** treated as an implementation by
  **v1** or **V2**: the compiler warns and uses the ancestor's real file
  instead (#1327, #1418). Delete the old stub or fill it in.

## Project layout and package.yml

```
my-project/
├── package.yml
├── Makefile
├── src/
│   └── am-lang/
│       └── MyProject/
│           └── App.aml
├── tests/
│   └── AppTest.aml
└── src/native-c/
    └── libc/
        └── MyProject/
            └── Greeter.c
```

A minimal `package.yml` (this is what `amlc new` scaffolds):

```yaml
id: "my-project"
version: "1.0.0"
type: "application"
dependencies:
  - id: am-lang-core
    realm: github
    type: git-repo
    tag: latest
    url: https://github.com/anderskjeldsen/am-lang-core.git
  - id: am-tests
    testOnly: true
    realm: github
    type: git-repo
    tag: latest
    url: https://github.com/anderskjeldsen/am-tests.git

platforms:
  - id: "libc"
    abstract: true
  - id: "linux-x64"
    extends: "libc"
    gccCommand: "gcc"

buildTargets:
  - id: "linux-x64"
    platform: "linux-x64"
```

- Platforms form an `extends` chain (`linux-x64` extends the abstract `libc`);
  native C files live under the platform's own folder.
- A dependency can be `type: local` with `path:` (development), or a git repo.
  `-lpp <dir>` on the command line overrides every dependency by package id
  with the copy in `<dir>` — how the compiler's own worktrees build against
  each other.
- Build targets name a platform; extra keys exist (`dockerBuild`,
  `checkedDivision`, `requiredStack`, `features`), but a fresh project only
  has the targets its `package.yml` declares — do not invent target names
  like `linux-x64_docker` or `macos`.

## Compiler commands

v1 (`java -jar amlc.jar ...`) and V2 (the self-hosted `app` binary) share the
command shape but differ in details:

| Command | v1 | V2 |
|---|---|---|
| new project | `amlc new <dir>` — **interactive**, prompts for name and namespace | `app new <dir> [-name id] [-dep id]` — non-interactive |
| build | `amlc build . -bt <target>` → `builds/<target>/bin/app` | `app build . -bt <target>` → `builds-v2/bin/<platform>/app` |
| run | `amlc run . -bt <target>` | `app run . -bt <target>` |
| test | `amlc test . -bt <target>` → `test-builds/<target>/` | `app test . -bt <target>` |
| clean | `amlc clean . -bt <target>` | `app clean .` (removes `builds-v2/`) |

Common flags: `-bt <target>` (build target from package.yml), `-lpp <dir>`
(local package override), `-debug` (source-level debugging, `-g -O0`),
`-ftree-shake` (dead-code elimination). Output folders are named by the
**target id** in v1 and by the **platform id** in V2 — they differ when a
build target's id is not its platform's id. **Read the result lines, not the
exit code**: older jars exit 0 on failure. Look for `Build complete` (v1) or
`Done.` (V2) after a build, and `Final Results - Passed: N, Failed: 0` (v1)
or `Tests passed: N, Tests failed: 0` (V2) after a test run.

## Common gotchas

1. `for (i = a to b)` **includes** `b`; `until` excludes it. Collections use
   `each(list, x) { }` — there is no `for (x in list)`.
2. `substring(start, length)` takes a **length**, not an end index, and `UInt`
   arguments.
3. `HashMap.get` **throws** on a missing key; check `containsKey` or use
   `getOrNull` first.
4. `0x1B` is 27 — hex literals take no suffix and `B` is a digit.
5. `"a" + i` (String + Int) is a compile error; use a template or `toString()`.
6. Comparing two different numeric types — `Int` with `Long`, `Int` with
   `UInt` — is a compile error; convert one side with `as`. A fitting
   literal takes the other operand's type.
7. `;` is not a statement separator; one statement per line.
8. There is no `Char` type — character literals are `UShort`.
9. `const`, not `const val` / `const var` (the latter two are deprecated
   spellings).
10. Imports name namespaces and sit inside the class body.
11. `Double`/`Float` code needs the `floatingPoint` feature enabled.
12. Primitives have no `println()` — `i.toString().println()`.
13. `throw new Exception(...)`, and the message is `e.message`, not
    `e.getMessage()`.
14. `StringBuilder.add(...)`, not `append(...)`; `toUpperCase()`, not
    `toUpper()`; `indexOf(...) >= 0`, not `contains(...)`.
15. A non-static `fun main()` is not an entry point.

## Where to look next

- `docs/` in the compiler repository: syntax grammar, keywords, type system,
  classes, functions, native integration, compiler usage, structs.
- `am-lang-core/src/am-lang/Am/` — the standard library source; the doc
  comments on `List`, `HashMap`, `String`, `Thread` and friends are accurate.
