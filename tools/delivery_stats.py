"""Summarize RTVCAM ETW text exports. One file per stable panel condition."""
import argparse
from collections import Counter, defaultdict
from math import ceil
from pathlib import Path
import re
from statistics import median


def summarize(path, offset, seconds):
    raw = path.read_bytes()
    text = raw.decode("utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig")
    commits, deliveries = [], []
    for line in text.splitlines():
        event = re.search(r"RTVCAM (commit|delivery) ", line)
        if not event:
            continue
        fields = dict(re.findall(r"(\w+)=(\w+)", line[event.end():]))
        row = {k: int(v) if v.isdecimal() else v for k, v in fields.items()}
        (commits if event[1] == "commit" else deliveries).append(row)

    if not commits or not deliveries:
        raise ValueError("servono eventi commit e delivery di entrambi i processi")
    hz, = {c["hz"] for c in commits}
    start = min(c["converted"] for c in commits) + round(offset * hz)
    stop = start + round(seconds * hz)
    if max(c["converted"] for c in commits) < stop:
        raise ValueError("acquisizione troppo breve, includere qualche secondo di margine")

    def key(row):
        return row["session"], row["seq"]

    lookup = {key(c): c for c in commits if c["ok"]}
    samples = defaultdict(list)
    panels, kinds = Counter(), Counter()
    for c in commits:
        if start <= c["converted"] < stop:
            panels[c["panel"]] += 1
            samples["download/conversione"].append(c["converted"] - c["start"])
            samples["WantsFrame"].append(c["checked"] - c["converted"])
            if c["panel"] == "copy":
                samples["Submit"].append(c["submitted"] - c["checked"])
            if not c["ok"]:
                panels["commit fallito"] += 1

    unmatched = 0
    for d in deliveries:
        if not start <= d["queued"] < stop:
            continue
        kinds[d["kind"]] += 1
        if d["wait"]:
            samples["attesa consumer"].append(d["wait"])
        if d["kind"] != "fresh":
            continue
        c = lookup.get(key(d))
        if not c or not c["converted"] <= c["commit"] <= d["acquired"] <= d["queued"]:
            unmatched += 1
            continue
        samples["commit → acquisizione"].append(d["acquired"] - c["commit"])
        samples["acquisizione → coda"].append(d["queued"] - d["acquired"])
        samples["conversione finita → coda"].append(d["queued"] - c["converted"])

    print(f"{path} ({seconds:g} s)   pannello {dict(panels)}   consegne {dict(kinds)}")
    print(f"fps totali {sum(kinds.values()) / seconds:.2f}   nuovi {kinds['fresh'] / seconds:.2f}"
          f"   nuovi senza correlazione valida {unmatched}")
    for name, ticks in samples.items():
        values = sorted(t * 1000 / hz for t in ticks)
        p95 = values[ceil(.95 * len(values)) - 1]
        print(f"{name:28} n={len(values):5}   mediana {median(values):8.3f} ms   P95 {p95:8.3f} ms")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("files", nargs="+", type=Path)
    parser.add_argument("--offset", type=float, default=2)
    parser.add_argument("--seconds", type=float, default=60)
    args = parser.parse_args()
    if args.seconds <= 0 or args.offset < 0:
        parser.error("durata positiva e offset non negativo richiesti")
    for path in args.files:
        try:
            summarize(path, args.offset, args.seconds)
        except (ValueError, KeyError, OSError) as exc:
            parser.error(f"{path} — {exc}")
