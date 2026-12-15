#!/usr/bin/env python3
"""Fails when picoquic changes the internal state the transport reads (credit.c, link.cpp), so a picoquic update cannot pass without someone checking them."""

from __future__ import annotations

import pathlib
import re
import sys

# The fields credit.c reads, the declarations it and link.cpp use, and picoquic's own flow-control tests that give the fields the meaning credit.c relies on.
FIELDS = {"picoquic_stream_head_t": ("uint64_t sent_offset;", "uint64_t maxdata_remote;"), "picoquic_cnx_t": ("uint64_t data_sent;", "uint64_t maxdata_remote;")}
DECLARATIONS = ("picoquic_stream_head_t* picoquic_find_stream(picoquic_cnx_t* cnx, uint64_t stream_id);",
                "void picoquic_reinsert_by_wake_time(picoquic_quic_t* quic, picoquic_cnx_t* cnx, uint64_t next_time);")
RULES = {"streams.c": ("if (stream->sent_offset >= stream->maxdata_remote) {",), "frames.c": ("if (cnx->maxdata_remote <= cnx->data_sent && !cnx->sent_blocked_frame) {",)}


def code(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r"[ \t]+", " ", text)


def body(text: str, name: str) -> str:
    match = re.search(r"typedef struct st_" + name[:-2] + r"_t \{(.*?)\n\} " + name + ";", text, flags=re.S)
    return match.group(1) if match else ""


def main() -> int:
    source = pathlib.Path(sys.argv[1])
    internal = code((source / "picoquic_internal.h").read_text(encoding="utf-8"))
    problems = []
    for struct, fields in FIELDS.items():
        lines = {line.strip() for line in body(internal, struct).splitlines()}
        problems += [f"{struct} no longer declares '{field}'" for field in fields if field not in lines]
    lines = {line.strip() for line in internal.splitlines()}
    problems += [f"picoquic_internal.h no longer declares '{declaration}'" for declaration in DECLARATIONS if declaration not in lines]
    for file, rules in RULES.items():
        lines = {line.strip() for line in code((source / file).read_text(encoding="utf-8")).splitlines()}
        problems += [f"{file} no longer tests '{rule}', the meaning credit.c gives the fields" for rule in rules if rule not in lines]
    for problem in problems:
        print("picoquic internals: " + problem)
    print("picoquic internals: " + ("changed; check core/src/net/quic/credit.c and link.cpp against the new picoquic" if problems else "the fields and rules the transport reads are as checked"))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
