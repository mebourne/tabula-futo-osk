"""Compare the worker's ordered raw candidates with the captured swipe benchmark."""

import json
from pathlib import Path
import re
import subprocess
import sys


def rows(path):
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines()]


def request(sample, keys):
    trace = sample["data"]
    t0 = trace[0]["t"]
    context = []
    if "sentence" in sample and "word_idx" in sample:
        # Match infer_jsonl's C++ stream tokenization and resize exactly.
        n = sample["word_idx"]
        context = (re.findall(r"[^\t\n\v\f\r ]+", sample["sentence"]) + [""] * n)[:n]
    return {"id": sample["id"], "points": [[p["x"], p["y"], p["t"] - t0] for p in trace],
            "keys": keys, "context": context}


def compare(worker, assets, benchmark):
    layout = json.loads((benchmark / "layout.json").read_text(encoding="utf-8"))
    keys = [{"ch": k["letter"], "x": k["cx"], "y": k["cy"],
             "w": 2 * k["rx"], "h": 2 * k["ry"]} for k in layout["keys"]]
    failed = False
    for mode, source in [("none", "eligible-no-context"), ("context", "eligible-context")]:
        samples = rows(benchmark / f"{source}.jsonl")
        expected = rows(benchmark / f"futo-{mode}.jsonl")
        if len(samples) != 1946 or [r["id"] for r in samples] != [r["id"] for r in expected]:
            raise ValueError(f"{mode}: missing or misaligned benchmark rows")
        requests = [request(sample, keys) for sample in samples[:30] + samples]
        result = subprocess.run([worker, assets], input="".join(json.dumps(r) + "\n" for r in requests),
                                encoding="utf-8", capture_output=True, check=True, timeout=180)
        events = [json.loads(line) for line in result.stdout.splitlines()]
        if result.stderr or events[:1] != [{"version": 1, "event": "ready"}] or len(events) != len(requests) + 1:
            raise ValueError(f"{mode}: invalid worker transcript")
        if [event.get("id") for event in events[1:]] != [r["id"] for r in requests]:
            raise ValueError(f"{mode}: worker response IDs differ from request IDs")
        mismatches = [ref["id"] for event, ref in zip(events[31:], expected)
                      if event != {"id": ref["id"], "words": ref["predictions"]}]
        print(f"{mode}: {len(expected) - len(mismatches)}/{len(expected)} exact ordered lists; "
              f"{len(mismatches)} mismatches", flush=True)
        if mismatches:
            print("First differing IDs:", mismatches[:10], file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit("Usage: python3 native/swipe-parity.py WORKER ASSET_DIR BENCHMARK_DIR")
    sys.exit(compare(*(Path(value).resolve() for value in sys.argv[1:])))
