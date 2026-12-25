# Chip Programming Language

Chip is a compiled and interpreted programming language. The syntax was designed relatively close to JavaScript and Java but with some extra features.

The whole point of this project is to not only create a functioning compiler but to teach how compilers work in the simplest way possible.

The compiler uses a recursive descent parser to build a syntax tree, checks it, and generates bytecode for a register machine modeled on RISC-V. The bytecode can be run by the interpreter or compiled further to a native x86-64 Linux executable by `chip-native`.

Chip is self-hosting: its compiler, `chipc`, is written in Chip (`compiler/`) and compiles itself, starting from a seed binary of an earlier version of itself (see [Self-hosting](#self-hosting)). The virtual machine, the native compiler and the runtime are written in C.

Chip runs Minicraft, the game Markus Persson (Notch) wrote for Ludum Dare 22, ported from Java in `games/minicraft/` (see [Minicraft](#minicraft)), and Chipcraft, a world of blocks in the style of Minecraft that Chip draws by ray tracing, written from scratch, in `games/fps/` (see [Chipcraft](#chipcraft)).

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
entry method #0 Main.main()  (params 1, registers 7, 43 bytes)
    0000  li        r1, 0
    0003  li        r2, 1
    0006  li        r3, 0
    0009  j         L0022
  L000b:
    000b  li        r5, 0
    000e  mv        r6, r2
    0011  call      r5, #1  ; Console.writeln(int)
    0014  add       r4, r1, r2
    0018  mv        r1, r2
    001b  mv        r2, r4
    001e  addi      r3, r3, 1
  L0022:
    0022  li        r5, 10
    0025  blt       r3, r5, L000b
    0029  ret       r0
```

and natively to (`chip-native -S`, excerpt: `a`, `b` and `i` are in `%rsi`, `%rdi` and `%r8`, and come back from their slots after the call when they are needed)

```
	# 0014 add r4, r1, r2
	movq -112(%rbx), %rsi
	movq -96(%rbx), %rdi
	movq %rsi, %r9
	addq %rdi, %r9
	# 0018 mv r1, r2
	movq %rdi, %rsi
	# 001b mv r2, r4
	movq %r9, %rdi
	# 001e addi r3, r3, 1
	movq -80(%rbx), %r8
	addq $1, %r8
.L0_11:
	# 0022 li r5, 10
	# 0025 blt r3, r5, L000b
	cmpq $10, %r8
	jl .L0_4
	# 0029 ret r0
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
Builds Chipcraft, the ray traced world of blocks, `games/fps/fps`.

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

`editors/sublime-text/` has syntax highlighting for Sublime Text, see its README.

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

Objects and arrays are freed by a mark and sweep garbage collector. It runs when the memory allocated since the last collection grows past twice what was alive after it (8 MiB at least), or when the program calls `GC.collect()`. Objects of up to 512 bytes, most of them, come from free lists per size that the collector refills; bigger ones from `malloc`.

## syscall

Library code talks to the runtime with `syscall(number, arguments...) : type`. The syscalls are listed in `src/bytecode.h` and implemented in `src/runtime.c` and `src/runtime_window.c`: console and file I/O, sockets, the program's arguments and environment, clocks and sleeping, random numbers, the garbage collector, conversions between floats and text, and a window with keyboard events. Math has no syscalls: `libchip/Math.chip` computes everything in Chip.

## asm

`asm("instructions", operands...) : type` puts bytecode in an expression, like C's `__asm__`. The instructions are written the way `chip disasm` prints them and separated by `;` or newlines. `$1`, `$2`, ... are consecutive registers holding the operands, and `$0` is the register of the result, which the instructions have to write, unless the type is `void`. A name and a `:` in front of an instruction is a label, local to the asm.

```
int sum = asm("add $0, $1, $2", a, b) : int;
int bits = asm("mv $0, $1", 1.5) : int;          // a float and its IEEE 754 bits are the same 64 bits
int n = asm("li $0, 0; again: addi $0, $0, 1; blt $0, $1, again", 10) : int;
asm("syscall $1, 2", 'x') : void;                // putchar
```

Operands can be registers, immediates (decimal or `0x` hexadecimal), labels, syscall numbers and the array kinds `bytes` and `slots`. The instructions that name a method, class, field, static field or string are not available, since those numbers are the compiler's. The compiler checks the instructions and their operands and the verifier checks the program as always, but nothing checks types: the result is whatever the instructions leave in `$0`, as the type the asm declares. `Math.bits` and `Math.fromBits` in `libchip/Math.chip` are one `mv` each.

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
| `Window` | a window showing a framebuffer of `0xRRGGBB` pixels, scaled up: `open`, `draw`, `event` for keys and mouse buttons, `mouse` for the pointer's position and motion, `grab` to hide the pointer and keep it in the window for turning with the mouse, `fullscreen` to show it on the whole screen, `close`; `Key` names the keys and buttons. The window can be resized, and the framebuffer is scaled to the largest size that fits, keeping its shape. It uses X11 through libX11, loaded when the window opens |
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

# Chipcraft

`games/fps/` is Chipcraft, a world of blocks in the style of Minecraft, written in Chip from scratch: about 3,700 lines in 13 classes. Every frame is ray traced, one ray per pixel of a 320 x 180 framebuffer, which `Window` shows three times as large in a window that can be resized or made full screen. The textures are generated when the game starts; there are no image files.

```
$ make fps
$ games/fps/fps                 # or --scale 4, --seed 7 for another island, --fullscreen, --fps to print the frame rate
```

| Keys | |
|---|---|
| the mouse | look around |
| W A S D | walk; with Shift, sprint |
| space | jump; twice quickly, or F, to fly, and then space goes up and Shift down |
| left button | mine the block in the middle of the view: hold it until the block breaks |
| right button | put the block in hand against the side looked at, or eat the apple in hand |
| 1 to 9, the wheel | choose a slot of the hotbar |
| E, Tab | the inventory |
| F11 | full screen |
| Esc | pause; Q then quits |

The world is an island of 256 x 256 blocks, 128 high, in a sea that goes on to the horizon: beaches, rolling hills, valleys with lakes at sea level, forests and plains with oaks, a desert, mountains with bare stone faces and snow on top, and bedrock at the bottom. Mining gives the block, except that grass gives dirt, stone gives cobblestone and leaves now and then an apple; bedrock cannot be mined. Water flows into holes dug next to it below sea level. Blocks are never placed where the player stands. While the game plays, the mouse is grabbed for looking around; the inventory and the pause screen give the pointer back. In the inventory the left button picks up a stack, puts it down, adds it to a stack of the same item or swaps the two, and the right button picks up half a stack or puts down one item.

The player has 10 hearts of health and 10 drumsticks of food. Falls of more than 3 blocks hurt, except into water. Walking makes the player hungry, sprinting and jumping more so, and apples fill up again; with nearly full food the player heals, with none they starve. Dying shows a screen to respawn at the start, with the inventory kept.

How a frame is drawn, in `RayTracer.chip`:

- **Primary rays**: a ray per pixel from the eye, turned by the yaw and pitch of the view, walks the blocks with the 3D DDA of Amanatides and Woo: from the block it is in it steps into the neighbor whose side it crosses first, keeping the distance along the ray to the next side for each axis. The world is one `char[]` of 8 million blocks, and every column and every tile of 8 x 8 columns knows its highest block: the ray first walks the tiles the same way in 2D, crosses a tile it stays above in one step, and ends when it rises above the highest block of the world. A ray takes 6 to 11 steps from block to block on average, depending on the view, and a frame casts 75,000 to 100,000 rays, 1.3 to 1.8 per pixel with the shadow and water rays.
- **Textures**: where a ray hits a block, the point on the side it entered gives the texel, so 16 x 16 textures stay sharp at any distance. Leaves and glass have clear texels, and a ray that enters one goes on.
- **Light**: the sun lights the sides facing it, if a shadow ray from the point to the sun gets out without hitting anything; the leaves' holes let light through, so trees cast dappled shadows. The shadow rays of neighboring pixels aim a little apart around the sun in a 4 x 4 pattern, which softens the shadows' edges. The sky lights every side, the tops most, darkened in corners and crevices by ambient occlusion: each corner of a side is darker for each of the 3 blocks around it that are in front of the side, as in Minecraft's smooth lighting, blended across the side. Clouds drift over the sky and shade the ground under them.
- **Water**: a ray that hits the surface spawns two: one reflected off waves moving over the surface, which finds the sky, the clouds and the shore, and one on through the water to the bottom, faded with depth. Fresnel's law mixes them, so water reflects more at grazing angles. With the eye under water, everything fades into blue-green.
- **Sky and fog**: a gradient from the horizon up, the sun with a glow around it, and fog that fades everything into the sky's color from 56 blocks on to 176.

The world and the textures are made when the game starts, in about a tenth of a second natively. A frame takes about 10 milliseconds natively and about 100 milliseconds on the interpreter, `chip run games/fps/fps.bin`; the game runs at 60 ticks a second either way, drawing a frame after the ticks that are due. Neither the frames nor the ticks allocate anything: every buffer and every text on the screen is made at the start, and numbers are drawn digit by digit.

`fps --test <script>` plays without a window and prints the state every 60 ticks with a checksum of the frame; the script language is in `games/fps/Main.chip`. `make test` plays `tests/fps/script.txt` on the interpreter and natively, which must print the same as `tests/fps/expected.txt`: walking, looking around, mining, placing, the inventory, flying, falling, dying, eating, pausing, swimming. `fps --bench [frames]` times frames while turning around, after a script if `--test` comes first.

There is no sound: the runtime has no audio.

# Internals

```mermaid
graph TD
A["Lexer (Lexer.chip)"]
B["Parser (Parser.chip, Loader.chip)"]
C["Checker (Checker.chip, Type.chip, Scope.chip)"]
D["Code Generation (CodeGen.chip)"]
E["Code Optimizer (Optimizer.chip, Inliner.chip)"]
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
- **Checker**: resolves names, types and overloads, checks every expression, gives each variable a register of its method's frame and inserts the implicit conversions.
- **Code generation**: walks the tree and emits instructions with symbolic labels. Conditions compile to jumps (`&&`, `||` and `!` need no 0/1 values). Only methods reachable from `Main.main()` are generated.
- **Code optimizer**: jump threading, removal of unreachable code and of jumps to the next instruction, branches over a jump turned into the opposite branch, inlining of methods of up to 4 instructions, copy propagation and removal of instructions whose result nothing reads. Methods that inlining leaves without a call are dropped. A runtime error in inlined code names the method it was inlined into.
- **Verifier**: before a program runs or is compiled natively, every method is checked: operands are in range, jumps land on instructions, calls have their arguments inside the frame, and every register is written before it is read on every path.
- **Interpreter**: runs the verified bytecode, with threaded dispatch when built with GCC or clang, and runs `li` with a compare-and-branch or `mul` after it as one superinstruction.
- **Native compiler**: translates each method to x86-64 assembly (see below).
- **Runtime**: objects, the garbage collector and the syscalls, shared by the interpreter and native executables.

## Bytecode

The bytecode is for a register machine, modeled on RISC-V and kept as small: 60 instructions. Arithmetic takes registers or a register and an immediate (`add d, a, b`, `addi d, a, 5`), branches compare two registers (`blt a, b, L`) or one with zero (`beqz a, L`), and only loads and stores touch objects. There is no zero register and no separate float registers: a register holds an int, a float or a reference, like a local variable.

An instruction is an opcode byte followed by its operands, each a signed LEB128 number, so small operands take one byte and there is no limit on register numbers or immediates. Jump targets are byte offsets in the method. The file holds a method table (name, code range, parameter count, frame size in registers, virtual slot), the string constants, the class table, then the code; `src/bytecode.h` describes the layout and every instruction.

Every value is a 16-byte slot: a 64-bit int, float or reference, plus a tag telling the garbage collector whether it is a reference. A method's frame is its registers: `this`, the parameters, the local variables, then the temporaries the compiler uses. A call names its first argument register `b`: the arguments are in `b`, `b + 1`, ..., the callee's frame starts at `b`, and the result comes back in `b`. So arguments are never copied, and calling is a pointer bump, like the register windows of SPARC.

| Group | Instructions |
|---|---|
| constants and moves | `li d, n` (also float bits and null), `mv d, a`, `ldstr d, constant` |
| integers | `add sub mul div rem and or xor sll sra d, a, b`, `addi andi ori xori slli srai d, a, n`, `neg d, a` |
| comparisons | `seq sne slt sle d, a, b` (1 or 0; `a > b` is `slt d, b, a`) |
| floats | `fadd fsub fmul fdiv frem d, a, b`, `fneg d, a`, `feq flt fle d, a, b`, `i2f`, `f2i` |
| control | `j L`, `beq bne blt bge a, b, L`, `beqz bnez a, L`, `switch a, table`, `call b, method`, `callvirt b, method`, `syscall b, n`, `ret a` |
| objects | `new d, class`, `getfield d, o, n`, `putfield v, o, n`, `getstatic d, n`, `putstatic v, n`, `instanceof d, o, class`, `checkcast o, class` |
| arrays | `newarray d, length, kind`, `aload d, a, i`, `astore v, a, i`, `baload`, `bastore` (char[]), `alen d, a` |

Conversions that need no instruction of their own are immediates: `andi d, a, 255` makes a char, `xori d, a, -1` is `~a` and `addi d, a, 0` turns a reference into its address.

The class table lists every class with its parent, field count and vtable, depth first, so the classes extending a class come right after it and `instanceof` is one range check of the object's class index. Methods that a subclass overrides get a slot in the vtable; `callvirt` calls the method in the slot of the object's class, other calls are direct. Static fields are slots of their own, roots for the garbage collector.

The garbage collector scans every slot below the highest frame end so far, which each method raises when it starts. So a register is a root from the moment it is first written, and frames never have to be cleared: a dead register still holds a value the collector kept alive.

## Native compiler

`chip-native` turns each bytecode method into an assembly function. Every register has a fixed slot in the frame, addressed from `%rbx`, in the layout the interpreter uses, and values live in machine registers where that pays. The definitions of a register that reach the same uses form a web, and a linear scan over the webs' live ranges gives the ones used most, weighted by loop depth, one of 11 general or 14 xmm registers. A web that only ever holds numbers lives in its machine register alone. One that can hold a reference, which includes every parameter, also writes its slot whenever it lives across a call or is copied whole, so the collector still sees every reference. A call clobbers the machine registers: the numbers that live across it are saved to their slots before it, and after it every web waits in its slot until an instruction needs it in a register, or until a branch or a label.

The other webs live in their slots: an instruction loads its operands, computes in `%rax` or `%xmm0` and stores the result, unless only the next instruction reads it: then the result stays in the machine register, as an immediate, or in the flags. So `li t, 10; blt i, t, L` becomes `cmpq $10, i; jl L`, and `getfield t, o, f; add d, t, x` loads the field straight into `%rax`. A number goes to its slot together with its tag in one 16-byte store, so a load soon after, of the value or of the whole slot, takes its data straight from the store. The tags of registers that never hold a reference are cleared once when the method starts, and their stores skip the tag.

A virtual call loads the object's class index, then the method from that class's vtable, and calls it. `instanceof` and casts compare the class index with the range of the class and its subclasses. A `switch` jumps through a table.

Null references, division by zero and stack overflow are caught by the hardware (an access to the unmapped first page, a divide fault and a guard region after the slot stack) and turned into the same runtime errors the interpreter reports.

The output is small: the runtime is compiled for size with each function in its own section, the linker drops what a program does not use, and the executable is linked without PIE and stripped. Typical sizes, dynamically linked against glibc:

| Program | Bytecode | Executable |
|---|---|---|
| `tests/fib` | 1.3 KB | 8.9 KB |
| `tests/objects` | 3.1 KB | 12.1 KB |
| `tests/md5` | 6.9 KB | 23.2 KB |
| `games/minicraft` | 91 KB | 190 KB |
| `games/fps` | 55 KB | 126 KB |

A C "hello world" linked the same way is 5 KB.

## Performance

Against the stack machine Chip had before (commit 76c96dc), the games run less than half as many instructions on the register machine with the optimizer, and they run 2 to 2.7 times as fast on the interpreter and 1.2 to 1.5 times as fast natively. The fps figures are of Outpost 9, the first person shooter that `games/fps` held up to commit 2682901. Best of five runs, in seconds:

| | stack | registers |
|---|---|---|
| `tests/fps` script, interpreter | 4.06 | 1.51 |
| `tests/fps` script, native | 0.74 | 0.49 |
| `tests/minicraft` script, interpreter | 3.12 | 1.50 |
| `tests/minicraft` script, native | 0.61 | 0.49 |
| `chipc` compiling the compiler of 76c96dc, interpreter | 0.25 | 0.18 |
| `chipc` compiling the compiler of 76c96dc, native | 0.12 | 0.09 |

| Instructions executed | stack | registers |
|---|---|---|
| `games/fps --test "1G 2000A"` | 1,720.9 M | 750.9 M |
| `tests/minicraft` script | 2,197.4 M | 1,098.0 M |
| `tests/math` | 120.1 M | 17.1 M |
| `chipc` compiling the compiler of 76c96dc | 101.5 M | 79.5 M, 51.2 M with `-O0` |

What made the difference, measured with a sampling profiler:

- **Threaded dispatch** in the interpreter: every instruction jumps straight to the next one's code, instead of all of them sharing the jump of a `switch`, and register operands are byte offsets. The interpreter got 15 to 23% faster.
- **Superinstructions**: `li t, n` followed by a compare-and-branch or `mul` that reads `t` runs as one instruction of the interpreter. These pairs are a tenth of what the games run; 3 to 4% faster.
- **Small objects from free lists**: glibc's `malloc` and `free` took about a fifth of `chipc`'s time, as most objects are small. `chipc` got 23% faster natively.
- `tests/math` mostly gains from `Math.bits` and `Math.fromBits`, which are one `asm` instruction each.

Register code takes about 20% more bytes than stack code, as most instructions name three registers, but the native executables of the games are smaller.

### Native code

`chip-native` used to keep every register in its slot, loading and storing around each instruction. Keeping values in machine registers made the games run in half to three fifths of the time, on the same bytecode; best of 7 runs, against `chip-native` of commit 8623154:

| | slots | registers |
|---|---|---|
| `tests/minicraft` script | 0.49 s | 0.25 s |
| `tests/fps` script (Chipcraft) | 0.84 s | 0.47 s |
| Chipcraft frame, `fps --bench 120` | 16.5 ms | 9.9 ms |
| `chipc` compiling `compiler/` | 0.119 s | 0.102 s |
| `tests/math` | 10.9 ms | 6.9 ms |

- **Register allocation** by linear scan over webs (Chipcraft frame 16.4 to 11.1 ms, minicraft 0.49 to 0.30 s). Allocating whole bytecode registers instead of webs gave a 14.2 ms frame.
- **One store per number**: a value and its tag stored apart, 8 bytes and 1 byte, cannot be forwarded to a 16-byte load of the slot, which then waits for both stores to reach the cache. Callees copying arguments and callers copying results did that all the time (frame 11.1 to 9.9 ms, minicraft 0.30 to 0.26 s).
- **Loading registers after a call only when needed** (minicraft 0.25 to 0.24 s), which also makes the executables 2 to 3% smaller.

`chipc` gains least, as about half of its native time is the collector. Tried and dropped, as they gained nothing measurable: a static profile with branch probabilities instead of loop depth for the allocator's weights, raising the collector's stack end only on the paths that need it instead of in every prologue, clearing the register before `cvtsi2sd`, and storing constants in one store too. `chipc` already calls methods that nothing overrides directly, so class hierarchy analysis in `chip-native` found no virtual call left to turn into a direct one, and division by a constant is about half a percent of minicraft's time and none of a Chipcraft frame's, so it still uses `idivq`.

# Self-hosting

`compiler/` is the compiler, `chipc`: about 5,800 lines of Chip.

| File | |
|---|---|
| `Main.chip` | command line, the pipeline |
| `Token.chip`, `Lexer.chip` | tokens, escapes |
| `Node.chip`, `Parser.chip` | syntax tree, recursive descent parser |
| `Loader.chip` | imports, each module once |
| `Type.chip`, `Scope.chip` | types, generics, overload resolution, local variables |
| `Checker.chip` | the semantic analyzer |
| `Asm.chip` | the instructions of `asm` expressions |
| `Code.chip` | instructions with symbolic labels, the code of a method |
| `CodeGen.chip` | bytecode generation |
| `Optimizer.chip`, `Flow.chip`, `Inliner.chip` | the optimizer, liveness, inlining |
| `Program.chip`, `Opcode.chip` | assembly, the file format, the instruction set |

It is written in ordinary Chip with the standard library: `Vector<T>` and `Map<T>` for lists and tables, constants for node kinds and opcodes, `switch` for dispatching on them. Files, arguments and the environment come from `File` and `System`.

A compiler written in its own language needs a compiled copy of itself to start from. `bootstrap/chipc.bin` is that seed, chipc as an earlier version of itself compiled it, and `make` builds chipc from it in two stages:

```
chip run bootstrap/chipc.bin compiler/Main.chip -o build/stage1.bin   the seed compiles the compiler
chip run build/stage1.bin compiler/Main.chip -o chipc.bin             which compiles itself
chip run chipc.bin compiler/Main.chip -o stage3.bin                   and again: the same bytecode
chip-native chipc.bin -o chipc                                        natively
```

Stage 1 is the current compiler built by the old one, so `chipc.bin` is the current compiler built by itself, whatever the seed's version. The seed only has to be replaced, with `make seed`, when the compiler starts using a feature of the language the seed does not know, or when the bytecode format changes. `make bootstrap` and `make test` check that `chipc.bin` compiles itself to the same bytecode, and `make test` that the native `chipc` gives the same output as `chipc.bin` on the interpreter for every file in `tests/` and for both games. Compiling itself takes `chipc` about 0.25 s on the interpreter and 0.10 s natively.

`chipc` does not print bytecode; use `chip disasm` on its output. It does not verify its output either, the interpreter and `chip-native` do that when they load it.

Chip was first compiled by a compiler written in C, which `chipc` was a port of. It was removed once `chipc` could build itself; it is in the history up to commit 76c96dc.
