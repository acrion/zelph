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

use crate::error::{check, Error, ErrorKind, Result};
use crate::net::Net;
use crate::Node;

use std::ffi::{c_char, c_void, CStr, CString};
use std::marker::PhantomData;
use std::num::NonZeroUsize;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;
use std::ptr;

/// Which stream a line the engine emitted belongs to.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Channel {
    Out,
    Error,
    Diagnostic,
    Prompt,
}

impl Channel {
    fn from_raw(value: i32) -> Channel {
        match value {
            v if v == zelph_sys::zelph_channel::ZELPH_CHANNEL_ERROR as i32 => Channel::Error,
            v if v == zelph_sys::zelph_channel::ZELPH_CHANNEL_DIAGNOSTIC as i32 => Channel::Diagnostic,
            v if v == zelph_sys::zelph_channel::ZELPH_CHANNEL_PROMPT as i32 => Channel::Prompt,
            _ => Channel::Out,
        }
    }
}

/// How a hidden layer's pre-activation becomes its activation.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Activation {
    /// `max(0, x)`, and what every net compiled before this option existed
    /// was trained with.
    Relu = 0,

    /// `max(0.01 x, x)`. The gradient is never exactly zero - which matters
    /// because with a plain ReLU a hidden layer whose every unit is negative
    /// for every input has an output of exactly 0 AND a gradient of exactly
    /// 0. That state is absorbing: no further training can leave it, and a
    /// small online-trained net can walk into it and stay there.
    LeakyRelu = 1,
}

/// The kind of node an id refers to, as [`Engine::kind`] answers it.
///
/// The kind is read from the id alone. A kind that this version of the crate
/// does not know yet is reported as an error, never as one of these.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
#[non_exhaustive]
pub enum Kind {
    /// A node that takes its id from the node counter: a named node, a core
    /// node, and any other node numbered by the counter, such as a collection
    /// built as data or a node that a rule creates for a fresh variable.
    Named,

    /// A blank node, as provided by [`blank`](Engine::blank) and
    /// [`blank_at`](Engine::blank_at).
    Blank,

    /// A value node, the node associated with an RDF literal, as provided by
    /// [`literal`](Engine::literal).
    Literal,

    /// A node whose identifier corresponds to the hash of its parts:
    /// a statement or a set constant.
    Fact,

    /// A variable.
    Variable,

    /// Rule text: a set pattern written beyond the scope of a rule.
    SetPattern,

    /// Rule text: the term a firing rule builds for a collection within its
    /// text.
    Recipe,

    /// Rule text: a collection belonging to a rule, either written within the
    /// rule's text or built for the rule by a rule that writes rules.
    Template,
}

impl Kind {
    fn from_raw(value: i32) -> Option<Kind> {
        use zelph_sys::zelph_kind as raw;
        Some(match value {
            v if v == raw::ZELPH_KIND_NAMED as i32 => Kind::Named,
            v if v == raw::ZELPH_KIND_BLANK as i32 => Kind::Blank,
            v if v == raw::ZELPH_KIND_LITERAL as i32 => Kind::Literal,
            v if v == raw::ZELPH_KIND_FACT as i32 => Kind::Fact,
            v if v == raw::ZELPH_KIND_VARIABLE as i32 => Kind::Variable,
            v if v == raw::ZELPH_KIND_SET_PATTERN as i32 => Kind::SetPattern,
            v if v == raw::ZELPH_KIND_RECIPE as i32 => Kind::Recipe,
            v if v == raw::ZELPH_KIND_TEMPLATE as i32 => Kind::Template,
            _ => return None,
        })
    }
}

/// The literal represented by a value node, as answered by
/// [`Engine::literal_parts`].
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct LiteralParts {
    /// The lexical form, exactly as the node was created with it. It may hold
    /// any character, including U+0000.
    pub lexical: String,

    /// The IRI associated with the datatype.
    pub datatype: String,

    /// The lowercase language tag, which only a language-tagged string
    /// possesses.
    pub lang: Option<String>,
}

type OutputCallback = Box<dyn FnMut(Channel, &str, bool)>;

/// A zelph instance: the graph, and the networks compiled out of it.
///
/// **One per process.** The C ABI refuses a second one while the first is
/// alive, because the script engine underneath keeps a process-wide instance
/// pointer. `Engine` is deliberately neither `Send` nor `Sync`: graph
/// mutation belongs to the thread that created it, exactly as it does in the
/// Janet host. What *is* shareable is a compiled [`Net`], which is where a
/// parallel search needs to reach.
pub struct Engine {
    raw: *mut zelph_sys::zelph_engine,

    // Kept alive for exactly as long as the engine can call it. The Box is
    // what gives the closure a stable address to hand to C.
    _output: Option<Box<OutputCallback>>,

    // Neither Send nor Sync, and stated rather than inherited.
    _not_thread_safe: PhantomData<*const ()>,
}

impl Engine {
    /// Create an engine that writes to the process's standard streams.
    pub fn new() -> Result<Engine> {
        Engine::create(None)
    }

