# Changelog

## Unreleased

- The mathematical functions are correctly rounded (IEEE 754-2019 § 9.2,
  CORE-MATH in Limba `19cb084`), and those of a `Float32` (`sin`, `cos`,
  `tan`, `arctan`, `exp`, `ln`, and `**` with a `Float32` exponent) are
  the functions of `Float32`, not those of `Float64` rounded again, which
  could be one unit off (§ 9.6); a power of `Float32` constants is folded
  the same way. `x ** n` with an integer `n` is the exact power rounded
  once to the type of `x` while `n` is exact in it (2^24 for `Float32`,
  2^53 for `Float64`); past that its sign is that of the exact power:
  `(-1.0) ** n` with an odd `n` past 2^53 is now -1.0, it was 1.0
  (§ 6.3). A NaN is tested by its class, not its bits. The run-time
  fingerprint is new: every `.lir` written before is refused. Built with
  Meri `87e58e6`.
- A typed constant whose whole value is its initial data is a `const`
  global of the IR (D153): the optimiser folds its reads at known
  places, an engine may keep it in read-only memory. One that the
  program fills at its start (a `BigInt` other than 0) is not. A C
  function never writes through a parameter of mode `in` (§ 10.4): one
  that does makes the program erroneous, so a constant given to C stays
  `const`. `test_luxia` runs the programs of `tests/run` that need no
  option, argument or unit with `lir_run` too, which stops on a write
  into a `const` global, and checks which globals are marked;
  `tests/run/const_tables` reads, passes, copies and compares such
  tables.
- A type takes at most 2^32 − 1 bytes (§ 3.7, § 3.9), as the IR now
  requires: an array with bounds known at compile time, a record, an
  array of arrays or of more indices, and an aggregate given to an open
  array, of 4 GiB or more, is L0029, computed on the bytes with every
  overflow checked. Arrays with computed bounds and those of `new` keep
  no such limit. Built with Limba `f55c380`.
- `test_luxia` checks the rules of the standard library on `stdlib/`:
  exported names in PascalCase, a name in two units only from a list and
  with `overload` in all, a name of the language only from a second list
  (`Files.Write`, `Files.ReadLine`, `Files.ReadBytes`, `Files.WriteBytes`),
  both lists checked both ways, only qualified names between the units,
  a program using every unit compiles under `no_external`, no warning.
  Each defective library of `tests/units/stdbad/` breaks one rule and
  must give its expected message. Two cases give L0072 to a unit named
  as a name of the language, of the program and of the library. The
  library of the tests in `tests/units/std/` is now `Texts`, not
  `Strings`.
- `x ** y` with a real exponent (§ 6.3): `y` of the type of `x`, chosen by
  the type of the exponent (`x ** 2` integer, `x ** 2.0` real); the IEEE
  754 `pow` with the same bits everywhere, no run-time error. Between
  constants the compiler computes what the run time would (§ 4.2), and a
  result no constant can be (an infinity, a NaN, −0.0) is L0029. `lx_gen`
  writes powers of reals, with real and integer exponents.
- `test_luxia` checks the names of the standard library against its
  document: every name an interface of `stdlib/` declares is described
  there, and every name described is declared (the document is a draft
  for now; it is published when approved).
- `luxia` finds the standard library by itself: without `--stdlib`, the
  directory `../../stdlib` from its own executable (through
  `/proc/self/exe`), if there; `--stdlib=` with nothing takes the library
  away.
- A unit cannot take a name of the language, whoever writes it, in the
  library or not (§ 9, § 11.3; L0072): the specification says so in
  both places.
- The unit `Files` of the standard library (step 4, stage 6), in
  `stdlib/files.luxia`: `Open` (`Access = (Reading, Writing,
  Appending)`), `Close`, `Flush`, `ReadLine`, `ReadBytes`, `Write`,
  `WriteLine`, `WriteBytes`, `Exists`, `Delete`; `File = new Int64`, a
  handle the runtime checks (`ProgramError`, invalid file handle); every
  error an `InputOutputError` with its reason. The library reaches the
  runtime with `external "runtime" name "f"` (L0109 outside the library,
  or when the profile does not fit the function): a call.rt, not C for
  `no_external`, not a value. The tests of `tests/run` take arguments
  (`<name>.args`).
