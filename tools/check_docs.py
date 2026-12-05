#!/usr/bin/env python3
"""
Check that the numbers quoted in the prose match the latest measured reports.

    python3 tools/check_docs.py [extra.md ...]

Sources of truth: docs/test-report.md (written by tests/acceptance.py) and
docs/gap-stats.md (written by tests/gap_stats.py). Every Markdown file in the
repo (plus any extra files given, e.g. the Devpost text) is scanned for test
counts, kill counts and the kill-gap statistics; anything that disagrees is
printed and the exit status is 1.
"""
import glob, os, re, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def read(p):
    with open(p, encoding="utf-8") as f:
        return f.read()


def truth():
    rep = read(os.path.join(ROOT, "docs/test-report.md"))
    m = re.search(r"\*\*(\d+)/(\d+) passed\*\*", rep)
    passed, total = int(m.group(1)), int(m.group(2))
    gap = read(os.path.join(ROOT, "docs/gap-stats.md"))
    n = int(re.search(r"gap_stats\.py -n (\d+)", gap).group(1))
    g = re.search(r"Takeover gap min/median/max ([\d.]+) / ([\d.]+) / ([\d.]+) ms", gap).groups()
    hb = re.search(r"hand-back gap ([\d.]+) / ([\d.]+) / ([\d.]+) ms", gap).groups()
    return {"passed": passed, "total": total, "kills": n, "gap": g, "handback": hb}


def check(path, t):
    bad = []
    text = read(path)
    for i, line in enumerate(text.splitlines(), 1):
        def flag(msg):
            bad.append(f"{os.path.relpath(path, ROOT)}:{i}: {msg}: {line.strip()[:140]}")
        for a, b in re.findall(r"\b(\d+)/(\d+) passed", line):
            if (int(a), int(b)) != (t["passed"], t["total"]):
                flag(f"says {a}/{b} passed, report has {t['passed']}/{t['total']}")
        for a in re.findall(r"\b(\d+) (?:behaviours|acceptance tests)\b", line):
            if int(a) != t["total"]:
                flag(f"says {a} tests, report has {t['total']}")
        for a in re.findall(r"gap_stats\.py -n (\d+)", line):
            if int(a) != t["kills"]:
                flag(f"gap_stats -n {a}, report used -n {t['kills']}")
        for a in re.findall(r"\b(?:over|Over|of|across) (\d+) kills", line):
            if int(a) != t["kills"]:
                flag(f"{a} kills, report has {t['kills']}")
        m = re.search(r"median ([\d.]+) ms", line)
        if m and "kill" in line.lower() and "hand" not in line.lower() and m.group(1) != t["gap"][1]:
            flag(f"kill-gap median {m.group(1)}, report {t['gap'][1]}")
        for w in re.findall(r"\b(?:worst|max(?:imum)?|longest) ([\d.]+) ms over \d+ kills", line):
            if w not in (t["gap"][2], t["handback"][2]):
                flag(f"worst {w} ms over the kills, report max {t['gap'][2]} (hand-back {t['handback'][2]})")
        for tri in re.findall(r"([\d.]+) / ([\d.]+) / ([\d.]+)(?: ms)?", line):
            if ("gap" in line.lower() or "kill" in line.lower()) and "earlier" not in line.lower() and tri not in (t["gap"], t["handback"]) \
                    and all("." in x for x in tri) and float(tri[2]) < 50:
                flag(f"min/median/max {'/'.join(tri)} matches neither {'/'.join(t['gap'])} nor {'/'.join(t['handback'])}")
        m = re.search(r"([\d.]+) - ([\d.]+) ms \(median ([\d.]+) ms\)", line)
        if m and (m.group(1), m.group(3), m.group(2)) not in (t["gap"], t["handback"]):
            flag(f"range {m.group(1)}-{m.group(2)} median {m.group(3)} matches neither the takeover "
                 f"{'/'.join(t['gap'])} nor the hand-back {'/'.join(t['handback'])} statistics")
    return bad


def main():
    t = truth()
    files = [p for p in glob.glob(os.path.join(ROOT, "**/*.md"), recursive=True)
             if "/vm" not in p and "/build/" not in p and not p.endswith(("test-report.md", "gap-stats.md"))]
    files += sys.argv[1:]
    bad = [b for p in files for b in check(p, t)]
    print(f"truth: {t['passed']}/{t['total']} tests, {t['kills']} kills, takeover gap "
          f"{'/'.join(t['gap'])} ms, hand-back {'/'.join(t['handback'])} ms; {len(files)} files checked")
    for b in bad:
        print(b)
    print("OK" if not bad else f"{len(bad)} mismatch(es)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