    /// Create an engine that hands every line it emits to `output` instead.
    ///
    /// This is what a host with its own protocol on stdout needs - a chess
    /// engine speaking UCI, say, for which an unexpected line is a protocol
    /// error rather than a diagnostic.
    pub fn with_output<F>(output: F) -> Result<Engine>
    where
        F: FnMut(Channel, &str, bool) + 'static,
    {
        Engine::create(Some(Box::new(Box::new(output))))
    }

    fn create(output: Option<Box<OutputCallback>>) -> Result<Engine> {
        let mut raw: *mut zelph_sys::zelph_engine = ptr::null_mut();

        let (callback, user_data): (zelph_sys::zelph_output_fn, *mut c_void) = match &output {
            Some(boxed) => (
                Some(output_trampoline),
                &**boxed as *const OutputCallback as *mut c_void,
            ),
            None => (None, ptr::null_mut()),
        };

        check(unsafe { zelph_sys::zelph_engine_create(callback, user_data, &mut raw) })?;

        Ok(Engine {
            raw,
            _output: output,
            _not_thread_safe: PhantomData,
        })
    }

    /// Resolve a name to its corresponding node within the engine's current
    /// language, creating the node if it has not yet been created.
    ///
    /// A named node at creation acquires the next id from the engine's node
    /// counter, making its number independent of the name. The same name
    /// yields the same number for as long as this engine remains active, and
    /// once more after a [`load`](Engine::load) of the file a graph was saved
    /// to, because the file preserves names alongside their nodes. A
    /// different engine constructing the same graph independently might
    /// assign the name a different number: what identifies the node across
    /// engines is its name, not its id. A statement is the hash of its parts,
    /// so over the same nodes it is the same node in every engine.
    pub fn resolve(&self, name: &str) -> Result<Node> {
        self.resolve_impl(name, None)
    }

    /// As [`resolve`](Engine::resolve), but binds the name to an explicit
    /// language rather than to the current one.
    pub fn resolve_in(&self, name: &str, lang: &str) -> Result<Node> {
        self.resolve_impl(name, Some(lang))
    }

