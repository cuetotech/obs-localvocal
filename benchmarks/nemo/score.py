"""Score paired, authorized recognition runs. No provider calls or network I/O."""
import argparse
import json
import math
import unicodedata
from pathlib import Path


def words(text):
    text = unicodedata.normalize("NFC", text).casefold()
    return "".join(c if c.isalnum() or c == "'" else " " for c in text).split()


def chars(text):
    return list("".join(words(text)))


def distance(a, b):
    # Memory O(len(b)); no arbitrary truncation of references.
    row = list(range(len(b) + 1))
    for i, x in enumerate(a, 1):
        next_row = [i]
        for j, y in enumerate(b, 1):
            next_row.append(min(next_row[-1] + 1, row[j] + 1, row[j - 1] + (x != y)))
        row = next_row
    return row[-1]


def stats(values):
    if not values:
        return {"n": 0, "p50_ms": None, "p95_ms": None}
    v = sorted(values)
    return {"n": len(v), "p50_ms": v[math.ceil(len(v) * .50) - 1],
            "p95_ms": v[math.ceil(len(v) * .95) - 1]}


def indexed(rows):
    result = {}
    for row in rows:
        if row["id"] in result:
            raise ValueError("duplicate clip ID")
        result[row["id"]] = row
    return result


def read_manifest(path):
    data = json.loads(Path(path).read_text(encoding="utf-8-sig"))
    if data["schema"] != 1:
        raise ValueError("unknown manifest schema")
    clips = indexed(data["clips"])
    if not clips:
        raise ValueError("empty corpus")
    for c in clips.values():
        if c["language"] not in ("ko", "en", "mixed"):
            raise ValueError("invalid language")
        if c["category"] not in ("sermon", "prayer", "scripture", "music", "silence", "mixed"):
            raise ValueError("invalid category")
        if not isinstance(c["reference"], str) or c["duration_ms"] <= 0:
            raise ValueError("invalid reference or duration")
        if len(c["sha256"]) != 64 or any(ch not in "0123456789abcdef" for ch in c["sha256"]):
            raise ValueError("invalid audio SHA-256")
        if c["category"] in ("music", "silence") and c["reference"].strip():
            raise ValueError("negative controls must have no intended intelligible speech")
    return clips


def read_runs(path):
    return indexed(json.loads(line) for line in Path(path).read_text(encoding="utf-8-sig").splitlines()
                   if line.strip())


def report(clips, runs):
    if set(clips) != set(runs):
        raise ValueError("incomplete or unmatched clip set")
    sums = {}
    times = {k: [] for k in ("first_partial_ms", "final_ms", "caption_ms")}
    negatives = {"clips": 0, "false_positive_clips": 0, "false_finals": 0, "minutes": 0}
    missed = finals = reference_utterances = observed_utterances = 0
    for key, ref in clips.items():
        r = runs[key]
        if r["audio_sha256"] != ref["sha256"] or r.get("duration_ms") != ref["duration_ms"]:
            raise ValueError("audio mismatch: " + key)
        if r.get("status") != "ok":
            raise ValueError("failed run: " + key)
        fs = r["finals"]
        if not isinstance(fs, list) or any(not isinstance(x.get("text"), str) for x in fs):
            raise ValueError("invalid final events")
        texts = [x["text"].strip() for x in fs if x["text"].strip()]
        hyp = " ".join(texts)
        finals += len(texts)
        if ref["category"] in ("music", "silence"):
            negatives["clips"] += 1
            negatives["false_positive_clips"] += bool(texts)
            negatives["false_finals"] += len(texts)
            negatives["minutes"] += ref["duration_ms"] / 60000
            continue
        missed += bool(ref["reference"].strip()) and not bool(hyp)
        units = chars if ref["language"] in ("ko", "mixed") else words
        a, b = units(ref["reference"]), units(hyp)
        terms = ref.get("terms", [])
        for group in (ref["language"], ref["language"] + "/" + ref["category"]):
            acc = sums.setdefault(group, {"errors": 0, "reference_units": 0, "clips": 0,
                                          "terms": 0, "term_hits": 0})
            acc["errors"] += distance(a, b)
            acc["reference_units"] += len(a)
            acc["clips"] += 1
            for term in terms:
                # One exact normalized term hit per annotated term per clip.
                term_words = words(term)
                hyp_words = words(hyp)
                if not term_words:
                    continue
                acc["terms"] += 1
                if ref["language"] == "ko":
                    hit = "".join(term_words) in "".join(hyp_words)
                else:
                    hit = any(hyp_words[i:i + len(term_words)] == term_words
                              for i in range(len(hyp_words) - len(term_words) + 1))
                acc["term_hits"] += hit
        if "reference_utterances" in ref:
            reference_utterances += ref["reference_utterances"]
            observed_utterances += len(texts)
        # Latency is supplied only for independently aligned events, not inferred
        # from decoder emission timestamps or the text of an arbitrary final.
        for k in times:
            value = r.get("latency", {}).get(k)
            if value is not None:
                if not isinstance(value, (float, int)) or not math.isfinite(value):
                    raise ValueError("invalid latency")
                times[k].append(value)
    for group, acc in sums.items():
        acc["metric"] = "WER" if group.split("/")[0] == "en" else (
            "CER (mixed-language diagnostic)" if group.split("/")[0] == "mixed" else "CER")
        acc["error_rate"] = acc["errors"] / acc["reference_units"] if acc["reference_units"] else None
        acc["term_recall"] = acc["term_hits"] / acc["terms"] if acc["terms"] else None
    negatives["false_finals_per_minute"] = (negatives["false_finals"] / negatives["minutes"]
                                             if negatives["minutes"] else None)
    return {"clips": len(clips), "accuracy": sums, "negative_controls": negatives,
            "missed_speech_clips": missed, "nonempty_finals": finals,
            "segmentation": {"annotated_reference_utterances": reference_utterances,
                             "finals_on_annotated_clips": observed_utterances},
            "latency": {k: stats(v) for k, v in times.items()}}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("manifest")
    ap.add_argument("whisper")
    ap.add_argument("nemo")
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    clips = read_manifest(a.manifest)
    results = {"whisper": report(clips, read_runs(a.whisper)),
               "nemo": report(clips, read_runs(a.nemo))}
    with Path(a.out).open("x", encoding="utf-8") as out:
        json.dump(results, out, ensure_ascii=False, indent=2)
        out.write("\n")


if __name__ == "__main__":
    main()
