#!/usr/bin/env python3
"""Check the English dictionary of the web interface against its sources.

The interface is written in German; web/i18n-en.js maps German text to English
(see web/i18n.js for how the lookup works in the browser). This lists

  - German text in web/index.html with no entry, found the way the browser
    finds it: per "unit" (an element holding only text and inline markup),
    keyed by its inner HTML with whitespace collapsed;
  - keys of T()/Tn() calls in web/app.js with no entry;
  - German string literals in web/app.js with no entry -- adjacent literals
    joined by "+" count as one, which is how they reach the page;
  - entries whose German text no longer occurs anywhere (stale, warning only).

Exit status 1 when something is missing, so `make lint` fails on a feature
that would show German in the English interface.

  tools/i18n_check.py            check
  tools/i18n_check.py --missing  print the missing keys as JSON, for filling in
"""
import html
import json
import re
import sys
from html.parser import HTMLParser
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WEB = ROOT / "web"

INLINE = {"b", "i", "em", "strong", "code", "a", "span", "small", "kbd", "sup",
          "sub", "br", "abbr", "u", "s", "mark", "q", "time", "var", "wbr"}
VOID = {"br", "wbr", "input", "img", "meta", "link", "hr", "col", "area", "base",
        "embed", "source", "track", "param"}
SKIP = {"script", "style", "textarea", "input"}
ATTRS = ("title", "placeholder", "aria-label", "alt")

GERMAN = re.compile(r"[äöüßÄÖÜ]|\b(der|die|das|und|nicht|ist|ein|eine|mit|für|von|"
                    r"auf|wird|oder|kein|keine|noch|nur|bei|aus|zu|im|den|dem|des|"
                    r"bitte|Gerät|Datenpunkt|gespeichert|laden|lesen|schreiben)\b")


def norm(s: str) -> str:
    return re.sub(r"\s+", " ", s).strip()


def esc_text(s: str) -> str:
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;").replace("\xa0", "&nbsp;")


def esc_attr(s: str) -> str:
    return s.replace("&", "&amp;").replace('"', "&quot;").replace("\xa0", "&nbsp;")


class Node:
    def __init__(self, tag, attrs, parent):
        self.tag, self.attrs, self.parent, self.kids = tag, attrs, parent, []

    def text(self):
        return "".join(k if isinstance(k, str) else k.text() for k in self.kids)

    def inner(self):
        out = []
        for k in self.kids:
            if isinstance(k, str):
                out.append(esc_text(k))
            else:
                a = "".join(f' {n}="{esc_attr(v or "")}"' for n, v in k.attrs)
                out.append(f"<{k.tag}{a}>")
                if k.tag not in VOID:
                    out.append(k.inner())
                    out.append(f"</{k.tag}>")
        return "".join(out)

    def inline_only(self):
        return all(isinstance(k, str) or (k.tag in INLINE and k.inline_only()) for k in self.kids)


