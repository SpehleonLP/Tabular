# Tabular

Writing a .tabular file: `../../src/TableHost/authoring.md` (from the engine repo: `src/TableHost/authoring.md`)

Tabular is a small relational store plus a compiler for table-driven state machines. Game data and behaviour live in typed tables, usually authored in `.tabular` files: bracket declarations with CSV rows beneath. A *machine* is a fixed query over those tables. It is proved total and conflict-free once, when it is prepared. After that, each instance steps it with no allocation, no name lookups and no generator state.

The core (`relation.cpp`) depends only on the standard library and Spehleon/lib's `Errors` and `Support`. The file reader and the CSV front end add only Tabular's own parsers. Every load (`BuildSchema`, `Load`, `LoadGrid`, `LoadCsv`, `ReadDocument`, `CheckMachine`, `Prepare`, `Bind`) fills the caller's `load_record` and answers success: a refusal is an entry that names the section, line and path segment at fault, and a load reports every fault it can read past. A script's run-time failure (a condition that cannot answer, a getter, a pick's bad input, an `Insert`) is a `tl::expected<T, ErrorContext>` or reaches `host_binding::report`. A caller's wrong call, such as an index out of range, asserts.

The library and test sources are listed in this directory's `CMakeLists.txt`, which the engine adds with `add_subdirectory`. Public headers are in `include/tabular/`. Everything in `src/` is internal.

---

## Layers

| Header | What it gives you |
|---|---|
| `relation.h` | Value types, schema building, `relation_store` (rows, owners, versions, lookups) |
| `grid.h` | `GridVersion`, a dense 2D keyed array stored as a table |
| `owner_handle.h` | An RAII handle that retracts an owner's rows when it is destroyed |
| `pick.h` | Interpreted picks over a table version: `PickBest`, `PickAll`, `PickOr`, `PickWeighted` |
| `draw.h` | `Draw(seed, site)`, stateless randomness |
| `document.h` | `.tabular` file reader: tables, grids, machines and rows |
| `rows_csv.h` | CSV front end for rows, pivoted rows and grids |
| `machine.h` | Machine definitions, `CheckMachine`, `Prepare` → `Machine` |
| `instance.h` | `Bind` → `Binding`, plus `instance`, `CreateInstance`, `Step`, `Rebind` and `Close` |

The usual pipeline:

```
file ──ReadDocument──► schema + create_machine[] (+ rows)
                              │
                     relation_store(schema)
CSV ──LoadCsv / LoadGridCsv──►│   (owners load and retract rows)
                              │
          Prepare(machine, store) ──► Machine      (proved against current versions)
          Bind(machine, host)     ──► Binding      (one getter per input, resolved once)
          CreateInstance(binding) ──► instance     (embedded in the host object; commands in Emitted())
          Step(instance, self, seed) ──► span<emitted>   (per tick; the commands this step emitted)
          machine.Stale(store)? → Prepare again → Bind → Rebind(instance) ──► span<emitted>
          Close(instance, self, seed) ──► span<emitted>  (the object leaves: its exit commands)
```

---

## Values

Every value is an 8-byte `cell` union (`i`, `d`, or `v[2]` floats). The column's `column_type` says which member is live:

| Type | Stored as | Notes |
|---|---|---|
| `Hash` | `i`, a CityHash32 widened without sign | Can be a key. In CSV, the text is hashed. Hash 0 and collisions within one load are refused. |
| `Flags` | `i`, 32 bits | Can be a key. A flags column with an `input` is the ranking column. |
| `Int` | `i` | Can be a key |
| `Double` | `d` | Never a key, because NaN and -0.0 break equality |
| `Vec2` | `v[2]` | Written `a..b` in CSV |
| `Band` | `v[2]`, half-open `[lo, hi)` | A condition on a declared input. An *edge* band fires on crossing into the band, not on being inside it. |
| `Condition` | host closure | At most one per table. Called with the object under test. It may fail, and a failure is never read as false. |
| `Command` | text | One s-expression list of commands, `((anim chew) (message food "eat"))`, or `()` for none. Only its shape is checked; the host interprets it. |
| `String` | interned `counted_string` | Can be a key, through `Find(text)`. Cannot be in an order. |

Every 32-bit value (hash or flags) is range-checked to `[0, 2^32)` on every path in.

---

## The relation store

`BuildSchema(span<create_table>)` validates the table declarations and returns an immutable `schema`. Tables are numbered by their position in the list. `relation_store(schema&&)` holds the live rows.

### Ownership

Every row records the `uint64_t` owner that contributed it. Reloading a contributor means retracting its owner and writing its rows again.

- **Mutable tables** take `Insert(insert_row)`, one row at a time.
- **Read-only tables** take only `Load(load_rows)`, which atomically replaces every row that owner has in that table.
- **Grids** take `LoadGrid(load_grid)`, which replaces the whole grid.
- `Retract(retract_owner)` removes an owner's rows from *every* table. It is never refused.
- `owner_handle` runs that retract from its destructor. It exists for crash-style cleanup, not for reloads. It is move-only, and there should be one handle per owner.

Each command adopts the closures it is given whether it succeeds or not. A refused command releases them, so the caller never has to.

### Versions

A versioned table is immutable once built and refcounted. Versioned tables are read-only tables, mutable `best` tables, and mutable tables that some best table's key domain reads from. Every change builds a whole new version, checks it, and only then swaps it in. A refusal leaves the current version untouched. `Version(table)` gives a reader a `counted_ptr<TableVersion const>` whose row numbers stay valid as long as it is held. `Generation(table)` changes exactly when the rows change.

Within equal order keys, a versioned table sorts rows by owner id and then by position within that owner's load. The result therefore does not depend on which owner wrote last. `LoadIndexOf(table, row)` returns a read-only table's row's position in its load, so a front end that finds a row at fault after the load can name the line its author wrote (a `cell_rows` row names its line with `line_of_row`).

### Ordering and lookups

- `(order cols.. [unique])` sets the row order. A unique order refuses a duplicate key instead of overwriting it, so two contributors claiming one key becomes a visible error.
- `Find(table, keyColumn, value | text)` is an index lookup on key columns. It is not a scan.
- `FindOrdered(table, prefix)` binary-searches the leading order columns.

The store is single-threaded. A `Load` or `Retract` that races with a `Version()` call from another thread is a data race.

---

## Picks: how a table answers a query

A table can declare `inputs`, which are named `Double` or `Flags` slots that bands and the ranking column read. It can also declare a `pick` policy. A picked table's key columns must be the leading columns of its order. A `pick_query` supplies key values, which select the *key run*, plus the input values in declaration order. The caller resolves names before calling; Tabular does not look anything up at pick time.

A row *holds* when every band contains its input, every edge band was crossed since the previous value, and the row's script condition returns true. Ranged inputs are clamped to `[lo, hi)`. A NaN in a ranged input, or a flags input wider than 32 bits, refuses the pick.

| Policy | Answer | Notes |
|---|---|---|
| `best` | One row | Ranked like animation's `LookupBest`: rows whose flags are all in the input first, then the larger `R & F`, then the larger `R`. Ties go to row order. A row that matches no input flag is skipped. The `R == 0` default is tried last. With no ranking column, rows are tried in row order. **May be mutable.** |
| `all` | Every holding row, in row order | Read-only. Not usable from a machine. |
| `or` | OR of the `output` flags column over holding rows | 0 when no row holds, so no default row is needed. Read-only. |
| `weighted` | One row drawn in proportion to a `Double` weight column | No inputs and no conditions. Uses `Draw(seed, site)`. Read-only. |
| `bridge` | The first holding row in row order | One key, the target. A flags column reading a flags input is a gate (any shared bit holds); one or two gates, and `(pick bridge <gate>)` names the wait gate. A hash column reading a hash input is the `from` condition; blank is any. Answers Hit, Pending or Miss; not proved total. Rows from several owners are tried in owner-id order and then row order, so a lower owner id wins where their conditions overlap without being equal. No bands, edges or conditions. Read-only. |

### Totality: what a best table guarantees

Each key of a `best` table declares a **domain** (`members`, another table's column, its own `rows`, or an open fall-through key), and a change that brings rows is refused unless the version it would publish is total over it, with no dead row and no overlap between owners. A bare `Retract` is never refused; a run outside the domain is an orphan, reported and never checked. A refusal puts an entry for every offending row in `record.validation`. The rules are `docs/definition.md`, "Key domains"; the proof runs on the flat run layout in `src/layout.h`, which a machine keeps as its compiled pick.

### Grids

A grid (`[grid g (rows r type) (columns c type) (cells type)]`) is a dense 2D array keyed by `Hash` or `Int` on each axis. Every cell must be filled. Its cells hold one value type, `String` or `Command`. It is loaded whole by one owner and read through `GridVersion` with `RowOf`, `ColumnOf` and `At`.

---

## Front ends

### The `.tabular` file (`document.h`)

`ReadDocument(text, record)` reads a file of bracket declarations into the caller's `load_record`, and goes on past a bad bracket or declaration so every fault is an entry; `ReadSchema` is the same, except that it refuses a file that declares machines or carries rows. A declaration is an s-expression in `[...]`, and the CSV lines beneath it are its rows. An unknown option fails the load, so a typo such as `uniqe` is never silently ignored. Every table a file declares is read-only: a reload loads a new version. A table that scripts insert into is built in C++ with `create_table` and `BuildSchema`.

```
[table grazer_brain
  (input energy double 0..1)
  (domain mode idle walk)
  (order mode)]
>mode, energy: band, next
idle,0..1,walk
walk,0..1,idle

[machine grazer
  (state mode hash (members idle walk) (initial idle))
  (input energy double 0..1)]
list,from,where,given,set,emit,overrides
step,grazer_brain,mode=state.mode,energy=input.energy,mode=next,,
```

A table's first body row is its **header**, and each cell declares one column: `>name` is a key, `>name?` a fall-through key, `^name` a band edge, `name: type` a typed column (a bare name is a hash), and `name = value` a column with a default (see Shorthand). `when` is a condition, `weight` a double, and `command` a command; a command cell that comes last is the suffix, every cell from it on read as one list of commands. A band, and a flags column that ranks, are named for the input they read. A table with a `weight` column and no `(pick ..)` is `weighted`.

With no `(pick ..)` a table is `best`. The bracket takes `(input name type [lo..hi] [cyclic])`, `(pick none|best|all)`, `(pick or col)`, `(pick weighted col)` or `(pick bridge [wait col])`, `(order cols.. [unique])`, `(domain key ..)` and `(pivot headers cells[: type])`. A pivot's header row is its keys, then its flag headers; the bracket declares its headers flags column and its cells column. A grid is `[grid g (rows r type) (columns c type) (cells type)]`. A machine's body is a CSV with the header `list,from,where,given,set,emit,overrides`; `where`, `given` and `set` cells are space-separated `name=source` pairs, and a non-blank `overrides` is the position of the clause it overrides in the same list.

Column types are `hash`, `flags`, `int`, `double`, `condition`, `command`, `vec2`, `string` and `band`.

A best table's key has its rows as its domain unless `(domain key a b ..)` lists its members or `(domain key table.column)` reads another table's column. A fall-through key's domain is open, so a `(domain ..)` for it is refused, and so is a fall-through key on a table that isn't `best`.

#### Shorthand

Shorthand is only an interface: the reader compiles it into the rows the explicit form could have written, and Tabular sees nothing else. A refusal in a compiled row names the line the author wrote.

- **A default.** A blank cell takes its column's default. A default naming one of the table's keys takes that row's key, so `next = mode` holds the state:
  ```
  >mode, next = mode, command      compiles to   mode,next,command
  idle, ,  (stand)                               idle,idle,(stand)
  walk, idle, (stop)                             walk,idle,(stop)
  ```
  A default on the last command column applies only to a row whose command cells are all blank.
- **A blank band** is its input's whole range; with `(input hp double -100..1000)`, a blank `hp` cell compiles to `-100..1000`. A blank band whose input has no range is refused, never filled with `0..0`. A blank edge is still no edge, and any other blank is left for the loader, as written.
- **`*` in a key cell** copies the row once per value of that key, where it is written: the key's `(domain ..)` members, or else the values the table's rows name for it, in the order they first appear. Two `*` give the product, the first key varying slowest. Defaults apply after expansion, so `next = mode` on a copy for `walk` is `walk`. A `*` row at the top beats each key's own rows. In a best table, a copy is dropped where an earlier row with the same keys and ranking flags already answers every input (no condition, no edge, every band the whole range), so a `*` row at the bottom yields to a key's own unconditional row and is the fallback of a key whose own rows are conditional. Rows written out are never dropped. A `*` on a key whose domain is another table's column is refused; list the members instead.
  ```
  [table t (domain mode idle walk) (order mode)]
  >mode, next = mode               compiles to   mode,next
  walk, idle                                     walk,idle
  *,                                             idle,idle
  ```
  (walk's copy of the `*` row is dropped: walk's own row answers first.)
- **`[fragment <table> (col v ..)..]`** adds rows to a table declared above it in the same file, after the table's own rows and earlier fragments; `*` and dropping run over that whole order. Its header names the table's columns, bare. A bracket constant `(col v)` sets a column on every row, `(col a b ..)` copies each row per value in that order, and `(key *)` copies it per key value as a `*` cell does. Columns it leaves out are blank, so the table's defaults and blank bands apply. A fragment of a grid or a pivot, of a table below it, or naming a column the table lacks is refused.
  ```
  [table brain (input hp double 0..1) (order mode)]
  >mode, hp: band, command
  [fragment brain (mode idle walk)]    compiles to   mode,hp,command
  command                                            idle,0..1,(look)
  (look)                                             walk,0..1,(look)
  ```

Machine sources are written as `state.<col>`, `left.<col>` (a bridge clause only: the value the column is leaving), `input.<name>`, `clause.<n>.<col>` (an earlier clause in the same list) or `(literal <text>)`.

### CSV (`rows_csv.h`)

Tables are authored in a spreadsheet, so all three loads share one RFC 4180 reader: a cell holding a comma, a double quote or a line break is quoted, with `""` for a quote inside, exactly as a spreadsheet saves it. `(message food "eat")` is saved as `"(message food ""eat"")"`.

**`LoadCsv(store, csv_rows)`** reads a header row that names every column once, in any order, and replaces the owner's rows atomically; `LoadCells` is its typing half for rows already read as `cell_rows`. A condition cell goes to the caller's `condition` compiler. The cell rules (trimming, skipped lines, per-type reading, blank cells, command lists and the suffix) are `docs/definition.md`, "First version", item 3.

**Pivoted loads** (`pivoted = true`) write the table as a grid. Key columns go down the side and flag headers go across the top. Each non-empty cell becomes one row. `flag_names` returns the bit → name mapping.

**`LoadGridCsv`** takes column keys from the header row and a row key from each line's first cell. Every cell is required. Command cells are read by the same rule.

---

## Machines

A `create_machine` declares the following:

- **State columns** (`Hash` with members, `Int` or `Double`), each with an initial value.
- **Inputs**, which the host supplies through getters. A table input is bound to a machine input of its own type, with one exception:

  | Machine input | Table input it can feed |
  |---|---|
  | `Hash` | a `Hash` key |
  | `Flags` | a `Flags` key or ranking input |
  | `Double` | a `Double` input (bands, with edges) |
  | `Int` | an `Int` key, or a `Double` input read by bands, so a count is a band such as `1..1e9` |

  An `Int` input converts to the double a band compares, exactly in float, the type a band compares in (|v| <= 2^24 = 16777216): a step that reads a value beyond that gives that input no value (the clause holds, and the host's report gets the refusal once) rather than rounding it into a neighbouring band. An edge band cannot read an `Int` input, since no previous double is kept for it; the load refuses it.
- Five **clause lists**: `create`, `entry`, `step`, `exit` and `bridge`. A clause reads one `best`, `or` or `weighted` table. It binds every key (`where`) and every table input (`given`) to a source. It writes value columns into state (`set`), and it can emit a Command column.

Clauses can only read *earlier* clauses in the same list, so each list is a DAG by construction. Entry, exit and bridge clauses may not write a hash state column, so entering a state never re-triggers itself. No ordinary key may read an earlier clause's fall-through key, since that can answer blank.

A step row's command is for staying, and a bridge is a transition's own clause that replaces a column's exit and entry (`docs/definition.md`, "The bridge list").

### Messages are the host's

Tabular has no message concept. The host dispatches a message to a **handler machine**, whose inputs are that message type's payload (read by getters from the message), and steps it once per message; a message with no handler goes to the object's script. A machine that branches on argument-free events keys on a fall-through key fed by a hash input the host fills for one step. Machines chain through state, as animation does: a handler writes a state column that another machine reads. A message a machine *sends* is just a command in a row's list.

Two host rules follow:

- A payload getter returns a neutral value when no message is in flight, and never fails then. Creation, `Rebind` and `Close` read every eager input too (a lazy input only when a clause reaches it), and a failure there would spend the input's once-per-instance report.
- The host resets a handler's payload and event inputs after the dispatch step. Tabular doesn't; an event left set fires its run again on every step.

An instance's own messages never come back into its own machine; the host routes a command's messages through the Mailbox.

### Hierarchy

A hierarchical state machine is an outer join, and can be written two ways that compile to the same thing:

- **One table**, with fall-through on the substate key: a substate with no row of its own falls through to the superstate's blank row.
- **Two tables**, with the `overrides` cell of the second clause set to `<n>`. The override directly follows the clause it overrides (position `n` in the same list), sets only columns that clause sets, and emits only if it emits; neither reads an `or` table. It runs only when its base answered, keyed on the state the base read. On a **hit** its sets and its emit replace the base's; with no emit column, the base's command stands. On a **miss** it writes, emits and reports nothing (outcome `Missed`), and the base answers alone. So the override table need not be total, as long as its keys keep their rows domain (a `(domain key ..)` member list is checked for totality when the table loads). Later clauses read the coalesced answer through the base; reading an override directly is refused. The two **give way level by level**: at each blanking of the base's fall-through keys the override is tried first, then the base, so the more specific row wins and the override wins a tie. Asleep, `wake` finds the superstate's `(rest, wake)` before the substate's `(rest, sleep, _)`; that is the one-table order with keys `(super, sub, kind)`. So the override falls through on each of the base's fall-through keys, from the same source, and its own fall-through keys give way first. Overrides are hierarchy within a package: a package can't see another's tables.

**Entry and exit run per column.** An entry or exit clause runs only when a state column its `where:` reads changed and no bridge hit on it. Clauses that read one another, and an override with its base, run as one group. Creation, `Rebind` and `Close` run their lists whole; none of them runs the bridge list.

### `Prepare(definition, store)`

`Prepare` first runs `CheckMachine` (names, types, arity and the rules above). Then it proves every clause against the store's *current* versions, over a domain narrowed by its sources:

- A hash state column closes the key to its members.
- An earlier best or weighted clause closes it to the values its rows can answer.
- A literal closes it to one value.
- Any other source keeps the table's declared domain.

Over that domain:

- A best clause must be total, with no dead rows and no overlap between owners.
- A weighted clause needs a run for every tuple.
- An or clause answers 0 for a tuple with no run.

Every hash a `set` can write must be a member of its state column.

The resulting `Machine` holds the versions it was proved against, so later store changes never reach it. `Machine::Stale(store)` reports whether any watched table's generation has moved. The optional report lists runs outside each clause's domain as orphans.

### `Bind(machine, host_binding)`

`host.resolve(name, why)` is called once per getter-fed input. It returns an `input_getter`, which is a function pointer, data and a release function, or nothing with `why` set to what is wrong with that input. This is the only place a name meets the host.

- `host.report(instance, table, row, error)` is optional. It receives each distinct failure **once per instance**.

Commands are not handed to the host through a callback; each run returns them.

The `Binding` is immutable and shared by every instance of a host object type.

### Instances

An `instance` is composited into the host object (never `new`ed) and is move-only; its buffers are sized at creation, so `Step` allocates nothing beyond a report's first occurrence.

- `CreateInstance(binding, id, seed, self)` runs `create` then `entry`; its commands are in `Emitted()`.
- `Step(instance, self, seed)` reads the inputs, runs `step`, then `bridge`, `exit` and `entry` when a hash state column changed, and returns a `span<emitted const>` (exit, bridge, step, entry, each in clause order). A clause that cannot answer holds; `Answer(list, clause)` says what each did (`clause_outcome`).
- `WouldRepeat` / `SkipIfRepeats` let a host leave out a step that would change and emit nothing.
- `Rebind(instance, newBinding, self, seed)` is hot reload: old exit, migration by name, new entry. It returns exit's commands then entry's, and holds the old binding until the instance's next run. An optional `migration` receives which columns were kept; with each command's `clause` and `Machine::EnteredOn(list, clause)` a host tells the commands that leave or enter a state from those of a state that goes on running.
- `Close(instance, self, seed)` runs the exit list when the host object leaves, and returns its commands.
- Edges compare against each input's previous value (`Edges` in the spec).

The rules for each are `docs/definition.md`, "Machines" and "Reload".

**The command runner is the host's.** A returned list is a program that runs over time: zero-tick commands, clips that take seconds, host commands like `:lock`/`:unlock`. The runner chases the machine's current state; if the machine moves on mid-list, the rest is cancelled, and with no bridge row the host simply cuts. Tabular knows nothing of any of it.

**Randomness** for a weighted clause is `Draw(seed, DrawSite(machine, list, clause))`, with no generator state; the host varies `seed` per instance and step.

**Provenance** is a debug aid (`TABULAR_PROVENANCE`, on in the Debug config): each instance keeps a ring of its last 16 clause picks (`instance::Provenance()`).

### Threading

Instances that share a `Binding` may step concurrently. The host's getters, conditions and report must then be safe to call that way. The store itself is single-threaded, but a stepping instance reads only the versions its `Machine` holds, never the live store.

---

## Tests and benchmarks

- `test/` holds the GoogleTest units (`*_gtest.cpp`). They are compiled into the host binary's test build through `cmake/sources_tests.cmake`.
- `bench/` holds the budget benchmarks. `RunBudgets` measures definition build, bind, instance creation, step cost per row and per machine, and insert, retract and query on mutable and best tables. It holds each number to a hard-coded budget.
  - `tabular-budgets [--scale S]` is the optimized driver. It exits 1 when a budget is broken and 2 when a workload fails to build. `scripts/test-tabular-budgets.sh` builds it.
  - The Debug test build runs the same code at small sizes, only to keep it compiling.

## Conventions you'll see in the code

- Commands (`create_table`, `load_rows`, `create_machine`, …) are **views**, valid only during the call that consumes them.
- `PascalCase` types (`TableVersion`, `Machine`, `Binding`, `GridVersion`) are heap-allocated and intrusively refcounted. `snake_case` types (`relation_store`, `instance`, `owner_handle`) are only ever composited into something else.
- Comments cite promise and rule numbers (P12–P17, R2–R6) from `docs/definition.md`, the spec this code was built against.
