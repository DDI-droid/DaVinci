"""Adds an env-gated events-first stream priority to the stock MsQuic and Picoquic QUICPerf servers."""
import argparse
import pathlib


def replace_once(path: pathlib.Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if text.count(old) != 1:
        raise SystemExit(f"{path}: expected exactly one occurrence of {old!r}, found {text.count(old)}")
    path.write_text(text.replace(old, new), encoding="utf-8")


def patch_msquic(root: pathlib.Path) -> None:
    server = root / "src" / "perf" / "lib" / "PerfServer.cpp"
    replace_once(server, '#include "PerfServer.h"\n', '#include "PerfServer.h"\n#include <stdlib.h>\n')
    replace_once(
        server,
        "                Context->ResponseSizeSet = true;\n",
        "                Context->ResponseSizeSet = true;\n"
        '                if (getenv("R11_EVENTS_FIRST") != nullptr && Context->ResponseSize <= 4096) {\n'
        "                    uint16_t Priority = 0xFFFF;\n"
        "                    MsQuic->SetParam(StreamHandle, QUIC_PARAM_STREAM_PRIORITY, sizeof(Priority), &Priority);\n"
        "                }\n",
    )


def patch_picoquic(root: pathlib.Path) -> None:
    server = root / "picohttp" / "quicperf.c"
    text = server.read_text(encoding="utf-8")
    server.write_text("#include <stdlib.h>\n" + text, encoding="utf-8")
    replace_once(
        server,
        "    /* If this is a media header, parse the next 8 bytes */\n",
        "    if (stream_ctx->nb_post_bytes == 8 && !stream_ctx->is_media && getenv(\"R11_EVENTS_FIRST\") != NULL &&\n"
        "        stream_ctx->response_size <= 4096) {\n"
        "        picoquic_set_stream_priority(cnx, stream_ctx->stream_id, 4);\n"
        "    }\n"
        "    /* If this is a media header, parse the next 8 bytes */\n",
    )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--msquic", type=pathlib.Path)
    parser.add_argument("--picoquic", type=pathlib.Path)
    args = parser.parse_args()
    if args.msquic:
        patch_msquic(args.msquic)
    if args.picoquic:
        patch_picoquic(args.picoquic)


main()