class Tree(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.root = Node("#root", [], None)
        self.cur = self.root

    def handle_starttag(self, tag, attrs):
        n = Node(tag, attrs, self.cur)
        self.cur.kids.append(n)
        if tag not in VOID:
            self.cur = n

    def handle_startendtag(self, tag, attrs):
        self.cur.kids.append(Node(tag, attrs, self.cur))

    def handle_endtag(self, tag):
        n = self.cur
        while n is not self.root and n.tag != tag:
            n = n.parent
        if n is not self.root:
            self.cur = n.parent

    def handle_data(self, data):
        self.cur.kids.append(data)


def html_keys(path: Path):
    t = Tree()
    t.feed(path.read_text(encoding="utf-8"))
    keys = []

    def attrs(n):
        for name, v in n.attrs:
            if name in ATTRS and v and v.strip():
                keys.append(norm(v))

    def walk(n):
        if n.tag in SKIP or dict(n.attrs).get("translate") == "no":
            return
        attrs(n)
        if n.inline_only() and n.text().strip():
            keys.append(norm(n.inner()))
            for d in descendants(n):
                attrs(d)
            return
        for k in n.kids:
            if isinstance(k, str):
                if k.strip():
                    keys.append(norm(k))
            else:
                walk(k)

    def descendants(n):
        for k in n.kids:
            if not isinstance(k, str):
                yield k
                yield from descendants(k)

    body = next((k for k in descendants(t.root) if k.tag == "body"), t.root)
    walk(body)
    if title := next((k for k in descendants(t.root) if k.tag == "title"), None):
        keys.append(norm(title.text()))
    return keys


def js_tokens(src: str):
    """Strings, template literals and the rest of app.js, in order.

    Just enough of a tokenizer for this file: comments are dropped, regex
    literals are recognised by what precedes them, and a template literal is
    returned with its ${...} parts replaced by {1}, {2}, ... (the form t()
    takes), plus a flag that it had any."""
    out, i, n = [], 0, len(src)
    prev = ""
    while i < n:
        c = src[i]
        if src.startswith("//", i):
            i = src.find("\n", i)
            i = n if i < 0 else i
            continue
        if src.startswith("/*", i):
            i = src.index("*/", i) + 2
            continue
        if c in "\"'":
            j, buf = i + 1, []
            while src[j] != c:
                if src[j] == "\\":
                    buf.append(json.loads('"\\' + src[j + 1] + '"') if src[j + 1] in 'nt"\\/' else src[j + 1])
                    j += 2
                    continue
                buf.append(src[j])
                j += 1
            out.append(("str", "".join(buf)))
            prev, i = "str", j + 1
            continue
        if c == "`":
            j, buf, k, holes = i + 1, [], 0, 0
            while src[j] != "`":
                if src[j] == "\\":
                    buf.append(src[j + 1])
                    j += 2
                    continue
                if src.startswith("${", j):
                    depth, j = 1, j + 2
                    while depth:
                        if src[j] == "{":
                            depth += 1
                        elif src[j] == "}":
                            depth -= 1
                        elif src[j] == "`":
                            # nested template: skip to its end
                            j += 1
                            while src[j] != "`":
                                j += 2 if src[j] == "\\" else 1
                        elif src[j] in "\"'":
                            q, j = src[j], j + 1
                            while src[j] != q:
                                j += 2 if src[j] == "\\" else 1
                        elif src[j] == "/" and src[:j].rstrip()[-1:] in "(,=:[!&|?{};":
                            # a regex literal inside ${...}
                            j += 1
                            while src[j] != "/":
                                j += 2 if src[j] == "\\" else 1
                        j += 1
                    holes += 1
                    buf.append("{%d}" % holes)
                    continue
                buf.append(src[j])
                j += 1
            out.append(("tpl" if holes else "str", "".join(buf)))
            prev, i = "str", j + 1
            continue
        if c == "/" and prev in ("", "op"):
            j = i + 1
            cls = False
            while src[j] != "/" or cls:
                if src[j] == "\\":
                    j += 1
                elif src[j] == "[":
                    cls = True
                elif src[j] == "]":
                    cls = False
                j += 1
            i = j + 1
            while i < n and src[i].isalpha():
                i += 1
            prev = "str"
            continue
        if c.isspace():
            i += 1
            continue
        m = re.match(r"[A-Za-z_$][\w$]*|\d[\w.]*", src[i:])
        if m:
            w = m.group(0)
            out.append(("id", w))
            prev = "op" if w in ("return", "typeof", "case", "in", "of", "else", "new", "throw") else "id"
            i += len(w)
            continue
        out.append(("op", c))
        prev = "id" if c in ")]}" else "op"
        i += 1
    return out


def js_keys(path: Path):
    src = path.read_text(encoding="utf-8")
    # Regions marked /* i18n-off ... */ ... /* i18n-on */ are not interface
    # text (generated config files, values the firmware expects).
    src = re.sub(r"/\* i18n-off.*?/\* i18n-on \*/", lambda m: "\n" * m.group(0).count("\n"), src, flags=re.S)
    toks = js_tokens(src)
    t_keys, literals, templates = [], [], []
    called = set()
    i = 0
    while i < len(toks):
        kind, v = toks[i]
        if kind == "id" and v in ("T", "Tn") and i + 1 < len(toks) and toks[i + 1] == ("op", "("):
            j = i + 2
            if v == "Tn":
                # tn(n, "one", "many"): skip to the first string
                while j < len(toks) and toks[j][0] not in ("str", "tpl"):
                    j += 1
            for _ in range(2 if v == "Tn" else 1):
                parts = []
                while j < len(toks) and toks[j][0] == "str":
                    parts.append(toks[j][1])
                    if toks[j + 1] == ("op", "+") and toks[j + 2][0] == "str":
                        j += 2
                    else:
                        j += 1
                        break
                if parts:
                    t_keys.append("".join(parts))
                    called.add(j)
                if toks[j] == ("op", ","):
                    j += 1
            i += 1
            continue
        i += 1
    called_keys = set(t_keys)
    # every run of literals joined by "+"
    i = 0
    while i < len(toks):
        kind, v = toks[i]
        if kind in ("str", "tpl"):
            parts, tpl, j = [v], kind == "tpl", i
            while j + 2 < len(toks) and toks[j + 1] == ("op", "+") and toks[j + 2][0] in ("str", "tpl"):
                j += 2
                parts.append(toks[j][1])
                tpl = tpl or toks[j][0] == "tpl"
            s = "".join(parts)
            before = toks[i - 2] if i >= 2 else None
            in_t = i >= 2 and toks[i - 1] == ("op", "(") and before[0] == "id" and before[1] in ("T", "Tn")
            in_tn = i >= 1 and toks[i - 1] == ("op", ",") and any(
                toks[k] == ("id", "Tn") for k in range(max(0, i - 8), i))
            if s not in called_keys and GERMAN.search(re.sub(r"<[^>]*>", " ", s)) and not s.lstrip().startswith("#"):
                (templates if tpl else literals).append(s)
            i = j + 1
            continue
        i += 1
    return t_keys, literals, templates


def html_fragment_keys(s: str):
    """German literals that are markup (innerHTML) are looked up per unit."""
    if "<" not in s:
        return [norm(s)]
    t = Tree()
    t.feed(s)
    out = []

    def walk(n):
        if n.tag in SKIP:
            return
        if n is not t.root and n.inline_only() and n.text().strip():
            out.append(norm(n.inner()))
            return
        if n is t.root and n.inline_only() and n.text().strip():
            out.append(norm(n.inner()))
            return
        for k in n.kids:
            if isinstance(k, str):
                if k.strip():
                    out.append(norm(k))
            else:
                walk(k)

    walk(t.root)
    return out


def load_dict():
    src = (WEB / "i18n-en.js").read_text(encoding="utf-8")
    body = src[src.index("{"): src.rindex("}") + 1]
    return json.loads(body)


def main():
    d = load_dict()
    want = {}
    for k in html_keys(WEB / "index.html"):
        if GERMAN.search(k) or re.search(r"[A-Za-zÄÖÜäöüß]{3,}", k):
            want.setdefault(k, "index.html")
    t_keys, literals, templates = js_keys(WEB / "app.js")
    for k in t_keys:
        want.setdefault(k, "app.js t()")
    for lit in literals:
        for k in html_fragment_keys(lit):
            if GERMAN.search(k):
                want.setdefault(k, "app.js")
    for tp in templates:
        # Markup with values in it: the fixed units around the values are
        # translated in the page; a unit that holds a value needs T().
        for k in (html_fragment_keys(tp) if "<" in tp else [norm(tp)]):
            if re.search(r"\{\d+\}", k):
                if re.sub(r"\{\d+\}|<[^>]*>|[\s\W\d]", "", k):
                    want.setdefault(k, "app.js template, needs T()")
            elif GERMAN.search(k) or re.search(r"[a-zäöüß]{3,}", k):
                want.setdefault(k, "app.js")
    # Every text of the page needs an entry, also one that reads the same in
    # English ("Status": "Status"): otherwise a forgotten translation and a
    # word that needs none look alike. Bare names and numbers are exempt.
    missing = {k: v for k, v in want.items() if k not in d and re.search(r"[äöüÄÖÜß]|[a-z]{2,}", re.sub(r"<[^>]*>|\{\d+\}", "", k))}
    # Same text in both languages needs no entry ("Status", "MQTT", "CAN-Bus").
    if "--missing" in sys.argv:
        print(json.dumps({k: "" for k in missing}, ensure_ascii=False, indent=1))
        return 0
    for k, where in missing.items():
        print(f"missing ({where}): {k[:160]}")
    # Texts the firmware sends and the page shows as they are (the reset
    # reason, for one) are translated in the page too, so main/ counts.
    every = (WEB / "index.html").read_text(encoding="utf-8") + (WEB / "app.js").read_text(encoding="utf-8") \
        + "".join(p.read_text(encoding="utf-8", errors="replace") for p in sorted((ROOT / "main").glob("*.c")))
    flat = norm(html.unescape(every))
    stale = [k for k in d if k not in want and norm(re.sub(r"<[^>]+>", "", k))[:40] not in flat]
    for k in stale:
        print(f"warning: unused entry: {k[:120]}")
    print(f"i18n: {len(want)} texts, {len(d)} entries, {len(missing)} missing, {len(stale)} unused")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
