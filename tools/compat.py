#!/usr/bin/env python3
"""Updates COMPATIBILITY.md and README.md from docs/compatibility.csv.

    python tools/compat.py            writes COMPATIBILITY.md and README.md
    python tools/compat.py --check    fails if either file would change
"""
import argparse
import collections
import csv
import html
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
CSV_PATH = ROOT / "docs/compatibility.csv"
COMPAT_MD = ROOT / "COMPATIBILITY.md"
README_MD = ROOT / "README.md"

CONSOLES = ("durango", "scarlett")
STATE_LABELS = collections.OrderedDict([
    ("playable", "Playable"),
    ("in-game", "In-game"),
    ("menu", "Menu"),
    ("intro", "Intro"),
    ("boots", "Boots"),
    ("nothing", "Nothing"),
])
ID_RE = re.compile(r"^[0-9A-F]{8}$")


def load_entries():
    if not CSV_PATH.exists():
        raise SystemExit(f"missing {CSV_PATH}")
    with CSV_PATH.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        if reader.fieldnames != ["id", "console", "state", "title", "notes"]:
            raise SystemExit(f"unexpected CSV header in {CSV_PATH}: {reader.fieldnames}")
        entries = []
        seen = set()
        for idx, row in enumerate(reader, start=2):
            tid = (row["id"] or "").strip().upper()
            console = (row["console"] or "").strip().lower()
            state = (row["state"] or "").strip().lower()
            title = (row["title"] or "").strip()
            notes = (row["notes"] or "").strip()
            if not ID_RE.match(tid):
                raise SystemExit(f"{CSV_PATH}:{idx}: invalid 8-hex title ID '{tid}'")
            if tid in seen:
                raise SystemExit(f"{CSV_PATH}:{idx}: duplicate title ID '{tid}'")
            if console not in CONSOLES:
                raise SystemExit(f"{CSV_PATH}:{idx}: invalid console '{console}'")
            if state not in STATE_LABELS:
                raise SystemExit(f"{CSV_PATH}:{idx}: invalid state '{state}'")
            if not title:
                raise SystemExit(f"{CSV_PATH}:{idx}: empty title")
            seen.add(tid)
            entries.append({
                "id": tid,
                "console": console,
                "state": state,
                "title": title,
                "notes": notes,
            })
    return entries


def replace_block(text, begin_tag, end_tag, body):
    if begin_tag not in text or end_tag not in text:
        raise SystemExit(f"missing markers {begin_tag} / {end_tag}")
    before, rest = text.split(begin_tag, 1)
    _, after = rest.split(end_tag, 1)
    return f"{before}{begin_tag}\n{body.rstrip()}\n{end_tag}{after}"


def format_table(rows):
    title_w = max([len("Title"), *(len(r["title"]) for r in rows)])
    id_w = max(len("ID"), 10)
    state_w = max([len("State"), *(len(STATE_LABELS[r["state"]]) + 4 for r in rows)])
    notes_w = max([len("Notes"), *(len(r["notes"]) for r in rows)])
    lines = [
        f"| {'Title':<{title_w}} | {'ID':<{id_w}} | {'State':<{state_w}} | {'Notes':<{notes_w}} |",
        f"| {'-' * title_w} | {'-' * id_w} | {'-' * state_w} | {'-' * notes_w} |",
    ]
    for r in rows:
        label = f"**{STATE_LABELS[r['state']]}**"
        id_cell = f"`{r['id']}`"
        lines.append(
            f"| {r['title']:<{title_w}} | {id_cell:<{id_w}} | {label:<{state_w}} | {r['notes']:<{notes_w}} |"
        )
    return "\n".join(lines)


