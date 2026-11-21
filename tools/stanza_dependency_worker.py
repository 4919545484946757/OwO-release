"""Offline Stanza adapter; stdin/stdout is a private, bounded ASCII protocol."""

import argparse
import json
import os
import sys


MAX_CANDIDATES = 6
MAX_CHARS = 24
MAX_REQUEST_BYTES = 4096
PROCESSORS = {
    "tokenize": "gsdsimp",
    "pos": "gsdsimp_nocharlm",
    "lemma": "gsdsimp_nocharlm",
    "depparse": "gsdsimp_nocharlm",
}


def make_pipeline(model_dir):
    import stanza
    import torch

    # Short sentences benefit from not waking an entire CPU pool per request.
    torch.set_num_threads(1)
    torch.set_num_interop_threads(1)
    return stanza.Pipeline(
        "zh-hans",
        dir=model_dir,
        package=None,
        processors=PROCESSORS.copy(),
        download_method=None,
        use_gpu=False,
        tokenize_no_ssplit=True,
        verbose=False,
    )


def analyze(pipeline, texts):
    # Tokenize each hypothesis independently. Stanza's tokenizer bulk path
    # concatenates raw documents; with no_ssplit we need a hard boundary.
    tokenize = pipeline.processors["tokenize"]
    docs = [tokenize.process(text) for text in texts]
    docs = pipeline.bulk_process(docs, processors=["pos", "lemma", "depparse"])
    results = []
    for doc in docs:
        if len(doc.sentences) != 1:
            raise ValueError("expected one dependency tree")
        results.append([
            {"id": word.id, "word": word.text, "pos": word.upos,
             "head": word.head, "relation": word.deprel}
            for word in doc.sentences[0].words
        ])
    if len(results) != len(texts):
        raise ValueError("missing dependency tree")
    return results


def serve(pipeline, source, sink):
    # Build/warm the parser before announcing readiness.
    analyze(pipeline, ["学生已经参加会议"])
    sink.write(b"OWOSYN1\n")
    sink.flush()
    while raw := source.readline(MAX_REQUEST_BYTES + 1):
        if len(raw) > MAX_REQUEST_BYTES or not raw.endswith(b"\n"):
            return
        try:
            fields = raw.rstrip(b"\n").split(b"\t")
            if not 1 <= len(fields) <= MAX_CANDIDATES:
                raise ValueError("candidate count exceeds limit")
            texts = [bytes.fromhex(item.decode("ascii")).decode("utf-8") for item in fields]
            if any(not 1 <= len(text) <= MAX_CHARS or
                   any(not "\u3400" <= char <= "\u9fff" for char in text) for text in texts):
                raise ValueError("unexpected candidate text")
            trees = analyze(pipeline, texts)
            rows = []
            for tree in trees:
                if not all(word["id"] == index for index, word in enumerate(tree, 1)):
                    raise ValueError("invalid token numbering")
                rows.append(";".join(
                    f'{word["head"]},{word["relation"]},{word["word"].encode("utf-8").hex()}'
                    for word in tree))
            response = ("OK\t" + "\t".join(rows)).encode("ascii")
        except Exception:
            # Do not log text or exceptions from the parser worker.
            response = b"ERR"
        sink.write(response + b"\n")
        sink.flush()


def main():
    cli = argparse.ArgumentParser()
    cli.add_argument("--models", required=True)
    actions = cli.add_mutually_exclusive_group()
    actions.add_argument("--parse", nargs="+", help="Inspect dependency trees using synthetic test text")
    actions.add_argument("--prepare", action="store_true", help="Explicitly download official Stanza assets")
    args = cli.parse_args()
    if not os.path.isabs(args.models):
        cli.error("an absolute Stanza resource directory is required")
    if args.prepare:
        import stanza
        stanza.download("zh-hans", model_dir=args.models, package=None, processors=PROCESSORS.copy())
        return
    if not os.path.isfile(os.path.join(args.models, "resources.json")):
        cli.error("an absolute, previously prepared Stanza resource directory is required")
    pipeline = make_pipeline(args.models)
    if args.parse:
        print(json.dumps(analyze(pipeline, args.parse), ensure_ascii=True))
    else:
        serve(pipeline, sys.stdin.buffer, sys.stdout.buffer)


if __name__ == "__main__":
    main()
