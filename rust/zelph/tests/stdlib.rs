// Copyright (c) 2025, 2026 acrion innovations GmbH
// Authors: Stefan Zipproth, s.zipproth@acrion.ch
//
// This file is part of zelph, see https://github.com/acrion/zelph and https://zelph.org
//
// zelph is offered under a commercial and under the AGPL license.
// For commercial licensing, contact us at https://acrion.ch/sales. For AGPL licensing, see below.
//
// AGPL licensing:
//
// zelph is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// zelph is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with zelph. If not, see <https://www.gnu.org/licenses/>.

//! A program that cannot reach zelph's standard library.
//!
//! The first IRI of a network imports the module `rdf` from the standard
//! library. A test program of this crate has no `stdlib` beside its
//! executable, and here `ZELPH_STDLIB` names an empty directory. The case
//! has a program of its own because `ZELPH_STDLIB` holds for the whole
//! process, and the other tests find the library of this checkout through
//! it.

use zelph::{Engine, ErrorKind};

/// A program meets the module `rdf` through an IRI, not through anything it
/// named, so the error says that the first IRI of a network imports the
/// module and where it was looked for. Every IRI tries again, instead of
/// being mapped through a table without the rows of `rdf`.
#[test]
fn an_iri_without_the_standard_library_names_the_module_and_where_it_was_looked_for() {
    // A machine with zelph installed holds the library in a directory that
    // every program searches, and the module is found there.
    let installed = ["/usr/local/share/zelph/rdf.zph", "/usr/share/zelph/rdf.zph"];
    if installed
        .iter()
        .any(|path| std::path::Path::new(path).exists())
    {
        eprintln!("zelph is installed on this machine, so its standard library is reachable");
        return;
    }

    let empty = std::env::temp_dir().join("zelph-rust-test-without-stdlib");
    std::fs::create_dir_all(&empty).unwrap();
    std::env::set_var("ZELPH_STDLIB", &empty);

    let z = Engine::with_output(|_, _, _| {}).expect("engine");
    for iri in ["http://example.org/a", "http://example.org/b"] {
        let error = z.iri(iri).unwrap_err();
        assert_eq!(error.kind(), ErrorKind::Runtime);
        assert!(
            error.message().contains(
                "The first IRI of a network imports the module rdf from the zelph standard library"
            ),
            "{}",
            error.message()
        );
        assert!(
            error.message().contains(empty.to_str().unwrap()),
            "{}",
            error.message()
        );
    }
    std::fs::remove_dir_all(&empty).ok();
}
