#!/usr/bin/env python3
"""Provision optional native stress data from the pinned public MARISA trie.

Requires marisa-trie==1.3.1 only on the asset staging host, not at runtime.
"""
import argparse
import hashlib
import itertools
import os
import re
import tempfile
from pathlib import Path

SOURCE_SHA = "c84b7add428b9fc1698b3abdac5a13f53361114d687eaa9b5e6116f1ca4fbbec"
UK_WORD = re.compile(r"[А-ЩЬЮЯЄІЇҐа-щьюяєіїґ][А-ЩЬЮЯЄІЇҐа-щьюяєіїґ'’ʼ́-]*")
VOWELS = "аеєиіїоуюяАЕЄИІЇОУЮЯ"


def format_positions(word, values):
    if len(values) != 1:
        return "-"
    variants = {
        tuple(sorted(set(record.split(b"\xfe", 1)[0])))
        for record in values[0].split(b"\xff") if record
    }
    if len(variants) != 1:
        return "-"
    positions = variants.pop()
    if not positions or any(not 0 < p <= len(word) or word[p - 1] not in VOWELS
                            for p in positions):
        return "-"
    return ",".join(map(str, positions))


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("target", type=Path)
    args = parser.parse_args()
    if digest(args.source) != SOURCE_SHA:
        parser.error("source does not match the pinned upstream dictionary")
    if args.target.exists():
        parser.error("target already exists")
    import marisa_trie

    trie = marisa_trie.BytesTrie()
    trie.load(str(args.source))
    rows_written = 0
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n",
                                     dir=args.target.parent, prefix=".native-stress-") as staging:
        entries = sorted(trie.iteritems())
        for word, group in itertools.groupby(entries, key=lambda entry: entry[0]):
            if not UK_WORD.fullmatch(word):
                continue
            values = [v for _, v in group]
            row = f"{word}\t{format_positions(word, values)}\n"
            if len(row.encode("utf-8")) > 1024:
                continue
            staging.write(row)
            rows_written += 1
        staging.flush()
        signature = digest(Path(staging.name))
        # Create-only publish; a concurrently created target is never replaced.
        os.link(staging.name, args.target)
    print(f"Verified source; provisioned {rows_written} entries; SHA-256 {signature}")


if __name__ == "__main__":
    main()