    fn resolve_impl(&self, name: &str, lang: Option<&str>) -> Result<Node> {
        let name = cstring(name)?;
        let lang = lang.map(cstring).transpose()?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_resolve(
                self.raw,
                name.as_ptr(),
                lang.as_ref().map_or(ptr::null(), |l| l.as_ptr()),
                &mut node,
            )
        })?;

        Ok(Node(node))
    }

    /// The blank node that the document of this `identity` names by `label`,
    /// created if the graph does not already contain it.
    ///
    /// The identifier of a blank node is derived solely from the two strings
    /// and from nothing else: the same pair gives the same node within this
    /// engine and across every other, and two documents never share a blank
    /// node, even if both use the same label. The label is taken as given
    /// and not held to the form a script writes.
    pub fn blank(&self, identity: &str, label: &str) -> Result<Node> {
        let identity = cstring(identity)?;
        let label = cstring(label)?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_blank(self.raw, identity.as_ptr(), label.as_ptr(), &mut node)
        })?;

        Ok(Node(node))
    }

    /// The blank node that the document of this `identity` writes without a
    /// label, as its anonymous node number `ordinal`, counted starting from
    /// 0. Created as [`blank`](Engine::blank) creates one; no label gives the
    /// same node.
    pub fn blank_at(&self, identity: &str, ordinal: u64) -> Result<Node> {
        let identity = cstring(identity)?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_blank_at(self.raw, identity.as_ptr(), ordinal, &mut node)
        })?;

        Ok(Node(node))
    }

    /// The node of an IRI, created when the graph does not yet hold it.
    ///
    /// The specific node in question is determined by the namespace table of
    /// the engine. When one of its rows applies to the IRI, it is the node
    /// that row names in its language: with the rows registered by the
    /// module `rdf`, `http://www.wikidata.org/entity/Q42` is the node named
    /// `Q42` in `wikidata`. Every other IRI is the node named by the full
    /// IRI in the language `<iri>`. The first call with an IRI outside
    /// `https://zelph.org/ns#` imports the module `rdf` from the standard
    /// library, which a program that uses IRIs makes reachable: as the
    /// directory `stdlib` beside its executable, or through `ZELPH_STDLIB`.
    /// An IRI never is a core node, and an IRI
    /// from the namespace `https://zelph.org/ns#`, which belongs to the
    /// engine, is either a name within the engine's vocabulary or is
    /// refused.
    ///
    /// `iri` denotes the absolute IRI, excluding angle brackets; a text that
    /// is none is refused.
    pub fn iri(&self, iri: &str) -> Result<Node> {
        let iri = cstring(iri)?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe { zelph_sys::zelph_iri(self.raw, iri.as_ptr(), &mut node) })?;

        Ok(Node(node))
    }

    /// The canonical IRI of a node, or `None` if the node lacks one: its
    /// name in the language `<iri>`, or the namespace from a row of the
    /// namespace table followed by the rest of its name in the language of
    /// that row. [`iri`](Engine::iri) gives the node again for it. When
    /// multiple IRIs name the node, the answer is the one that comes first
    /// in the order of its bytes.
    pub fn iri_of(&self, node: Node) -> Result<Option<String>> {
        let mut text: *mut c_char = ptr::null_mut();

        check(unsafe { zelph_sys::zelph_iri_of(self.raw, node.0, &mut text) })?;

        if text.is_null() {
            return Ok(None);
        }

        let iri = unsafe { CStr::from_ptr(text) }.to_string_lossy().into_owned();
        unsafe { zelph_sys::zelph_string_free(text) };
        Ok(Some(iri))
    }

    /// The value node of an RDF literal, created when the graph does not yet
    /// hold it: the node of a lexical form, a datatype, and, for a
    /// language-tagged string, a tag.
    ///
    /// The same three always give the same node within a network. The lexical
    /// form is compared byte for byte and never brought into a canonical form,
    /// so `"01"` and `"1"` of the same datatype represent two distinct nodes;
    /// it is passed as the slice it is and may hold any character, including
    /// U+0000. `datatype` is the absolute IRI of the datatype without angle
    /// brackets, such as `http://www.w3.org/2001/XMLSchema#date`, and a plain
    /// string has `http://www.w3.org/2001/XMLSchema#string`. `lang` is given
    /// exactly for the datatype
    /// `http://www.w3.org/1999/02/22-rdf-syntax-ns#langString` and is kept in
    /// lowercase.
    ///
    /// No node is created for the datatype: its node is the node associated
    /// with its IRI, which [`iri`](Engine::iri) or a statement brings. The
    /// namespace table is consulted regarding the datatype in the same way
    /// that `iri` asks it about an IRI, so whatever `iri` says about the
    /// module `rdf` and the standard library holds true here as well. A
    /// datatype that is not an absolute IRI or one to whose IRI `iri` would
    /// give no node (an IRI under `https://zelph.org/ns#` that names nothing
    /// of the engine's vocabulary), a tag that is malformed, a tag given with
    /// a datatype other than
    /// `http://www.w3.org/1999/02/22-rdf-syntax-ns#langString`, and that
    /// datatype lacking a tag are all refused via [`ErrorKind::Runtime`]. An
    /// empty tag counts as no tag. A value node carries no name, and
    /// [`fact`](Engine::fact) refuses it as a predicate.
    ///
    /// Refused in the same way are a lexical form of more than 256 MiB, which
    /// no chunk of the value section of a file holds, and the creation of a
    /// node in a graph that does not know every literal of the file it was
    /// loaded from: after a load that left chunks of the value section out,
    /// after a load that was refused once it had discarded the graph before
    /// it, and while the graph holds a value node without its text. A literal
    /// whose node such a graph holds with its text is found there all the
    /// same.
    pub fn literal(&self, lexical: &str, datatype: &str, lang: Option<&str>) -> Result<Node> {
        let datatype = cstring(datatype)?;
        let lang = lang.map(cstring).transpose()?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_literal(
                self.raw,
                lexical.as_ptr().cast::<c_char>(),
                lexical.len(),
                datatype.as_ptr(),
                lang.as_ref().map_or(ptr::null(), |l| l.as_ptr()),
                &mut node,
            )
        })?;

        Ok(Node(node))
    }

    /// The literal represented by a value node, or `None` for a node that is
    /// not a value node: what [`literal`](Engine::literal) was given, with the
    /// tag in lowercase. `literal` gives the node once more for it. A value
    /// node that a load left without its text answers `None` as well.
    pub fn literal_parts(&self, node: Node) -> Result<Option<LiteralParts>> {
        let mut lexical: *mut c_char = ptr::null_mut();
        let mut length: usize = 0;
        let mut datatype: *mut c_char = ptr::null_mut();
        let mut lang: *mut c_char = ptr::null_mut();

        check(unsafe {
            zelph_sys::zelph_literal_parts(
                self.raw,
                node.0,
                &mut lexical,
                &mut length,
                &mut datatype,
                &mut lang,
            )
        })?;

        if lexical.is_null() {
            return Ok(None);
        }

        // The lexical form is read along with its length: a zero byte inside
        // it counts as one of its characters.
        let parts = unsafe {
            LiteralParts {
                lexical: String::from_utf8_lossy(std::slice::from_raw_parts(
                    lexical.cast::<u8>(),
                    length,
                ))
                .into_owned(),
                datatype: CStr::from_ptr(datatype).to_string_lossy().into_owned(),
                lang: (!lang.is_null()).then(|| CStr::from_ptr(lang).to_string_lossy().into_owned()),
            }
        };
        unsafe {
            zelph_sys::zelph_string_free(lexical);
            zelph_sys::zelph_string_free(datatype);
            zelph_sys::zelph_string_free(lang);
        }
        Ok(Some(parts))
    }

    /// The kind of node that `node` is. The answer is read from the id
    /// alone, so the node need not be present in the graph.
    pub fn kind(&self, node: Node) -> Result<Kind> {
        let mut kind: i32 = 0;

        check(unsafe { zelph_sys::zelph_node_kind(self.raw, node.0, &mut kind) })?;

        Kind::from_raw(kind).ok_or_else(|| {
            Error::new(
                ErrorKind::Runtime,
                format!("zelph_node_kind answered {kind}, a kind this version of the crate does not know"),
            )
        })
    }

    /// Assert the fact `(subject predicate object...)` and return its node.
    ///
    /// A membership (`in`) within a collection of a rule's text is rejected
    /// via [`ErrorKind::Runtime`], regardless of whether the member is
    /// already there: the condition set [`rule`](Engine::rule) returns, or
    /// a collection a rule written in zelph's language holds as its own. A
    /// rule's text remains immutable once the rule is written.
    ///
    /// The marking `(F ~ refuted)` applied to a ground fact F is
    /// rejected via [`ErrorKind::Runtime`] as well: it constitutes
    /// a refutation, which [`refute`](Engine::refute) states.
    ///
    /// A `=>` fact whose consequence writes a fact with a predicate that no
    /// condition binds, which [`rule`](Engine::rule) refuses, is permitted
    /// here, because a generator's inner rule maintains this form until the
    /// generator holds it: the next [`run`](Engine::run),
    /// [`run_once`](Engine::run_once), [`run_delta`](Engine::run_delta), or
    /// [`save`](Engine::save) checks it first, and if it remains a rule in
    /// force, removes it and fails with [`ErrorKind::Runtime`] without running
    /// or writing the file. The following run or save proceeds. A rule that
    /// [`mention`](Engine::mention) recorded is checked in the same way once
    /// this call claims it into force, and its rejection retracts only the
    /// claim: the rule persists as a mention.
    pub fn fact(&self, subject: Node, predicate: Node, objects: &[Node]) -> Result<Node> {
        let mut fact: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_fact(
                self.raw,
                subject.0,
                predicate.0,
                objects.as_ptr().cast(),
                objects.len(),
                &mut fact,
            )
        })?;

        Ok(Node(fact))
    }

    /// State that the fact `(subject predicate object...)` does NOT hold, as
    /// `¬(F)` does on its own line, and return its corresponding node.
    ///
    /// The fact fails to satisfy any subsequent query, and asserting it is
    /// rejected. A fact that the graph claims is rejected via
    /// [`ErrorKind::Runtime`]; a statement which a rule recorded solely as its
    /// pattern may be refuted, and refuting a fact that was already refuted
    /// has no further effect. The marking `(F ~ refuted)` is not subject to
    /// refutation and is rejected through [`ErrorKind::Runtime`].
    pub fn refute(&self, subject: Node, predicate: Node, objects: &[Node]) -> Result<Node> {
        let mut fact: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_refute(
                self.raw,
                subject.0,
                predicate.0,
                objects.as_ptr().cast(),
                objects.len(),
                &mut fact,
            )
        })?;

        Ok(Node(fact))
    }

    /// Write the fact `(subject predicate object...)` without asserting it,
    /// and return its node: a mention.
    ///
    /// A fact newly introduced is marked as written down, meaning that
    /// neither a query nor a rule condition takes it as data until
    /// [`fact`](Engine::fact), a firing, or a typed statement claims it; a
    /// fact that existed before remains unchanged, including one that was
    /// asserted.
    ///
    /// A rule written in this way, a `=>` fact over a condition and a
    /// consequence, constitutes a mention too: it is not in force until
    /// [`fact`](Engine::fact) or a typed rule claims the identical rule.
    pub fn mention(&self, subject: Node, predicate: Node, objects: &[Node]) -> Result<Node> {
        let mut fact: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_mention(
                self.raw,
                subject.0,
                predicate.0,
                objects.as_ptr().cast(),
                objects.len(),
                &mut fact,
            )
        })?;

        Ok(Node(fact))
    }

    /// Build a cons list; the first element becomes the outermost cell.
    ///
    /// Structurally identical lists are one node, which is what makes a
    /// structure usable as an identifier without anyone agreeing on one.
    pub fn list(&self, elements: &[Node]) -> Result<Node> {
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe {
            zelph_sys::zelph_list(self.raw, elements.as_ptr().cast(), elements.len(), &mut node)
        })?;

        Ok(Node(node))
    }

    /// The subject, the predicate and the objects of a fact - the inverse of
    /// [`fact`](Engine::fact).
    ///
    /// A statement is a node here, so one that was stored, or that arrived
    /// from a query, can be read back instead of being remembered.
    ///
    /// The objects return in no defined sequence: a fact’s objects are a
    /// set, and `(S P a b)` indicates merely that both serve as objects of
    /// the same statement. In cases where sequence matters, a list is used.
    pub fn fact_parts(&self, fact: Node) -> Result<(Node, Node, Vec<Node>)> {
        let mut count: usize = 0;

        // Capacity 0 is the size question; a fact with no objects does not
        // exist, so the empty response cannot happen here.
        match check(unsafe {
            zelph_sys::zelph_fact_parts(
                self.raw,
                fact.0,
                ptr::null_mut(),
                ptr::null_mut(),
                ptr::null_mut(),
                &mut count,
            )
        }) {
            Err(e) if e.kind() != ErrorKind::BufferTooSmall => return Err(e),
            _ => {}
        }

        let mut subject = Node(0);
        let mut predicate = Node(0);
        let mut objects: Vec<Node> = vec![Node(0); count];

        check(unsafe {
            zelph_sys::zelph_fact_parts(
                self.raw,
                fact.0,
                &mut subject.0,
                &mut predicate.0,
                objects.as_mut_ptr().cast(),
                &mut count,
            )
        })?;

        objects.truncate(count);
        Ok((subject, predicate, objects))
    }

    /// The elements of a cons list, in sequence - the inverse of
    /// [`list`](Engine::list).
    ///
    /// This is what enables a structure to function as a *stored* identifier
    /// rather than merely as a key: a caller that detects `<a b c>` within a
    /// graph it loaded can retrieve what it is composed of, without having
    /// maintained a table alongside the file.
    ///
    /// The empty list contains no elements. A node that is not a list
    /// constitutes an error and is not an empty answer, because half a
    /// structure is not one.
    pub fn elements(&self, list: Node) -> Result<Vec<Node>> {
        let mut count: usize = 0;

        // Capacity 0 is the size question, precisely as it is for `sources`.
        match check(unsafe {
            zelph_sys::zelph_list_elements(self.raw, list.0, ptr::null_mut(), &mut count)
        }) {
            Ok(()) => return Ok(Vec::new()),
            Err(e) if e.kind() != ErrorKind::BufferTooSmall => return Err(e),
            Err(_) => {}
        }

        let mut nodes: Vec<Node> = vec![Node(0); count];
        check(unsafe {
            zelph_sys::zelph_list_elements(self.raw, list.0, nodes.as_mut_ptr().cast(), &mut count)
        })?;

        nodes.truncate(count);
        Ok(nodes)
    }

    /// The name of a node, or `None` when it has none - a fact node, for
    /// instance. Lack of a name is an answer, not a failure.
    pub fn name(&self, node: Node) -> Result<Option<String>> {
        let mut text: *mut c_char = ptr::null_mut();

        check(unsafe { zelph_sys::zelph_name(self.raw, node.0, ptr::null(), &mut text) })?;

        if text.is_null() {
            return Ok(None);
        }

        let name = unsafe { CStr::from_ptr(text) }.to_string_lossy().into_owned();
        unsafe { zelph_sys::zelph_string_free(text) };
        Ok(Some(name))
    }

    /// Every subject of a fact `(X predicate target)`.
    ///
    /// Directional: a fact `(target predicate X)` does not contribute, so
    /// asking for the members of a layer cannot accidentally return the
    /// layer's own memberships.
    pub fn sources(&self, predicate: Node, target: Node) -> Result<Vec<Node>> {
        let mut count: usize = 0;

        // Capacity 0 is the size question. It answers BufferTooSmall unless
        // there is nothing to report, which is the one case that needs no
        // second call.
        match check(unsafe {
            zelph_sys::zelph_sources(self.raw, predicate.0, target.0, ptr::null_mut(), &mut count)
        }) {
            Ok(()) => return Ok(Vec::new()),
            Err(e) if e.kind() != ErrorKind::BufferTooSmall => return Err(e),
            Err(_) => {}
        }

        let mut nodes: Vec<Node> = vec![Node(0); count];
        check(unsafe {
            zelph_sys::zelph_sources(
                self.raw,
                predicate.0,
                target.0,
                nodes.as_mut_ptr().cast(),
                &mut count,
            )
        })?;

        nodes.truncate(count);
        Ok(nodes)
    }

    /// Load a previously stored graph (`.bin`) or bring in a data dump, just
    /// as the `.load` command does. Upon loading a saved graph, it takes the
    /// place of the engine’s graph: all [`Engine::variable`] variables,
    /// tracked by name, are discarded alongside it, and every [`Net`]
    /// compiled before this point becomes invalid from that moment onward. A
    /// dump is incorporated into the graph, or read from its `.bin` cache if
    /// the graph is empty, thereby replacing the graph in the same way. Any
    /// [`Node`] preserved through the load names whatever carries the same id
    /// afterwards, or nothing.
    pub fn load(&self, path: impl AsRef<Path>) -> Result<()> {
        let path = path_arg(path.as_ref())?;
        check(unsafe { zelph_sys::zelph_load(self.raw, path.as_ptr()) })
    }

    /// Save the graph, as the `.save` command does. The path must end in
    /// `.bin`. A `=>` fact written by [`fact`](Engine::fact) undergoes
    /// verification first, as before a run (see there). The value nodes
    /// ([`literal`](Engine::literal)) are saved with their lexical forms,
    /// datatypes and tags, and a load of the file gives each the id it had.
    /// A graph that holds a value node without its text, or a statement that
    /// names one, is not saved: the call fails before it touches a file at
    /// `path`.
    ///
    /// What a compiled net has learnt lives in the net until
    /// [`Net::write_back`] puts it into the graph, so a save without that
    /// call persists the untrained weights.
    pub fn save(&self, path: impl AsRef<Path>) -> Result<()> {
        let path = path_arg(path.as_ref())?;
        check(unsafe { zelph_sys::zelph_save(self.raw, path.as_ptr()) })
    }

    /// Fully connect two layers with raw synapses, weights drawn uniformly
    /// from `[-scale, scale]`. Returns how many were created.
    ///
    /// Existing synapses keep their weights, so this is idempotent: wiring a
    /// loaded net again costs nothing and destroys nothing.
    pub fn connect_layers(&self, from: Node, to: Node, scale: f64, seed: u64) -> Result<i64> {
        let mut created: i64 = 0;

        check(unsafe {
            zelph_sys::zelph_nn_connect_layers(self.raw, from.0, to.0, scale, seed, &mut created)
        })?;

        Ok(created)
    }

    /// Compile a feed-forward view of the sub-graph spanned by these layers,
    /// input first, output last, with ReLU hidden layers.
    ///
    /// The net is a *view*: its neurons are graph nodes and its weights are
    /// graph edges, which is why saving the graph saves the network without
    /// a network file format existing at all.
    pub fn compile(&self, layers: &[Node]) -> Result<Net<'_>> {
        self.compile_with(layers, Activation::Relu)
    }

    /// As [`compile`](Engine::compile), with the hidden-layer activation
    /// named.
    ///
    /// A net trained with one activation must be evaluated with the same one:
    /// it is a property of the compiled view, and getting it wrong changes
    /// every output that came from a unit below zero.
    pub fn compile_with(&self, layers: &[Node], activation: Activation) -> Result<Net<'_>> {
        let mut handle: zelph_sys::zelph_net = -1;

        check(unsafe {
            zelph_sys::zelph_nn_compile(
                self.raw,
                layers.as_ptr().cast(),
                layers.len(),
                activation as i32,
                &mut handle,
            )
        })?;

        Ok(Net::new(self.raw, handle))
    }
}