- A unit may declare a name of the language at its own level (§ 9): the
  name written alone stays the language's everywhere, the unit's is
  reached only qualified, `Files.Write`; a use spelt as the unit's
  (`Write` for `write`) is L0022 with a note at the unit's declaration.
  Programs and routines still get L0023, and `str` everywhere.
- Built with Meri `c0df97a` and Limba `b8a1603`: an empty string made at
  run time is the handle 0 on every engine, never an object alive, as a
  `BigInt` 0 is; `raise E with m` keeps an empty `m`, which no longer
  turns into the text of a run-time error. The random programs compare
  the engines on what memory holds at the end (M4): the references to
  strings and to refs memory keeps and the blocks never freed, from
  `lir_run --check-mem` and `meri --live`, on every run whose entry
  returned, an exception taken too. No change of the front end or of the
  IR it writes.
- The random programs of the tests raise and take exceptions (step 4,
  stage 5): exceptions of the program and their families, try with
  branches, else, when var e:, finally, raise and raise;, jumps through
  a finally, statements of the program each in a try that prints what it
  took. They found three faults of the front end, fixed: a jump through a
  finally that declares its own computed array or try lost the ones of
  the jump's lists; a variable kept in a slot was saved by every try
  after its list ended; the routines under a handler were looked up by
  the node of their heading in an interface.
- Arrays whose length is known at run time are assigned whole (step 4,
  stage 4): an open `var` or `out` parameter, an array with computed
  bounds, `p^` of an array made by new, from any array the open parameter
  would take, an aggregate or a call; the lengths equal index by index,
  else `LengthError` (L0113 when both are known), the value read whole
  first. A positional aggregate of the wrong length for computed bounds
  is now a `LengthError` too. A scalar `var` parameter of a narrow
  subtype is checked at each read, as a component is.
- Exceptions (step 4 of Luxia 1, stage 3): `type E = exception(P)`,
  `raise E with m`, `raise;`, `try` with branches `when A, B var e:`,
  `when var e:`, `else` and `finally`; the occurrence `e.message`,
  `e.position`, `e.name` (qualified by its unit); `pragma
  restrictions(no_handlers)` and `luxia --restrict=no_handlers`, also
  through the calls into the library; diagnostics L0107-L0112. In the IR
  a branch is a switch on the identity, a `finally` is copied on every
  way out and a pad runs it before raising again; a variable assigned in
  a `try` and read after it lives in a slot, its definite assignment
  followed. Programs without `try` give the same IR as before.
