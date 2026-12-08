#!/usr/bin/env python3
"""Probe first-Space candidates with a public SKK dictionary and a local zenz.

Run: python scripts/probe-katakana.py --dictionary SKK-JISYO.utf8.L --sample-skk 200
The fixture groups contain [reading, left context, optional target] rows.
With no explicit target we measure the full katakana spelling. Coined strings
are copy controls, not labeled real words. Each fixture row runs with and
without context. The optional SKK sample runs without context only.
"""

import argparse
from collections import defaultdict
from contextlib import closing
import json
from pathlib import Path
import random
import re
import sys
import uuid

from evaluate import (ROOT, JsonProcess, ModelServer, allowed_reading, digest,
                      filtered_generation, hiragana, katakana, merge, promote)


BUILD = ROOT / "out/build/windows-x64-zenz/Release"
LIMIT = 20
THRESHOLD = 1.0
SAMPLE_SEED = 20261208


def position(words, target):
    return words.index(target) + 1 if target in words else None


def sample_dictionary(path, core, count):
    # Use literal katakana candidates under ASCII headwords as an independent
    # source of spellings (including proper names). Only the kana lookup is
    # ever sent to zenz. Sample unique spellings, not pairs or usage frequencies.
    headwords = {}
    with path.open(encoding="utf-8-sig") as stream:
        for line in stream:
            headword, sep, entry = line.rstrip().partition(" /")
            if not sep or not re.fullmatch("[a-z]{2,}", headword):
                continue
            for candidate in entry.split("/"):
                word = candidate.partition(";")[0]
                if re.fullmatch("[ァ-ヶー]{2,1024}", word):
                    headwords.setdefault(word, headword)
    spellings = sorted(headwords)
    random.Random(SAMPLE_SEED).shuffle(spellings)
    remaining = count
    for word in spellings:
        kana = hiragana(word)
        lookup, _ = core.request(dict(op="lookup", reading=kana, repeats=1))
        if word not in lookup["candidates"]:
            yield kana, word, headwords[word], lookup["candidates"]
            remaining -= 1
            if remaining == 0:
                return
    raise ValueError(f"Dictionary has only {count - remaining} eligible spellings")


