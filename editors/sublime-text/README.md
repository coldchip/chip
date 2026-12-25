# Chip for Sublime Text

Syntax highlighting for `.chip` files, for Sublime Text 4:

- keywords, the types `int`, `char`, `float` and `void`, class names and generic type arguments, casts like `<int>`
- class and method declarations, which Goto Symbol (Ctrl+R) lists, including `operator+` methods
- numbers in decimal, `0x` hexadecimal and `0b` binary, floats, strings and characters with their escapes
- constants in capitals, `this`, `super`, `null`, `true`, `false`, `syscall`
- the instructions inside `asm("...")`: mnemonics, the registers `$0`, `$1`, ..., labels and immediates

`Comments.tmPreferences` makes Ctrl+/ toggle `//` comments, and `Indentation Rules.tmPreferences` indents after `{`.

## Installing

Copy this folder into Sublime Text's `Packages` folder (Preferences > Browse Packages...) as `Chip`:

```
cp -r editors/sublime-text ~/.config/sublime-text/Packages/Chip                         # Linux
cp -r editors/sublime-text ~/Library/Application\ Support/Sublime\ Text/Packages/Chip   # macOS
```

On Windows the folder is `%APPDATA%\Sublime Text\Packages\Chip`. Files ending in `.chip` then open with the Chip syntax.

## Testing

`syntax_test_chip.chip` is a syntax test: with it open, Tools > Build runs its assertions, which check the scope of the marked characters. The syntax test needs the package folder to be named `Chip`.