- An array with computed bounds, and a block of the heap a comparison or
  an aggregate makes for a while, is freed when an exception leaves it:
  a pad frees it and raises again, made only in the routines an
  exception may cross on its way to a handler (computed on the tree,
  never fewer than Limba's set, checked by the tests). Programs without
  `try` give the same IR as before.
- An error at run time no handler takes is reported with the name of its
  exception: `luxia: IndexError: index out of range at prog.luxia:12:5`.
  Every module carries the table of the predefined exceptions.
- Specification of exceptions (step 4 of Luxia 1, code to follow):
  `type E = exception(P)`, `raise E with m`, `raise;`, `try ... except
  when A, B var e: ... else ... finally ... end`, the predefined families
  (`ConstraintError`, `StorageError`, `ProgramError`,
  `InputOutputError`), the occurrence (`e.message`, `e.position`,
  `e.name`), the message of an exception no handler takes with its name,
  arrays assigned whole with a length check (`LengthError`), the check of
  `var` parameters of narrow subtypes, `restrictions(no_handlers)`;
  diagnostics L0107-L0113.
- Adopts the one change of Meri's API (Meri `4906d68`): `meri_compile_begin`
  takes the options (none: the VM), `meri_env` is written with designated
  initialisers, and the result of a run is freed with `meri_result_free`.
  When the stacks of a run cannot be reserved, `luxia` now says so
  (`luxia: cannot reserve ... for the run: ...`, status 1) instead of
  reporting an out of memory trap.
- `lx_gen` writes routines nested in routines (variables of the routine
  without a value, assigned by the first nested routine) and procedural
  types: variables and a typed constant table of them, calls through
  them (nil stopping with 102), comparisons, conversions; its oracle
  follows them.
- § 11.5 and § 10.4 with procedural values: taking the value of a
  routine counts as a call of it there (where a typed constant is
  declared, for a constant); a call through a value of a type `T` is a
  call of every routine given as a value of `T` or of a type joined to it
  by a conversion; the circle of the initialisations and the chain of
  `restrictions(no_external)` show that step. A variable of a file given
  by address to a call through a value whose routines can write it is an
  alias (L0102). `tests/run/circle`.
- Procedural types (§ 3.15): `type Compare = function(a, b: Int32):
  Boolean;`, declared with a name only (L0106), types by name with a
  conversion between those of one profile (modes, types with their
  ranges, result; L0105). The name of a routine is a value where a
  procedural type is expected (L0103 elsewhere), the routine of the name
  with the profile of the type; nested, external and predefined routines
  are not values (L0104), a `str` added for a type is. A call through a
  value (`cmp(1, 2)`, `ops[i](n)`, `Pick()(1, 2)`) gives its arguments by
  position and stops on `nil` (trap 102) before them; `=` and `<>`
  compare routines. Routine values are constants: typed constants,
  default values, data of globals (relocations to functions); a constant
  of an interface may name a routine of the implementation. A routine
  given as a value is reached. `tests/run/procedures`.
- Nested routines (§ 8.9): a routine of a file declares routines among
  its declarations, one level deep, which see its parameters, constants,
  types and the variables declared before them, and call each other in
  any order. With `overload` a nested routine joins the routines of its
  name outside and hides the homograph; without it hides the name. What
  they name of the routine around them lives in one slot, its
  environment, whose address is their first hidden parameter; their
  names in the IR are `Outer/Nested`. A call of a nested routine reads
  what it may read before it assigns it and assigns what it assigns on
  every path that returns (§ 5.5, L0053 at the call); a variable of the
  routine given by address to a nested routine that can write it is an
  alias (L0102). A routine inside a nested one, a nested routine of C,
  an operator or a `str` nested are L0017, now of the semantic phase.
  `tests/run/nested` and `nested_names`.
- Aliasing (§ 8.1): a record or an array without a mode is always
  passed by address; one object given to a routine by two ways, one of
  which can change it, is an error where the text decides it (the same
  variable, field or constant element to a `var` or `out` parameter and
  another parameter by address; a variable of a file given by address
  to a routine that can write it, through its calls), code L0102; with
  indices computed at run time the call stands, and scalar `out`
  parameters go back from the left. External routines and the routines
  of the language are not judged. `lx_gen` writes no such call.
- § 11.3: `nil` and an aggregate, too, may become ambiguous when a unit
  adds a routine with `overload`. `tests/run/names` fixes the names in
  the IR of routines of one name and of operators.
- IR version 9 of Limba: the arithmetic of `UInt8`..`UInt64` uses the
  unsigned overflow operations of the IR (`uadd.ov`, `usub.ov`,
  `umul.ov`, trap 6) in place of its own checks; the sizes of pointers,
  strings and open arrays follow the width of a pointer of the module
  (`ptr_bits`, 64 on every target known). A read of freed memory with
  its check off is a wrong module for `lir_run`.
- `luxia` runs on Meri with exceptions in the VM: under AddressSanitizer
  it lets Meri handle the faults of a run, so an access the IR left
  unchecked (`--suppress=nil_check,dangling_check`) ends as a wrong
  module, not as a report of the sanitizer.
- `tests/run/badmem`: a field read through nil with its checks off ends
  as `luxia: wrong module: memory accessed with no check of nil`,
  status 1, after what was printed, in every variant.
- Overloading (§ 8.8): `overload`, routines told apart by the types of
  their parameters, a call to its only candidate (codes L0093-L0096,
  L0099, warning L0101), bodies found by their parameters, one name from
  the routines of several units, a routine hiding only the one with its
  parameters; in the IR the name of such a routine carries its
  parameters. `overload` is now a keyword: a program that used it as a
  name renames it.
- `str` for the types of a program (§ 9.4): `function str(v: Vec):
  String; overload;` beside the type; `write`, `writeln` and `str` use it
  wherever values of the type are, a width on the string it gives. Code
  L0100.
- `lx_gen` writes routines of one name (pairs told apart by their first
  parameter), operators on the records of the program and a `str` for
  some of them, called from the program; `test_luxia` verifies the IR of
  every program it runs, so that a wrong module is an error, not a
  crash.
- Operators defined by a program (§ 6.9): `function "+"(a, b: Vec): Vec`,
  unary and binary, with the type of an operand and valid wherever its
  values are; one with the operands of the predefined operator hides it,
  constants without a type keep the predefined one; `<>` is `not` of `=`;
  the `=` a program defines composes in records and arrays. Codes L0097,
  L0098.
- The specification (§ 9.1) says the sign of a negative real in fixed
  notation: `x:0:2` writes `-0.00` for −0.004 and for a negative zero,
  as the output already did; `tests/run/zero`.
- Typed constants and variables ready at once are the initial bytes of
  their globals (version 7 of Limba's IR, data and relocations), no
  longer stores at the start of `main`; a String is a relocation to an
  immortal string. Whatever the size of the global: a run of one value
  of 256 bytes or more is one element written once with its count (a
  fill of version 8 of the IR), zeros are not written, and `main` stores
  only a BigInt other than 0 (and fills in a loop a run whose element
  holds one); an element past 1 MiB is written element by element,
  each with the fills of its own runs. `lx_gen` gives half of the global records and arrays an
  aggregate of literals and prints them first; its oracle computes the
  mathematical functions with Limba's library, the bits of every engine.
- Arrays of more indices, `array[I, J] of T`, as in Ada (specification
  § 3.7.2): `a[i, j]`, laid out by rows as in C; `low(a, k)`,
  `high(a, k)`, `length(a, k)`; aggregates nested by index; open
  parameters of more indices, `array[I range <>, J range <>] of T`.
  Arrays of arrays stay a form of their own. Code L0092. `lx_gen` writes
  arrays of two indices.
- Arrays of more indices with computed bounds, made by
  `new(M range a..b, c..d)`, compared whole when their bounds are open or
  computed (the same lengths index by index, then the cells), and given
  aggregates when open. Not yet: an aggregate as the initial value of one
  with computed bounds (L0054). `lx_gen` writes them too.
- Fixed: comparing arrays of arrays as a whole made `luxia` refuse the
  program ("function 2 is not declared"): every comparison function is
  now declared before the first body is given.
- Arguments by name, `f(x => 1)`, and default values of parameters,
  `from: Int64 := 1` (specification § 8.6, § 8.7): those by position
  first, evaluated as written; a default value is a constant, only
  without a mode, on the last parameters, the same in an interface and
  its body. Codes L0086-L0091; `lx_gen` writes both.
- Every message of `luxia` begins with `luxia:`, also the diagnoses of
  no place and the line of the error limit, which said `limba:`; every
  program of Luxia gives its name to Limba (`limba_set_program`).
- `luxia --help` keeps the options of who programs in Luxia apart from
  those of who develops the compiler (`--emit`, `-o`, `--target`,
  `--verify`, `--stats`, `--skip`).
- The specification (§ 9.6): the mathematical functions give the same
  bits on every engine and platform, a `Float32` through `Float64`; they
  may change between versions only to become better, declared.
- Luxia gets a repository of its own, from Limba and Prabanta: the
  specification (`doc/luxia-0.md`), the diagnostics and the API of the
  front end (`doc/`, `include/limba/limba_luxia.h`); the front end
  (`src/front/`, into `libluxia.a`): sources, diagnostics, lexer, parser,
  types, scopes, semantic analysis, units, IR generation, random
  programs; `lx_gen`; the suites (`test_luxia`, `test_luxia_api`,
  `test_types`, `fuzz_luxia`, and `test_meri_api` from Meri) and their
  data (`tests/benchmarks`, with those of Meri that call C in `tests/benchmarks/c`,
  `tests/ffi`, `tests/units`, `tests/run`).
- `luxia` is the program of the language: what `prabanta` was (a source
  compiled and run in one process, by Meri, `-O1` by default), and with
  `--emit=lir|lit|tokens|ast` what `limba` did on a Luxia source (the IR
  written, or the tokens, or the tree, and nothing run), `-o`,
  `--target`, `--stats`, `--skip`. The options come before the source.
- `build.sh` builds Meri, which builds Limba, in the same variant, then
  `libluxia.a` and the programs; `test` runs the suites, the programs of
  `tests/run`, the benchmarks against `luxia --emit=lir` then `meri`,
  and the probes of the calls of C through `meri`.