impl std::fmt::Debug for Engine {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Engine")
            .field("captures_output", &self._output.is_some())
            .finish_non_exhaustive()
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        unsafe { zelph_sys::zelph_engine_destroy(self.raw) };
    }
}

/// The C side calls this; it must not unwind into a foreign frame, so a
/// panicking callback is caught and dropped rather than allowed to cross.
extern "C" fn output_trampoline(
    user_data: *mut c_void,
    channel: i32,
    text: *const c_char,
    newline: i32,
) {
    if user_data.is_null() {
        return;
    }

    let _ = catch_unwind(AssertUnwindSafe(|| {
        let callback = unsafe { &mut *(user_data as *mut OutputCallback) };
        let text = if text.is_null() {
            String::new()
        } else {
            unsafe { CStr::from_ptr(text) }.to_string_lossy().into_owned()
        };
        callback(Channel::from_raw(channel), &text, newline != 0);
    }));
}

fn cstring(value: &str) -> Result<CString> {
    CString::new(value).map_err(|_| {
        Error::new(
            ErrorKind::InvalidArgument,
            "the string contains a NUL byte, which C cannot carry",
        )
    })
}

fn path_arg(path: &Path) -> Result<CString> {
    let text = path.to_str().ok_or_else(|| {
        Error::new(
            ErrorKind::InvalidArgument,
            format!("path {} is not valid UTF-8", path.display()),
        )
    })?;
    cstring(text)
}

