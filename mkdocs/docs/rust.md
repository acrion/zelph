# The Rust Layer

Two crates live in `rust/` and sit on the [C ABI](capi.md):

| crate | what it is |
| --- | --- |
| `zelph-sys` | raw declarations, generated from `zelph_c.h` via bindgen during build time. It also builds the library and indicates its location. Nothing within it is safe, and nothing within it is hand-written. |
| `zelph` | safe API. Statuses are wrapped in `Result`, out-parameters are transformed into return values, strings are owned on both sides, and a compiled network borrows the engine it came from. |

Anyone developing a host application relies on `zelph`. `zelph-sys` is named in `Cargo.toml` as well, for the reason given below.

## What it covers, and what it does not

The same line as the C ABI: the part a host application needs – resolve names to nodes, assert facts, read them back, build lists and sets, compile a network out of the graph, evaluate it, train it, persist it. Rules, imports, display schemes and SPARQL stay in zelph's own language and in the REPL, where they are written once and read by anyone.

`Engine::rule` builds a rule from nodes created by the caller, mirroring the behaviour of `zelph_rule`, and adhering to the same limit: such a rule only contains values. Since its components were assembled before the invocation, none of them is marked as the rule's text, and any collection within them is a value that every firing references exactly as it stands, including variable members – refer to [The C ABI](capi.md#reasoning). Establishing a scope for building a rule's internal components via the C ABI is planned for future development. `Engine::fact` returns an error when encountering a membership in a collection belonging to a rule's own text or within a rule's condition set, just as `zelph_fact` does: a rule's text becomes immutable once the rule is written. It refuses the marking `(F ~ refuted)` on a ground fact too, because such a marking constitutes a refutation, which `Engine::refute` states, mirroring the behaviour of `zelph_refute`.

Two properties shape everything else:

- **A node is a stable number.** `Node` values remain consistent across function calls and throughout a save and load cycle. A named node takes the subsequent value from the engine’s node counter, and a saved file stores this number together with its associated names, ensuring the number holds for a graph loaded from that file, rather than for an engine constructing the same graph independently. A fact, a list, or a set constant *is* the hash of its parts, so two structurally identical constructions collapse into a single node within every engine, and the number assigned to a blank node is derived from a hash of its document and either its label or its ordinal. A value node, the node of a literal, takes the next number from a counter specific to it, and a saved file stores this number with the literal, so it holds for a graph loaded from that file; a program requests the node by its content using `Engine::literal`, which takes the lexical form as the string slice it is, including a U+0000 within it.
- **The engine is single-threaded, a compiled network is not.** `Engine` is neither `Send` nor `Sync`, and there is one per process. `Net` is both, and may be evaluated from many threads while another one trains it.

## Depending on it

There is no crates.io release yet, so a project points at a checkout:

```toml
[dependencies]
zelph     = { path = "../zelph/rust/zelph" }
zelph-sys = { path = "../zelph/rust/zelph-sys" }
```

**The second line is not redundant, and leaving it out costs an afternoon.** `zelph-sys` declares `links = "zelph"`, and cargo hands the variables such a crate publishes – among them `DEP_ZELPH_LIB_DIR` – to its *direct* dependents only. A binary that reaches `zelph-sys` through `zelph` alone never sees them, links without complaint, and fails at startup with `libzelph.so: cannot open shared object file`.

The binary crate also needs a `build.rs` consisting of three lines, because a shared library must be findable at run time and `cargo:rustc-link-arg` does not extend to a crate's dependents:

```rust
fn main() {
    if let Ok(lib_dir) = std::env::var("DEP_ZELPH_LIB_DIR") {
        println!("cargo:rustc-link-arg=-Wl,-rpath,{lib_dir}");
    }
    println!("cargo:rerun-if-env-changed=DEP_ZELPH_LIB_DIR");
}
```

A program that uses IRIs or literals also needs zelph’s standard library at run time: the first IRI of a network imports the module `rdf` from it, and the first literal asks about the IRI of its datatype ([The C ABI](capi.md#lifetime-and-threading)). The library is searched in the directory that `ZELPH_STDLIB` names, then as `stdlib` beside the program’s executable, as `../share/zelph` relative to it, and in `/usr/local/share/zelph` and `/usr/share/zelph` on systems other than Windows. A binary that cargo builds has no library beside it, so it names the `stdlib` directory of the checkout through `ZELPH_STDLIB`, just as the tests of this crate do.

## The build

`zelph-sys` builds zelph on each `cargo build` instead of simply detecting its presence. A stale library is the failure this prevents: it quietly invalidates each measurement based on it and nothing in the output conveys this.

| variable | effect |
| --- | --- |
| `ZELPH_BUILD_DIR` | the CMake build directory to employ and maintain. Default: `build-release` in the repository root. |
| `ZELPH_NO_BUILD` | set it to skip the CMake step, for a caller that builds zelph itself and knows the tree is current. |

## An example

```rust
use zelph::{Engine, Result};

fn main() -> Result<()> {
    let z = Engine::new()?;

    let socrates = z.resolve("Socrates")?;
    let is_a = z.resolve("~")?;
    let human = z.resolve("human")?;

    let fact = z.fact(socrates, is_a, &[human])?;
    assert!(z.exists(socrates, is_a, &[human])?);
    assert_eq!(fact, z.fact(socrates, is_a, &[human])?); // a fact is its hash

    assert_eq!(z.name(socrates)?.as_deref(), Some("Socrates"));
    Ok(())
}
```

A failure arrives as an `Error` carrying an `ErrorKind` and the engine's own message. `InvalidArgument` says the call itself was wrong and retrying it unaltered will not assist; `Runtime` says the engine reached the call and refused it; `Unknown` says the C ABI has grown a status this crate is not yet aware of.

## How it is tested

Three items operate in CI, and the third exists because the first two cannot reach it:

- `cargo test` across the workspace – the safe API from outside the crate, plus one test in `zelph-sys` that calls the generated declarations, which is what proves that bindgen, the header and the library still agree;
- `cargo doc` with warnings treated as errors, so a broken link in the documentation fails the build;
- `rust/downstream-check` – a crate that is deliberately **not** a workspace member. It depends on `zelph` by path the way an outside project does, produces a binary, and is run. A binary that links successfully but fails to locate its shared library during startup is exactly what a build-only check misses.

The library is also compiled with hidden symbol visibility, so what it offers matches what a Windows DLL offers. Everything the C ABI declares is fully exported; the Rust test suite runs against that setting.
