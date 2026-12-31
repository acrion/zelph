#!/usr/bin/env python3
"""Hold the shard emitter to the sections of the network it is given.

``emit_zelph_hf_v2.py`` turns a ``.bin`` and its ``.index-file`` output into a
manifest and one shard per chunk. The doctest suite loads manifests that it
writes by hand in the emitter's shape; this pins the emitter itself, on a real
file and through a real load, for the section it carries only for some
networks: the value section, which holds the texts of the value nodes.

Two networks are emitted:

    with a value node     the manifest names the section, with the datatype of
                          each chunk, a shard exists for each of its chunks,
                          and a load through the manifest reads the texts from
                          the shards
    without a value node  the manifest names the four sections every network
                          has, and no other

A manifest that left the section out would still load, as a view whose value
nodes have no text, so the load is asked for the literal itself.

Exit codes: 0 every case holds, 1 one of them does not, 2 the question could
not be put.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile

XSD_STRING = "http://www.w3.org/2001/XMLSchema#string"


def fail(message):
    print(f"error: {message}", file=sys.stderr)
    sys.exit(2)


def run(command, stdin_text=None):
    # The encoding is named on purpose: zelph writes bytes that the locale
    # codec of a Windows machine has no character for.
    try:
        done = subprocess.run(command, input=stdin_text, capture_output=True, check=False,
                              encoding="utf-8", errors="replace")
    except OSError as exc:
        fail(f"cannot run {command[0]}: {exc}")
    return done.returncode, (done.stdout or "") + (done.stderr or "")


def emit(binary, emitter, directory, name, lines):
    """Builds the network of `lines`, saves and indexes it, and emits its
    artifact tree below `directory`. Returns the path of the manifest."""
    bin_path = os.path.join(directory, name + ".bin")
    index_path = os.path.join(directory, name + ".index.json")
    manifest_path = os.path.join(directory, name, name + ".hf-v2.json")
    script = "\n".join(lines + [
        f'.save "{bin_path}"',
        f'.index-file "{bin_path}" "{index_path}"',
    ]) + "\n"
    status, output = run([binary], script)
    if status != 0 or not os.path.isfile(index_path):
        fail(f"zelph did not write {index_path}:\n{output}")

    status, output = run([sys.executable, emitter, "--bin", bin_path, "--index", index_path,
                          "--output", manifest_path, "--artifact-name", name,
                          "--hf-root", "hf://datasets/acrion/zelph-shard-emitter-check"])
    if status != 0 or not os.path.isfile(manifest_path):
        fail(f"the emitter did not write {manifest_path}:\n{output}")
    return manifest_path


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("binary", help="the zelph executable that writes and loads the network")
    parser.add_argument("emitter", help="the path of emit_zelph_hf_v2.py")
    args = parser.parse_args()

    if not os.path.isfile(args.binary):
        fail(f"no such binary: {args.binary}")
    if not os.path.isfile(args.emitter):
        fail(f"no such emitter: {args.emitter}")

    # rlwrap would re-exec the process and take the status with it.
    os.environ["ZELPH_NO_RLWRAP"] = "1"

    violations = []

    with tempfile.TemporaryDirectory(prefix="zelph_shard_emitter_") as directory:
        manifest_path = emit(args.binary, args.emitter, directory, "valued", [
            f'%(def v (zelph/literal "a text" "{XSD_STRING}"))',
            "a holds ,v",
        ])
        with open(manifest_path, encoding="utf-8") as handle:
            manifest = json.load(handle)

        values = manifest["sections"].get("values")
        if values is None:
            violations.append("a network with a value node: the manifest names no section 'values'")
        else:
            if values["chunkCount"] != 1 or len(values["chunks"]) != 1:
                violations.append(f"expected one chunk of the value section, the manifest lists {values['chunkCount']}")
            for chunk in values["chunks"]:
                if chunk.get("datatype") != XSD_STRING:
                    violations.append(f"the value chunk carries the datatype {chunk.get('datatype')!r}, not {XSD_STRING!r}")
                shard = os.path.join(os.path.dirname(manifest_path), "shards", "values",
                                     os.path.basename(chunk["objectPath"]))
                if not os.path.isfile(shard):
                    violations.append(f"no shard at {shard}")
                elif os.path.getsize(shard) != chunk["length"]:
                    violations.append(f"the shard {shard} has {os.path.getsize(shard)} bytes, the manifest says {chunk['length']}")
        if "values" not in manifest["selectorModel"]["supportedSections"]:
            violations.append("the manifest does not list 'values' among the sections it supports")
        if "values" not in manifest["hfObjects"]:
            violations.append("the manifest names no shard objects for the section 'values'")

        # The .bin stands one directory above the manifest, where a load
        # finds the file that the manifest names by its URI.
        status, output = run([args.binary], f'.load-partial "{manifest_path}"\na holds X\n')
        if status != 0:
            violations.append(f"the load through the emitted manifest left with status {status}:\n{output}")
        if 'Answer: a holds "a text"^^xsd:string' not in output:
            violations.append("the load through the emitted manifest does not hold the text of the value node")
        for line in ("falling back to sequential", "has no local copy", "Value nodes without their texts"):
            if line in output:
                violations.append(f"the load through the emitted manifest said '{line}'")

        plain_path = emit(args.binary, args.emitter, directory, "plain", ["a holds b"])
        with open(plain_path, encoding="utf-8") as handle:
            plain = json.load(handle)
        if sorted(plain["sections"]) != ["left", "nameOfNode", "nodeOfName", "right"]:
            violations.append(f"a network without a value node: the manifest names the sections {sorted(plain['sections'])}")

    if violations:
        for violation in violations:
            print(f"error: {violation}", file=sys.stderr)
        return 1

    print("the emitter carries the value section of a network that has one, and of no other.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