def update_showcase_table(table_html, by_title):
    headers = re.findall(r"<th>(.*?)</th>", table_html)
    if not headers:
        return table_html
    rows = list(re.finditer(r"<tr>\s*(.*?)\s*</tr>", table_html, re.S))
    if len(rows) < 3:
        return table_html
    state_row = rows[2]
    cells = re.findall(r"<td[^>]*>(.*?)</td>", state_row.group(1))
    if len(cells) != len(headers):
        return table_html
    new_cells = []
    for raw_h, old_state in zip(headers, cells):
        plain_title = html.unescape(raw_h).strip()
        state = by_title.get(plain_title.lower())
        new_cells.append(f'    <td align="center">{STATE_LABELS[state] if state else old_state}</td>')
    replacement = "<tr>\n" + "\n".join(new_cells) + "\n  </tr>"
    return table_html[:state_row.start()] + replacement + table_html[state_row.end():]


def build_readme_block(current_block, entries):
    by_console = {
        c: [e for e in entries if e["console"] == c]
        for c in CONSOLES
    }
    tables = list(re.finditer(r"<table>.*?</table>", current_block, re.S))
    updated = current_block
    if len(tables) >= 2:
        for console, match in zip(reversed(CONSOLES), reversed(tables[:2])):
            by_title = {e["title"].lower(): e["state"] for e in by_console[console]}
            new_tbl = update_showcase_table(match.group(0), by_title)
            updated = updated[:match.start()] + new_tbl + updated[match.end():]

    shown_durango = 5
    shown_scarlett = 5
    extra_durango = max(0, len(by_console["durango"]) - shown_durango)
    extra_scarlett = max(0, len(by_console["scarlett"]) - shown_scarlett)
    updated = re.sub(
        r"\[\+\d+ titles\]\(COMPATIBILITY\.md#xbox-one\)",
        f"[+{extra_durango} titles](COMPATIBILITY.md#xbox-one)",
        updated,
    )
    updated = re.sub(
        r"\[\+\d+ titles\]\(COMPATIBILITY\.md#xbox-series-xs\)",
        f"[+{extra_scarlett} titles](COMPATIBILITY.md#xbox-series-xs)",
        updated,
    )

    counts = collections.Counter(e["state"] for e in entries)
    parts = [f"**{counts[k]}** {k}" for k in STATE_LABELS if counts[k] > 0]
    summary = f"{len(entries)} titles tried: " + " · ".join(parts)
    updated = re.sub(r"^\d+ titles tried: .*$", summary, updated, flags=re.M)
    return updated


def sync_file(path, new_text, check_only):
    old_text = path.read_text(encoding="utf-8")
    if old_text == new_text:
        return True
    if check_only:
        print(f"{path.relative_to(ROOT)} is out of date; run: python tools/compat.py", file=sys.stderr)
        return False
    path.write_text(new_text, encoding="utf-8", newline="\n")
    print(f"wrote {path.relative_to(ROOT)} ({len(new_text)} characters)")
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    entries = load_entries()
    compat_text = COMPAT_MD.read_text(encoding="utf-8")
    for console in CONSOLES:
        rows = [e for e in entries if e["console"] == console]
        compat_text = replace_block(
            compat_text,
            f"<!-- compat:{console}:begin -->",
            f"<!-- compat:{console}:end -->",
            format_table(rows),
        )

    readme_text = README_MD.read_text(encoding="utf-8")
    begin_tag, end_tag = "<!-- compat:begin -->", "<!-- compat:end -->"
    if begin_tag not in readme_text or end_tag not in readme_text:
        raise SystemExit(f"missing {begin_tag} / {end_tag} in README.md")
    current_block = readme_text.split(begin_tag, 1)[1].split(end_tag, 1)[0]
    readme_text = replace_block(
        readme_text,
        begin_tag,
        end_tag,
        build_readme_block(current_block.strip("\n"), entries),
    )

    ok1 = sync_file(COMPAT_MD, compat_text, args.check)
    ok2 = sync_file(README_MD, readme_text, args.check)
    return 0 if (ok1 and ok2) else 1


if __name__ == "__main__":
    sys.exit(main())