/// A row of a query's answer: which variable was bound to what.
pub type Bindings = Vec<(Node, Node)>;

impl Engine {
    /// A variable, for use inside a rule or a query pattern.
    ///
    /// Remembered by name, so asking twice for `"A"` gives the same node -
    /// which is what makes a pattern built in one call queryable in another.
    /// [`clear_variables`](Engine::clear_variables) forgets them.
    pub fn variable(&self, name: &str) -> Result<Node> {
        let name = cstring(name)?;
        let mut node: zelph_sys::zelph_node = 0;

        check(unsafe { zelph_sys::zelph_variable(self.raw, name.as_ptr(), &mut node) })?;
        Ok(Node(node))
    }

    pub fn clear_variables(&self) -> Result<()> {
        check(unsafe { zelph_sys::zelph_clear_variables(self.raw) })
    }

    /// A set constant: identified by its members, so the same elements always
    /// yield the same node and membership cannot be extended.
    pub fn set(&self, elements: &[Node]) -> Result<Node> {
        let mut node: zelph_sys::zelph_node = 0;
        check(unsafe {
            zelph_sys::zelph_set(self.raw, elements.as_ptr().cast(), elements.len(), &mut node)
        })?;
        Ok(Node(node))
    }

    /// A collection: a container with its own identity, so two calls with the
    /// same elements yield two different nodes.
    pub fn collection(&self, elements: &[Node]) -> Result<Node> {
        let mut node: zelph_sys::zelph_node = 0;
        check(unsafe {
            zelph_sys::zelph_collection(
                self.raw,
                elements.as_ptr().cast(),
                elements.len(),
                &mut node,
            )
        })?;
        Ok(Node(node))
    }

