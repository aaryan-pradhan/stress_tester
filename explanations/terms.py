#!/usr/bin/env python3
"""Keeps explanations/ a DAG: no term is used before the <dfn> that defines it.

Run after editing any page:  python3 explanations/terms.py
  1. exits 1 and lists every use of a term before its definition;
  2. links the first use of each earlier-defined term on every page to its definition;
  3. fills each page's <p class="defines"> and writes glossary.html (term, where, depends on).

A term is <dfn id="t-x">name</dfn>, optionally data-also="alias|alias". Matching is
whole words with an optional plural s/es, case-insensitive except for all-caps names.
"""
import html
import re
import sys
from pathlib import Path

HERE = Path(__file__).parent
PAGES = [
    "00-the-problem.html", "01-processes-and-files.html", "02-ipc-and-signals.html",
    "03-threads-and-locks.html", "04-network-and-event-loops.html", "05-the-whole-system.html",
    "06-part-1-network-ingestion.html", "07-part-2-state-and-queues.html",
    "08-part-3-worker-pools.html", "09-part-4-fuzzing-engine.html", "10-part-5-verdicts.html",
    "11-results-and-takeaways.html", "12-notes-corrected.html",
]
DFN = re.compile(r'<dfn id="([\w-]+)"(?: data-also="([^"]*)")?>(.*?)</dfn>', re.S)
TREF = re.compile(r'<a class="tref" href="[^"]*">(.*?)</a>', re.S)
UNCHECKED = re.compile(r'<header class="masthead">.*?</header>|<div class="(?:pager|offline-note)">.*?</div>'
                       r'|<(head|script|style|h2)\b.*?</\1>', re.S)
NO_LINK = {"a", "code", "pre", "h1", "h2", "h3", "dfn", "svg", "summary", "script", "style", "th"}


def text_of(fragment):
    return html.unescape(re.sub(r"<[^>]+>", " ", fragment))


def pattern(names):
    """All-caps names (PATH, EOF) match case-sensitively; everything else ignores case."""
    alt = "|".join(re.escape(n) if n.isupper() else "(?i:%s)" % re.escape(n)
                   for n in sorted(names, key=len, reverse=True))
    return re.compile(r"(?<![\w-])(?:%s)(?:e?s)?(?![\w-])" % alt)


def load():
    terms, pages = [], {}
    for p in PAGES:
        raw = TREF.sub(r"\1", (HERE / p).read_text())
        pages[p] = raw
        for m in DFN.finditer(raw):
            name = text_of(m.group(3)).strip()
            names = [name] + [a for a in (m.group(2) or "").split("|") if a]
            terms.append({"id": m.group(1), "name": name, "names": names, "page": p,
                          "re": pattern(names), "pos": m.start()})
    return terms, pages


def check(terms, pages):
    """Every term's text before its definition, across all earlier pages, must not mention it."""
    errors, ids = [], set()
    for t in terms:
        if t["id"] in ids:
            errors.append(f"duplicate id {t['id']}")
        ids.add(t["id"])
        for p in PAGES[: PAGES.index(t["page"]) + 1]:
            body = UNCHECKED.sub(" ", pages[p][: t["pos"]] if p == t["page"] else pages[p])
            body = text_of(DFN.sub(lambda m: m.group(3), body))
            m = t["re"].search(body)
            if m:
                ctx = " ".join(body[max(0, m.start() - 50): m.end() + 30].split())
                errors.append(f"{t['name']!r} (defined in {t['page']}) used earlier in {p}: …{ctx}…")
                break
    return errors


def link_first(raw, t, longer):
    """Wraps the first linkable mention of t in raw's <main>, skipping mentions inside longer terms."""
    head, sep, rest = raw.partition("<main>")
    if not sep:
        return raw
    parts = re.split(r"(<[^>]+>)", rest)
    depth = 0
    for i, part in enumerate(parts):
        if part.startswith("<"):
            tag = re.match(r"</?([a-zA-Z0-9]+)", part)
            if tag and tag.group(1).lower() in NO_LINK and not part.endswith("/>"):
                depth += -1 if part.startswith("</") else 1
            continue
        if depth:
            continue
        covered = [(m.start(), m.end()) for m in longer.finditer(part)] if longer else []
        for m in t["re"].finditer(part):
            if any(s <= m.start() and m.end() <= e for s, e in covered):
                continue
            href = f'{t["page"]}#{t["id"]}'
            parts[i] = f'{part[:m.start()]}<a class="tref" href="{href}">{m.group()}</a>{part[m.end():]}'
            return head + sep + "".join(parts)
    return raw


def main():
    terms, pages = load()
    errors = check(terms, pages)
    for e in errors:
        print(e)
    for p in PAGES:
        raw = pages[p]
        mine = [t for t in terms if t["page"] == p]
        earlier = [t for t in terms if PAGES.index(t["page"]) < PAGES.index(p)]
        for t in sorted(earlier, key=lambda t: -len(t["name"])):
            longer_names = [n for o in terms if len(o["name"]) > len(t["name"]) for n in o["names"]]
            raw = link_first(raw, t, pattern(longer_names) if longer_names else None)
        links = ", ".join(f'<a href="#{t["id"]}">{t["name"]}</a>' for t in mine)
        raw = re.sub(r'<p class="defines">.*?</p>',
                     f'<p class="defines"><span class="box-label">Defines</span>{links or "nothing new"}</p>',
                     raw, flags=re.S)
        (HERE / p).write_text(raw)
    rows = []
    for t in terms:
        raw = pages[t["page"]]
        para = text_of(raw[t["pos"]: raw.find("</p>", t["pos"])])
        uses = [o for o in terms if o is not t and PAGES.index(o["page"]) <= PAGES.index(t["page"])
                and (o["page"] != t["page"] or o["pos"] < t["pos"]) and o["re"].search(para)]
        deps = ", ".join(f'<a href="{o["page"]}#{o["id"]}">{o["name"]}</a>' for o in uses) or "—"
        n = PAGES.index(t["page"])
        rows.append(f'<tr><td><a href="{t["page"]}#{t["id"]}">{html.escape(t["name"])}</a></td>'
                    f'<td>{n}</td><td>{deps}</td></tr>')
    tpl = (HERE / "glossary.html").read_text()
    tpl = re.sub(r"<tbody>.*?</tbody>", "<tbody>\n" + "\n".join(rows) + "\n</tbody>", tpl, flags=re.S)
    (HERE / "glossary.html").write_text(tpl)
    print(f"{len(terms)} terms, {len(errors)} used before definition")
    sys.exit(1 if errors else 0)


if __name__ == "__main__":
    main()
