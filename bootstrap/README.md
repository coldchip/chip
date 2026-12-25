`chipc.bin` is the seed: chipc, the Chip compiler, compiled by an earlier
version of itself. `make` uses it to compile `compiler/`, then the result
compiles itself to `chipc.bin`. Replace it with `make seed` when the compiler
starts using a language feature this seed does not know, or when the
bytecode format changes.