    /// The negated condition over a fact pattern, namely negation as
    /// failure: the fact `((pattern) ~ negation)`, which is returned and
    /// which a rule takes as its condition instead of the pattern.
    ///
    /// Evaluated against the SATURATED positive fact base, never against
    /// in-flight state - zelph's stratification rule, and what makes "no
    /// defender remains" expressible at all.
    pub fn negate(&self, pattern: Node) -> Result<Node> {
        let mut node: zelph_sys::zelph_node = 0;
        check(unsafe { zelph_sys::zelph_negate(self.raw, pattern.0, &mut node) })?;
        Ok(Node(node))
    }

    /// Does this fact exist? Creates nothing.
    pub fn exists(&self, subject: Node, predicate: Node, objects: &[Node]) -> Result<bool> {
        let mut exists: i32 = 0;
        check(unsafe {
            zelph_sys::zelph_exists(
                self.raw,
                subject.0,
                predicate.0,
                objects.as_ptr().cast(),
                objects.len(),
                &mut exists,
            )
        })?;
        Ok(exists != 0)
    }

    /// Every object connected from `subject` through `predicate` - the mirror
    /// of [`sources`](Engine::sources).
    pub fn targets(&self, subject: Node, predicate: Node) -> Result<Vec<Node>> {
        let mut count: usize = 0;

        match check(unsafe {
            zelph_sys::zelph_targets(self.raw, subject.0, predicate.0, ptr::null_mut(), &mut count)
        }) {
            Ok(()) => return Ok(Vec::new()),
            Err(e) if e.kind() != ErrorKind::BufferTooSmall => return Err(e),
            Err(_) => {}
        }

        let mut nodes: Vec<Node> = vec![Node(0); count];
        check(unsafe {
            zelph_sys::zelph_targets(
                self.raw,
                subject.0,
                predicate.0,
                nodes.as_mut_ptr().cast(),
                &mut count,
            )
        })?;

        nodes.truncate(count);
        Ok(nodes)
    }