def probe(model, kana, left, target, dictionary):
    def infer(op, candidates=None):
        sample = model.infer(op, kana, left, "", candidates)
        response = sample["response"]
        if "error" in response or not sample["within_deadline"]:
            raise RuntimeError(f"{op} failed for {kana!r}, context {left!r}: {sample}")
        return response

    spelling = katakana(kana)
    generated = infer("convert")  # Also probe readings where the IME only scores.
    raw = generated["candidates"]
    uses_generation = not dictionary or len(kana) >= 10
    pool = list(dictionary)
    keep_first = list(dictionary)
    if uses_generation:
        filtered = filtered_generation(kana, raw, generated["scores"])
        pool = merge(filtered, dictionary)  # Short generation here implies a miss.
        keep_first = merge(raw[:1], pool) if not dictionary and raw[:1] == [spelling] else pool

    # Append after the full list. An existing spelling, even beyond the scoring
    # window, stays in place. Other dictionary candidates keep their slots.
    added = spelling not in pool
    expanded = [*pool, spelling] if added else list(pool)
    window = expanded[:LIMIT]
    scores = infer("score", window)["scores"] if len(window) >= 2 else []
    if uses_generation:
        current = pool
        proposed = list(expanded)
        # The generation path has its own existing order. Only allow the new
        # spelling to move, using the same winner and gap rule as SKK reranking.
        if added and spelling in window and scores:
            scored = promote(expanded, scores, THRESHOLD)
            if scored[0] == spelling:
                proposed = scored
    else:
        # Each candidate is scored independently against the same prompt.
        current = promote(pool, scores[:len(pool)], THRESHOLD)
        proposed = promote(expanded, scores, THRESHOLD)
        keep_first = current

    return dict(dictionary=dictionary, raw=raw, raw_scores=generated["scores"],
                path="generation" if uses_generation else "dictionary", pool=pool,
                score_window=window, scores=scores, added=added,
                raw_katakana_rank=position(raw, spelling), raw_target_rank=position(raw, target),
                current_first=next(iter(current), None), proposed_first=proposed[0],
                current_rank=position(current, target),
                append_rank=position([*current, spelling] if added else current, target),
                proposed_rank=position(proposed, target), keep_raw_first_rank=position(keep_first, target))


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["group"], row["context"], row["path"]].append(row)
    output = []
    for (group, context, path), part in groups.items():
        output.append(dict(group=group, context=context, path=path, cases=len(part),
                           raw_katakana_top1=sum(r["raw_katakana_rank"] == 1 for r in part),
                           raw_katakana_top5=sum(r["raw_katakana_rank"] is not None for r in part),
                           current_top1=sum(r["current_rank"] == 1 for r in part),
                           append_top1=sum(r["append_rank"] == 1 for r in part),
                           proposed_top1=sum(r["proposed_rank"] == 1 for r in part),
                           keep_raw_first_top1=sum(r["keep_raw_first_rank"] == 1 for r in part),
                           no_rival=sum(r["added"] and not r["pool"] for r in part),
                           newly_correct=sum(r["current_rank"] != 1 and r["proposed_rank"] == 1 for r in part),
                           lost_correct=sum(r["current_rank"] == 1 and r["proposed_rank"] != 1 for r in part)))
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--dictionary", type=Path, required=True)
    parser.add_argument("--model", type=Path, default=ROOT / "out/models/zenz-v3.2-small/ggml-model-Q5_K_M.gguf")
    parser.add_argument("--server", type=Path, default=BUILD / "nkkz-ime-server.exe")
    parser.add_argument("--core", type=Path, default=BUILD / "nskkzime_eval_core.exe")
    parser.add_argument("--cases", type=Path, default=ROOT / "tests/fixtures/katakana-probe.json")
    parser.add_argument("--sample-skk", type=int, default=0,
                        help="Also sample N unique katakana spellings from ASCII headwords in a UTF-8 SKK file")
    parser.add_argument("--output", type=Path, help="New JSON report under out/reports by default")
    args = parser.parse_args()
    if args.sample_skk < 0:
        parser.error("--sample-skk must be nonnegative")
    cases = json.loads(args.cases.read_text(encoding="utf-8"))
    rows = []
    with closing(JsonProcess([args.core, args.dictionary], sys.stderr)) as core, \
            closing(ModelServer(args.server, args.model, 4, 5000, sys.stderr)) as model:
        if core.hello.get("hello") != "nskkzime-eval-core":
            raise RuntimeError("Unexpected dictionary helper")
        for group, examples in cases.items():
            for example in examples:
                kana, left = example[:2]
                if not allowed_reading(kana) or not left or len(left) > 40 or len(example) not in (2, 3):
                    raise ValueError(f"Invalid probe case: {example}")
                target = example[2] if len(example) == 3 else katakana(kana)
                lookup, _ = core.request(dict(op="lookup", reading=kana, repeats=1))
                for mode, prefix in (("none", ""), ("left", left)):
                    rows.append(dict(group=group, kana=kana, target=target, context=mode, left=prefix,
                                     **probe(model, kana, prefix, target, lookup["candidates"])))
        if args.sample_skk:
            for kana, target, headword, dictionary in sample_dictionary(args.dictionary, core, args.sample_skk):
                rows.append(dict(group="skk_sample", kana=kana, target=target, headword=headword,
                                 context="none", left="", **probe(model, kana, "", target, dictionary)))
    summary = summarize(rows)
    files = {key: digest(getattr(args, key)) for key in ("dictionary", "model", "server", "core", "cases")}
    files["probe"] = digest(__file__)
    files["evaluate"] = digest(ROOT / "scripts/evaluate.py")
    report = dict(sha256=files, server=model.hello, dictionary=core.hello, threads=4,
                  model_deadline_ms=5000, rerank_limit=LIMIT, promote_threshold=THRESHOLD,
                  generation_count=5, long_min_length=10, sample_seed=SAMPLE_SEED,
                  sample_skk=args.sample_skk, summary=summary, rows=rows)
    output = args.output or ROOT / "out/reports" / f"katakana-{uuid.uuid4().hex}.json"
    output.parent.mkdir(exist_ok=True, parents=True)
    with output.open("x", encoding="utf-8") as stream:
        json.dump(report, stream, ensure_ascii=False, allow_nan=False, indent=2)
        stream.write("\n")
    print("group context path | cases | raw katakana #1 / top5 | target #1 current / append / scored / keep #1 on miss")
    for s in summary:
        print("{group} {context} {path} | {cases} | {raw_katakana_top1} / {raw_katakana_top5} | "
              "{current_top1} / {append_top1} / {proposed_top1} / {keep_raw_first_top1}".format(**s))
    print(output)


if __name__ == "__main__":
    main()
