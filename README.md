# Chip Programming Language

Chip is a compiled and interpreted programming language. The syntax was designed relatively close to JavaScript and Java but with some extra features.

The whole point of this project is to not only create a functioning compiler but to teach how compilers work in the simplest way possible.

The compiler uses a recursive descent parser to build a syntax tree, checks it, and generates bytecode for a stack machine. The bytecode can be run by the interpreter or compiled further to a native x86-64 Linux executable by `chip-native`.

Chip is self-hosting: its compiler, `chipc`, is written in Chip (`compiler/`) and compiles itself, starting from a seed binary of an earlier version of itself (see [Self-hosting](#self-hosting)). The virtual machine, the native compiler and the runtime are written in C.

Chip runs Minicraft, the game Markus Persson (Notch) wrote for Ludum Dare 22, ported from Java in `games/minicraft/` (see [Minicraft](#minicraft)), and Outpost 9, a first person shooter written in Chip from scratch, in `games/fps/` (see [Outpost 9](#outpost-9)).

Unlike JVM, the bytecodes here will be stripped of any labels and the position of jumps will be calculated during the code generation stage. This is to enable to code to be more independent and also discourages decompilation.

Fibonacci in Chip

```
import Console;

class Main {
	method main() : void {
		int a = 0;
		int b = 1;

		for(int i = 0; i < 10; i++) {
			Console.writeln(b);

			int next = a + b;
			a = b;
			b = next;
		}
	}
}
```

Compiles to (`chip disasm`)

```
entry method #0 Main.main()  (params 1, locals 5, stack 2, 33 bytes)
    0000  push_0
    0001  store_1
    0002  push_1
    0003  store_2
    0004  push_0
    0005  store_3
    0006  jmp      L0019
  L0008:
    0008  push_0
    0009  load_2
    000a  call     #1  ; Console.writeln(int)
    000c  pop
    000d  load_1
    000e  load_2
    000f  add
    0010  store_4
    0011  load_2
    0012  store_1
    0013  load_4
    0014  store_2
    0015  load_3
    0016  push_1
    0017  add
    0018  store_3
  L0019:
    0019  load_3
    001a  push     10
    001c  lt
    001d  jnz      L0008
    001f  push_0
    0020  ret
```

and natively to (`chip-native -S`, excerpt)

```
	# 0015 load_3
	# 0016 push_1
	# 0017 add
	movq -80(%rbx), %rax
	addq $1, %rax
	# 0018 store_3
	movq %rax, -80(%rbx)
.L0_23:
	# 0019 load_3
	# 001a push
	# 001c lt
	cmpq $10, -80(%rbx)
	# 001d jnz
	jl .L0_7
```

# Compiling it

```$ make```<br />
This builds `chip` (the interpreter), `chip-native` (bytecode to x86-64 compiler), `libchiprt.a` (the runtime native executables link with) and `chipc`, the compiler: `chipc.bin` as bytecode, compiled from `compiler/` by the seed in `bootstrap/`, and `chipc` as a native executable. It needs a C11 compiler; `chip-native` also needs `cc` with the GNU assembler and linker at run time.

```$ make test```<br />
Runs every program in `tests/` on the interpreter and as a native executable, checks the compile and runtime error messages, and checks that `chipc` compiles itself and gives the same output natively and on the interpreter for every test.

```$ make bootstrap```<br />
Checks that `chipc.bin`, which is `chipc` compiled by itself, compiles itself to the same bytecode.

```$ make seed```<br />
Makes the current `chipc.bin` the seed in `bootstrap/`, see [Self-hosting](#self-hosting).

```$ make minicraft```<br />
Builds the game `games/minicraft/minicraft`.

```$ make fps```<br />
Builds the first person shooter `games/fps/fps`.

# Running it

```
$ ./chipc tests/fib/Main.chip -o fib.bin              # compile to bytecode (default a.out)
$ ./chip run fib.bin                                  # run bytecode
$ ./chip disasm fib.bin                               # print the bytecode
$ ./chip-native fib.bin -o fib                        # compile bytecode to an executable
$ ./fib
$ ./chip run chipc.bin tests/fib/Main.chip -o fib.bin # compile, with chipc on the interpreter
```

`chip run <program> [arguments...]` and native executables pass their arguments to the program, see `System.arg`.

| Option | |
|---|---|
| `chipc -O0` | turn off the optimizer |
| `chipc -s` | strip the names of methods and classes from the program, like `gcc -s` strips the symbol table. The program runs the same; runtime errors and `chip disasm` call methods and classes by index, such as `in #12 at bytecode offset 0004` |
| `chip-native -S` | write the assembly to `<output>.s` instead of linking |
| `chip-native -g` | name the failing method in runtime errors (adds about 30 bytes per method) |

Imports are looked up next to the importing file, then in the standard library: `$CHIP_LIB`, else `libchip/` next to `chipc`, or next to `chip` when it runs `chipc.bin`. `CHIP_RANDOM_SEED` makes `Random` repeatable.

# The language

## Programs

A program is a set of classes; it starts at `Main.main()`. Each file can import other modules, and every module is loaded once, so modules can import each other.

```
import Console;
import String;

class Point {
	int x;
	int y;

	method constructor(int x, int y) : void {
		this.x = x;
		this.y = y;
	}

	method length2() : int {
		return this.x * this.x + this.y * this.y;
	}
}

class Main {
	method main() : void {
		Point p = new Point(3, 4);
		Console.writeln(p.length2());
	}
}
```

Fields are always accessed through `this` or another object. Calls without an object, like `length2()`, call the method on `this`. `Console.writeln(...)` calls a method without an object: inside it `this` is `null`.

## Classes and inheritance

A class can extend one other class. It inherits the fields, methods and constants, and a method with the same name and parameter types overrides the inherited one; it must return the same type. Calls run the method of the object's class, whatever the type of the variable.

```
class Shape {
	static int count;

	char[] name;

	method constructor(char[] name) : void {
		this.name = name;
		Shape.count++;
	}

	method area() : int {
		return 0;
	}
}

class Rectangle extends Shape {
	int width;
	int height;

	method constructor(int width, int height) : void {
		super("rectangle");
		this.width = width;
		this.height = height;
	}

	method area() : int {
		return this.width * this.height;
	}
}

class Square extends Rectangle {
	method constructor(int side) : void {
		super(side, side);
		this.name = "square";
	}
}

Shape shape = new Square(4);
Console.writeln(shape.area());               // 16, from Rectangle.area()
Console.writeln(shape instanceof Rectangle); // 1
Rectangle rectangle = <Rectangle>shape;      // checked when the program runs
```

- `super.name(...)` calls the parent's version of a method.
- Constructors are not inherited. A constructor can start with `super(...)` to run one of the parent's; otherwise the parent's constructor without parameters runs first. A class without constructors runs its parent's constructor without parameters.
- An object converts to any class it extends. A cast down, like `<Rectangle>shape`, stops the program with a runtime error if the object is not a `Rectangle`; `instanceof` tests it, and `null` is never an instance.
- Generic classes cannot extend a class or be extended.

Static fields like `Shape.count` belong to the class instead of each object, and are written with the class's name, inside the class too. They start as `0`, `0.0` or `null`, and have no initializers, so a program sets them up in a method it calls first.

## Generics

Classes can have type parameters. Generics work by erasure, like Java's: `Vector<T>` is checked and compiled once, with `T` standing for any reference type, and `Vector<Token>` only exists while checking, so no casts are needed and nothing is checked at run time. Type arguments are classes or arrays, not `int`, `char` or `float`.

```
class Pair<A, B> {
	A first;
	B second;

	method swap() : Pair<B, A> {
		Pair<B, A> swapped = new Pair<B, A>();
		swapped.first = this.second;
		swapped.second = this.first;
		return swapped;
	}
}

Vector<Vector<String>> grid = new Vector<Vector<String>>();
Map<Token> names = new Map<Token>();
```

## Constants

```
class Shape {
	const int CIRCLE = 1;
	const char LETTER = 'S';
	const float PI = 3.14159;
}
```

Constants are `int`, `char` or `float` literals. Inside the class they are used as `CIRCLE`, elsewhere as `Shape.CIRCLE`; either way they compile to the literal.

## Data types

|  Data Type     |Description                                       |
|----------------|--------------------------------------------------|
|int             | 64 bit signed integer, arithmetic wraps around   |
|char            | 8 bit unsigned integer (0 to 255)                |
|float           | 64 bit IEEE 754 floating point                   |
|void            | return type of methods without a value           |
|\<class\>       | reference to an object, or `null`                |
|\<type\>\[\]    | reference to an array of type, or `null`         |

String literals are `char[]`. The `String` class in the standard library is a growable string.

Variables, fields and array elements start as `0`, `0.0` or `null`.

## Literals

```
42  0xff  0b1010           // int
3.14                       // float
'a'  '\n'  '\x41'          // char
"hello\tworld\n"           // char[]
null
true  false                // 1 and 0
```

Escapes: `\n \r \t \0 \\ \' \" \xHH`. Comments are `// ...` and `/* ... */`.

## Operators

From lowest to highest precedence:

| Operators | |
|---|---|
| `= += -= *= /= %= &= \|= ^= <<= >>=` | assignment, right to left |
| `? :` | conditional |
| `\|\|` | logical or, short-circuit |
| `&&` | logical and, short-circuit |
| `\|` `^` `&` | bitwise or, xor, and |
| `== !=` | equality, also for references |
| `< <= > >=` `instanceof` | comparison, class test |
| `<< >>` | shifts (arithmetic `>>`, count taken modulo 64) |
| `+ -` | addition, subtraction |
| `* / %` | multiplication, division (truncates), remainder |
| `- ! ~ ++ -- <type>` | unary minus, not, bitwise not, increment, decrement, cast |
| `a[i]` `a.b` `a.f()` `x++` `x--` | index, field, call, postfix |

Conditions (`if`, loops, `&&`, `||`, `!`, `?:`) take integers or references: zero and `null` are false. Comparisons and logical operators give `1` or `0`.

Arithmetic on `char` gives `int`. Numbers convert implicitly from `char` to `int` to `float`; going the other way needs a cast, like `<char>(c + 1)` or `<int>3.9`, except for integer constants that fit in a `char`. Compound assignments convert back on their own: `char c; c += 1;` works. `<int>` of an object gives its address.

A class can define operators for its objects with `method operator+(Type other) : Type`; this works for `+ - * / % & | ^ << >>` and the matching compound assignments. `String` uses it:

```
String s = new String("total: ") + 42 + '\n';
s += "more";
```

## Statements

```
if(x > 0) { ... } else if(x == 0) { ... } else { ... }
while(i < 10) { ... }
do { ... } while(i < 10);
for(int i = 0; i < 10; i++) { ... }      // every part is optional: for(;;)
break;  continue;  return value;

switch(c) {
	case 'a', 'e', 'i', 'o', 'u':
		vowels++;
	case Shape.CIRCLE:
		...
	default:
		...
}
```

A `switch` takes an `int` or `char`; case labels are literals or constants. Cases do not fall through, so they need no `break`; `break` leaves the switch early and `continue` goes to the enclosing loop.

Every block, including the body and header of a `for`, is its own scope. A variable cannot be redefined while it is visible.

## Methods and overloading

Methods with the same name are told apart by their parameter types. A call picks the method whose parameters the arguments convert to; if several fit, the one with the narrowest parameter types wins, otherwise the call is ambiguous. Methods without a `return` at the end return `0` or `null`.

## Arrays

```
int[] squares = new int[](10);       // 10 zeros
char[][] grid = new char[][](3);     // 3 nulls
grid[0] = new char[](80);
Console.writeln(squares.count);      // 10
```

Out of bounds indexes and `null` references stop the program with a runtime error:

```
runtime error: index 10 out of bounds for length 10
    in Main.main() at bytecode offset 0012
```

## Memory

Objects and arrays are freed by a mark and sweep garbage collector. It runs when the memory allocated since the last collection grows past twice what was alive after it (8 MiB at least), or when the program calls `GC.collect()`.

## syscall

Library code talks to the runtime with `syscall(number, arguments...) : type`. The syscalls are listed in `src/bytecode.h` and implemented in `src/runtime.c` and `src/runtime_window.c`: console and file I/O, sockets, the program's arguments and environment, clocks and sleeping, random numbers, the garbage collector, conversions between floats and text, and a window with keyboard events. Math has no syscalls: `libchip/Math.chip` computes everything in Chip.

# Standard library

| Module | |
|---|---|
| `Console` | `write`, `writeln` for `char[]`, `String`, `char`, `int`, `float`; `error` to stderr; `read()` a line, `null` at the end of the input |
| `String` | growable string: `append`, `+`, `equals`, `compare`, `indexOf`, `lastIndexOf`, `substring`, `split`, `getBytes`, `length` |
| `Convert` | `string(int)`, `string(int, radix)`, `string(float)`, `integer(char[])`, `integer(String)`, `float(String)` |
| `Array` | `copy` between `char[]` arrays |
| `Vector<T>` | growable array: `add`, `get`, `set`, `insert`, `removeAt`, `remove`, `indexOf`, `contains`, `addAll`, `removeAll`, `last`, `pop`, `size`, `clear`; `IntVector` for `int` |
| `Map<T>` | hash map with `String` keys: `put`, `get`, `contains`, `size` |
| `List<T>` | linked list: `add`, `get`, `size` |
| `File` | `read`, `write`, `exists`, `readable`, `realpath` |
| `System` | `argc`, `arg`, `getenv`, `nanoTime`, `sleep`, `exit`, `panic` |
| `Math` | written in Chip without syscalls: `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `exp`, `log`, `log10` and `pow` are ports of fdlibm and give the same results as Java's `StrictMath` (`tests/math` compares them); `sqrt` is correctly rounded; `floor`, `ceil`, `round`, `min`, `max`, `abs`, `isNaN`, `isInfinite`; `bits` and `fromBits` between a float and its IEEE 754 bits; `PI`, `E` |
| `Random` | `Random.integer()` and `Random.string(length)` from the runtime's generator; `new Random(seed)` is a generator that gives the numbers of Java's `java.util.Random`: `nextInt`, `nextFloat`, `nextDouble`, `nextBoolean`, `nextGaussian` |
| `Window` | a window showing a framebuffer of `0xRRGGBB` pixels, scaled up: `open`, `draw`, `event` for keys and mouse buttons, `mouse` for the pointer's position and motion, `grab` to hide the pointer and keep it in the window for turning with the mouse, `close`; `Key` names the keys and buttons. It uses X11 through libX11, loaded when the window opens |
| `Png` | `Png.read(path)` decodes a PNG file to an `Image` of `0xAARRGGBB` pixels, with its own inflate |
| `Socket` | TCP server sockets, `Client`, HTTP `Header` |
| `GC` | `collect()` |
| `Art` | ASCII art |

# Minicraft

`games/minicraft/` is Minicraft, the game Markus Persson (Notch) made in 48 hours for the Ludum Dare 22 competition in December 2011, ported from its Java source to Chip: about 70 classes and 5,700 lines, with a generated world of five levels, crafting, farming, monsters and the air wizard to defeat.

```
$ make minicraft
$ games/minicraft/minicraft
```

The arrow keys or WASD move, C or space attacks and uses the item in hand, X or enter opens the inventory and uses furniture like the workbench. Close the window to quit. It needs an X11 display and libX11, which desktops have, Wayland ones through XWayland. The game runs at 60 ticks a second; the native build draws about 300 frames a second, and the interpreter, `chip run games/minicraft/minicraft.bin`, about 130.

The port keeps the original's classes, methods and logic. Where Java has something Chip lacks, it does this instead:

| Java | Chip |
|---|---|
| static initializers | static fields set up by `Tile.init()`, `ToolType.init()`, `LevelGen.init()` and `Crafting.init()` |
| field initializers | assignments in the constructors |
| the `ListItem` interface | a `ListItem` base class of `Item` and `Recipe` |
| `clazz.newInstance()` in `FurnitureRecipe` | `Furniture.create()` |
| `Tile...` varargs in `PlantableResource` | `new PlantableResource(...).on(tile)` |
| `Collections.sort` | an insertion sort, stable like Java's |
| labeled `continue` in `LevelGen` | `LevelGen.surrounded()` |
| `java.util.Random` | libchip's `Random`, which gives the same numbers |

Sound is left out. Octal literals like `050` in the original are written as the decimal numbers Java reads, `40`.

Given the same seeds for its random number generators and the same keys, the port computes the same game as the original, pixel for pixel: during the port, a headless build of the Java original and the port played random keys for over two million ticks, across all five levels, and compared the game state and a checksum of the frame every 60 ticks. `minicraft --test <script>` plays such a script of keys without a window, see `games/minicraft/Main.chip`; `make test` plays `tests/minicraft/script.txt` and compares with what the Java original prints for it.

Minicraft's code and its sprites, `icons.png`, are Markus Persson's. They were published for Ludum Dare without a license; the port is here for non-commercial testing of Chip.

# Outpost 9

`games/fps/` is Outpost 9, a first person shooter in the style of Wolfenstein 3D and Doom, written in Chip from scratch: about 6,400 lines in 22 classes. Its pictures are drawn by its own renderer into a 320 x 200 framebuffer that `Window` shows three times as large, and every texture, sprite and weapon is generated by code when the game starts; there are no image files.

```
$ make fps
$ games/fps/fps                 # or games/fps/fps --scale 2, --fps to print the frame rate
```

| Keys | |
|---|---|
| W A S D, the arrows | move and turn; Alt with the arrows sidesteps |
| the mouse | turn and look up and down |
| left button, Ctrl | fire |
| E, space, right button | open doors, use switches and secret walls |
| 1 to 6, the wheel, Q and R | choose a weapon |
| Shift | walk |
| Tab | the map |
| Esc | the menu |

The game has four levels, from the Hangar 9 base to the burning pit where the overlord waits, with doors, doors that need the red, blue or yellow keycard, secret walls that slide away, slime and lava that hurt, flickering lights and open sky. There are five monsters: soldiers and heavy gunners that shoot, imps that throw fireballs and claw, demons that charge and bite, and the overlord, who fires rockets. They wake up when they see the player or hear a shot, follow the shortest path through the level, open doors, and flinch when hit. The player has a knife, a pistol, a shotgun, a chaingun, a rocket launcher whose blast hurts everything near it, and a plasma rifle, plus health, armor and ammo to pick up, and barrels that explode. There are a title screen, three skill levels, a pause menu, a status bar with the player's face, messages, an automap, a tally of kills, items, secrets and time after each level, and starting the level over after dying.

How it draws a frame:

- The map is a grid of 64 x 64 cells. Floors and ceilings are drawn row by row, each row at one distance from the eye, stepping across the map in fixed point; a cell can have the sky instead of a ceiling.
- Walls are drawn one column at a time: a ray per column walks the grid cell by cell until it hits a wall. Doors are thin walls in the middle of their cell that slide aside, and a secret wall that is moving is a box the ray is clipped against.
- Sprites are sorted far to near and drawn in columns, each column only where it is nearer than the wall there.
- Everything is palette indexes until the last step: 16 ramps of 16 colors, the last four glowing at full brightness. A colormap turns a light level and an index into the final color in one lookup, so distance fog, dark rooms, the muzzle flash lighting the room and the red tint of pain cost nothing extra.

A frame takes about a millisecond natively and about 10 on the interpreter, `chip run games/fps/fps.bin`, so both keep up with the game's 60 ticks a second.

`fps --test <script>` plays without a window and prints the state every 60 ticks with a checksum of the frame; the script language is in `games/fps/Main.chip`, and it includes an autopilot that plays through the levels. `make test` plays `tests/fps/script.txt` on the interpreter and natively, which must print the same as `tests/fps/expected.txt`. The levels are in `games/fps/Maps.chip`, drawn in characters described in `Level.chip` and `World.chip`.

There is no sound: the runtime has no audio.

# Internals

```mermaid
graph TD
A["Lexer (Lexer.chip)"]
B["Parser (Parser.chip, Loader.chip)"]
C["Checker (Checker.chip, Type.chip, Scope.chip)"]
D["Code Generation (CodeGen.chip)"]
E["Code Optimizer (Optimizer.chip)"]
F["Bytecode file (Program.chip)"]
V["Verifier (bytecode.c)"]
I["Interpreter (interpreter.c)"]
N["Native compiler (native.c)"]
X["x86-64 executable"]
R["Runtime and garbage collector (runtime.c)"]

A --> B --> C --> D --> E --> F --> V
V --> I
V --> N --> X
I --- R
X --- R
```

The compiler is in `compiler/`, written in Chip; the rest is in `src/`, written in C.

- **Lexer**: turns the source into tokens and decodes escapes.
- **Parser**: recursive descent, one method per precedence level. Imports are parsed into the same tree.
- **Checker**: resolves names, types and overloads, checks every expression, gives each variable a slot in its method's frame and inserts the implicit conversions.
- **Code generation**: walks the tree and emits instructions with symbolic labels. Conditions compile to jumps (`&&`, `||` and `!` need no 0/1 values). Only methods reachable from `Main.main()` are generated.
- **Code optimizer**: jump threading, removal of jumps to the next instruction and of unreachable code, fusion of `dup; store; pop` left by assignment statements, and short forms like `load_1` and `push_0`.
- **Verifier**: before a program runs or is compiled natively, every method is checked: operands are in range, jumps land on instructions, and the stack has the same depth on every path into an instruction.
- **Interpreter**: runs the verified bytecode.
- **Native compiler**: translates each method to x86-64 assembly (see below).
- **Runtime**: objects, the garbage collector and the syscalls, shared by the interpreter and native executables.

## Bytecode

Instructions are one opcode byte, optionally followed by one operand encoded as a signed LEB128 number, so small operands take one byte. Jump targets are byte offsets in the method. The file holds a method table (name, code range, parameter and local counts, virtual slot), the string constants, the class table, then the code; `src/bytecode.h` describes the layout.

The class table lists every class with its parent, field count and vtable, depth first, so the classes extending a class come right after it and `instanceof` is one range check of the object's class index. Methods that a subclass overrides get a slot in the vtable; `callvirt` calls the method in the slot of the object's class, other calls are direct. Static fields are slots of their own, roots for the garbage collector.

Every value is a 16-byte slot: a 64-bit int, float or reference, plus a tag telling the garbage collector whether it is a reference. A method's frame holds `this`, the parameters and the locals, followed by its operand stack. Arguments are pushed after the object, and the callee's frame starts at the object, so arguments are never copied.

| Group | Instructions |
|---|---|
| constants | `push n`, `push_0`..`push_5`, `fpush bits`, `ldc constant` |
| stack | `pop`, `dup`, `dup_x1`, `dup_x2`, `dup2` |
| locals | `load n`, `load_0`..`load_5`, `store n`, `store_0`..`store_5` |
| integers | `add sub mul div mod neg and or xor not shl shr` |
| floats | `fadd fsub fmul fdiv fmod fneg` |
| comparisons | `eq ne lt le gt ge`, `feq fne flt fle fgt fge` |
| conversions | `i2f f2i i2c r2i` |
| control | `jmp`, `jz`, `jnz`, `call method`, `callvirt method`, `ret`, `syscall n` |
| objects | `new class`, `getfield n`, `putfield n`, `getstatic n`, `putstatic n`, `instanceof class`, `checkcast class` |
| arrays | `newarray kind`, `aload`, `astore`, `baload`, `bastore` (char[]), `alen` |

`dup_x1`, `dup_x2` and `dup2` let `a[i] += x` and `o.f++` evaluate the array, index and object once.

## Native compiler

`chip-native` turns each bytecode method into an assembly function. Because the verifier proves the stack depth at every instruction, every stack entry gets a fixed place in the frame, addressed from `%rbx`. While compiling a basic block it keeps a virtual stack of constants, copies of locals, `%rax` and comparison flags, and only writes entries to memory at the end of the block or before something that can run the garbage collector. `load x; push 1; add; store x` becomes `movq x, %rax; addq $1, %rax; movq %rax, x`, and a comparison followed by a jump becomes `cmp` and one conditional jump.

A virtual call loads the object's class index, then the method from that class's vtable, and calls it. `instanceof` and casts compare the class index with the range of the class and its subclasses.

Null references, division by zero and stack overflow are caught by the hardware (an access to the unmapped first page, a divide fault and a guard region after the slot stack) and turned into the same runtime errors the interpreter reports.

The output is small: the runtime is compiled for size with each function in its own section, the linker drops what a program does not use, and the executable is linked without PIE and stripped. Typical sizes, dynamically linked against glibc:

| Program | Bytecode | Executable |
|---|---|---|
| `tests/fib` | 1.2 KB | 9 KB |
| `tests/objects` | 3 KB | 12.6 KB |
| `tests/md5` | 5.4 KB | 23.7 KB |
| `games/minicraft` | 70 KB | 199 KB |

A C "hello world" linked the same way is 5 KB. Native code runs a recursive `fib(32)` plus a 30 million iteration loop about 7 times faster than the interpreter.

# Self-hosting

`compiler/` is the compiler, `chipc`: about 4,400 lines of Chip.

| File | |
|---|---|
| `Main.chip` | command line, the pipeline |
| `Token.chip`, `Lexer.chip` | tokens, escapes |
| `Node.chip`, `Parser.chip` | syntax tree, recursive descent parser |
| `Loader.chip` | imports, each module once |
| `Type.chip`, `Scope.chip` | types, generics, overload resolution, local variables |
| `Checker.chip` | the semantic analyzer |
| `CodeGen.chip` | bytecode generation |
| `Optimizer.chip` | the peephole optimizer |
| `Program.chip`, `Opcode.chip` | assembly, the file format, the instruction set |

It is written in ordinary Chip with the standard library: `Vector<T>` and `Map<T>` for lists and tables, constants for node kinds and opcodes, `switch` for dispatching on them. Files, arguments and the environment come from `File` and `System`.

A compiler written in its own language needs a compiled copy of itself to start from. `bootstrap/chipc.bin` is that seed, chipc as an earlier version of itself compiled it, and `make` builds chipc from it in two stages:

```
chip run bootstrap/chipc.bin compiler/Main.chip -o build/stage1.bin   the seed compiles the compiler
chip run build/stage1.bin compiler/Main.chip -o chipc.bin             which compiles itself
chip run chipc.bin compiler/Main.chip -o stage3.bin                   and again: the same bytecode
chip-native chipc.bin -o chipc                                        natively
```

Stage 1 is the current compiler built by the old one, so `chipc.bin` is the current compiler built by itself, whatever the seed's version. The seed only has to be replaced, with `make seed`, when the compiler starts using a feature of the language the seed does not know, or when the bytecode format changes. `make bootstrap` and `make test` check that `chipc.bin` compiles itself to the same bytecode, and `make test` that the native `chipc` gives the same output as `chipc.bin` on the interpreter for every file in `tests/` and for both games. Compiling itself takes `chipc` about 0.22 s on the interpreter and 0.08 s natively.

`chipc` does not print bytecode; use `chip disasm` on its output. It does not verify its output either, the interpreter and `chip-native` do that when they load it.

Chip was first compiled by a compiler written in C, which `chipc` was a port of. It was removed once `chipc` could build itself; it is in the history up to commit 76c96dc.