    /// An inference rule: when every condition holds, deduce every
    /// consequence. Returns the condition set.
    ///
    /// Nothing is derived until the engine [`run`](Engine::run)s.
    ///
    /// The rule holds only values. Since its components were constructed
    /// before the call, none of them is marked as the rule's text: a ground
    /// fact among them is a claim, and a collection among them is a value the
    /// rule refers to, not a collection it owns. Each
    /// firing names that exact collection in what it derives -- if a member
    /// holds a variable, the variable is included as well, ensuring every
    /// binding of the rule shares the same node. Establishing a scope to
    /// construct the rule's own parts via the C ABI is follow-up
    /// work; until such a scope is available, any rule requiring its own
    /// collections must be expressed in zelph's language.
    pub fn rule(&self, conditions: &[Node], consequences: &[Node]) -> Result<Node> {
        let mut node: zelph_sys::zelph_node = 0;
        check(unsafe {
            zelph_sys::zelph_rule(
                self.raw,
                conditions.as_ptr().cast(),
                conditions.len(),
                consequences.as_ptr().cast(),
                consequences.len(),
                &mut node,
            )
        })?;
        Ok(Node(node))
    }

    /// Forward chaining to a fixed point.
    pub fn run(&self) -> Result<()> {
        check(unsafe { zelph_sys::zelph_run(self.raw) })
    }

    /// A single inference pass.
    pub fn run_once(&self) -> Result<()> {
        check(unsafe { zelph_sys::zelph_run_once(self.raw) })
    }

    /// Whether the unification engine may spread a relation's candidates over
    /// worker threads. On by default; returns what it was.
    ///
    /// A throughput/latency trade rather than a semantic one - the derived
    /// facts are the same either way. A relation containing fewer than 4096
    /// facts is scanned on the calling thread in any case, so a caller
    /// reasoning about many small fact bases in a loop starts no worker thread
    /// and has no reason to disable the switch.
    pub fn set_parallel(&self, enabled: bool) -> Result<bool> {
        let mut previous: i32 = 0;
        check(unsafe {
            zelph_sys::zelph_set_parallel(self.raw, i32::from(enabled), &mut previous)
        })?;
        Ok(previous != 0)
    }

    /// Sets the number of threads that the engine's parallel work may use: the
    /// scan of a relation spread over worker threads, the build of the index
    /// behind a path condition, and the reading half of a bulk removal. `None`
    /// denotes the count of the process: the number specified by the
    /// environment variable `ZELPH_THREADS`, or otherwise the CPUs available
    /// to the process, capped by its cgroup quota. Returns the value
    /// previously assigned to the engine, enabling the caller to restore it.
    ///
    /// A count exceeding 1024 is refused. [`Engine::set_parallel`] grants the
    /// permission to work in parallel: as long as it is disabled, a single
    /// thread performs all work, regardless of the count.
    pub fn set_threads(&self, threads: Option<NonZeroUsize>) -> Result<Option<NonZeroUsize>> {
        let wanted = match threads {
            None => 0,
            Some(count) => i32::try_from(count.get()).unwrap_or(i32::MAX),
        };
        let mut previous: i32 = 0;
        check(unsafe { zelph_sys::zelph_set_threads(self.raw, wanted, &mut previous) })?;
        Ok(usize::try_from(previous).ok().and_then(NonZeroUsize::new))
    }

    /// The number of threads in use: the count provided by
    /// [`Engine::set_threads`], or the count of the process.
    pub fn threads(&self) -> Result<usize> {
        let mut threads: i32 = 0;
        check(unsafe { zelph_sys::zelph_threads(self.raw, &mut threads) })?;
        Ok(usize::try_from(threads).unwrap_or(1))
    }

    /// Reasoning seeded by what was created since the prior run, meaning that
    /// for rules eligible to be seeded, the expense aligns with the addition
    /// instead of the graph. This distinction determines whether inference
    /// can occur within a loop. A rule that cannot be seeded still undergoes
    /// evaluation on the facts satisfying its conditions, and likewise, in the
    /// scenarios outlined by `.help .run-delta`, a newly introduced rule, a
    /// rule featuring a path condition, and a rule with a negated condition
    /// also take a pass over the matching facts.
    pub fn run_delta(&self) -> Result<()> {
        check(unsafe { zelph_sys::zelph_run_delta(self.raw) })
    }

    /// Answer a query pattern - a fact containing variables - as one set of
    /// bindings per match.
    pub fn query(&self, pattern: Node) -> Result<Vec<Bindings>> {
        let mut pairs: usize = 0;
        let mut rows: usize = 0;

        match check(unsafe {
            zelph_sys::zelph_query(
                self.raw,
                pattern.0,
                ptr::null_mut(),
                &mut pairs,
                ptr::null_mut(),
                &mut rows,
            )
        }) {
            Ok(()) => return Ok(Vec::new()),
            Err(e) if e.kind() != ErrorKind::BufferTooSmall => return Err(e),
            Err(_) => {}
        }

        let mut flat: Vec<Node> = vec![Node(0); pairs * 2];
        let mut sizes: Vec<usize> = vec![0; rows];
        check(unsafe {
            zelph_sys::zelph_query(
                self.raw,
                pattern.0,
                flat.as_mut_ptr().cast(),
                &mut pairs,
                sizes.as_mut_ptr(),
                &mut rows,
            )
        })?;

        let mut answer = Vec::with_capacity(rows);
        let mut index = 0;
        for &size in sizes.iter().take(rows) {
            let mut row = Bindings::with_capacity(size);
            for _ in 0..size {
                row.push((flat[index * 2], flat[index * 2 + 1]));
                index += 1;
            }
            answer.push(row);
        }

        Ok(answer)
    }

    /// Activate a named cluster, or deactivate tracking with `None`.
    ///
    /// When a cluster is active, any nodes CREATED are recorded in it,
    /// which is why [`drop_cluster`](Engine::drop_cluster) functions as a
    /// rollback -- and which transforms a graph that otherwise only grows
    /// into a workspace.
    ///
    /// A name beginning with `__` is refused with
    /// [`ErrorKind::InvalidArgument`]: the engine's internal scratch
    /// clusters are designated with this prefix, and the engine would either
    /// discard such a cluster or merge it with its own.
    pub fn cluster(&self, name: Option<&str>) -> Result<()> {
        let name = name.map(cstring).transpose()?;
        check(unsafe {
            zelph_sys::zelph_cluster(self.raw, name.as_ref().map_or(ptr::null(), |n| n.as_ptr()))
        })
    }

    /// The active cluster, or `None` for the default.
    pub fn active_cluster(&self) -> Result<Option<String>> {
        let mut text: *mut c_char = ptr::null_mut();
        check(unsafe { zelph_sys::zelph_cluster_active(self.raw, &mut text) })?;

        if text.is_null() {
            return Ok(None);
        }

        let name = unsafe { CStr::from_ptr(text) }.to_string_lossy().into_owned();
        unsafe { zelph_sys::zelph_string_free(text) };
        Ok(Some(name))
    }

    /// Remove every node the cluster recorded and report how many went.
    /// Nodes that existed before it was activated were never recorded, so a
    /// drop cannot reach them.
    pub fn drop_cluster(&self, name: &str) -> Result<i64> {
        let name = cstring(name)?;
        let mut removed: i64 = 0;
        check(unsafe { zelph_sys::zelph_cluster_drop(self.raw, name.as_ptr(), &mut removed) })?;
        Ok(removed)
    }

    /// How many nodes a cluster holds, or `None` when there is no such
    /// cluster.
    pub fn cluster_size(&self, name: &str) -> Result<Option<u64>> {
        let name = cstring(name)?;
        let mut count: i64 = -1;
        check(unsafe { zelph_sys::zelph_cluster_count(self.raw, name.as_ptr(), &mut count) })?;
        Ok((count >= 0).then_some(count as u64))
    }
}
