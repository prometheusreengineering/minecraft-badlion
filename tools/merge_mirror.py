#!/usr/bin/env python3
"""Reference prototype of the catalog merge later ported to C in src/blunlock.c.

It mirrors the early version of the getAvailableCosmetics merge -- catalog items
(everything becomes owned) plus genuinely-owned items not already in the
catalog, with "active":true injected for equipped ids -- doing the same
string-level surgery the C does, so the logic could be validated in Python
first. The demo at the bottom runs it against captured files and prints a few
sanity checks; it is not used at runtime.

Run directly to execute the demo:  python merge_mirror.py
(The newer, fuller build logic lives in src/blunlock.c's build_merged_locked.)
"""
import json
import re
from collections import Counter


def inner_array(src):
    """Return the text inside the top-level "cosmetics":[ ... ] array."""
    i = src.index('"cosmetics"')
    i = src.index('[', i)
    depth = 0
    j = i
    in_str = False
    esc = False
    while j < len(src):
        c = src[j]
        if in_str:
            if esc:            esc = False
            elif c == '\\':    esc = True
            elif c == '"':     in_str = False
        else:
            if c == '"':       in_str = True
            elif c == '[':     depth += 1
            elif c == ']':
                depth -= 1
                if depth == 0:
                    break
        j += 1
    return src[i + 1:j]


def split_items(arr):
    """Split an array body into its top-level {object} strings."""
    items = []
    depth = 0
    in_str = False
    esc = False
    start = None
    for k, c in enumerate(arr):
        if in_str:
            if esc:            esc = False
            elif c == '\\':    esc = True
            elif c == '"':     in_str = False
        else:
            if c == '"':
                in_str = True
            elif c == '{':
                if depth == 0:
                    start = k
                depth += 1
            elif c == '}':
                depth -= 1
                if depth == 0:
                    items.append(arr[start:k + 1])
    return items


def first_id(obj):
    """Read the first "cosmeticId":N from an object string."""
    m = obj.find('"cosmeticId"')
    p = m + 12
    while obj[p] in ': "':
        p += 1
    j = p
    while j < len(obj) and obj[j].isdigit():
        j += 1
    return int(obj[p:j])


def strip_active(obj):
    """Remove any existing "active":true|false from an object string."""
    return re.sub(r',?"active":(?:true|false)', '', obj)


def build(catalog, real, equipped):
    """Merge the catalog and real-owned lists into one response string."""
    cat_items = split_items(inner_array(catalog))
    cat_ids = set(first_id(o) for o in cat_items)

    out = []
    for o in cat_items:
        if first_id(o) in equipped:
            o = '{"active":true,' + o[1:]
        out.append(o)

    for o in split_items(inner_array(real)):
        cid = first_id(o)
        if cid in cat_ids:          # the catalog pass already emitted this id
            continue
        o = strip_active(o)
        if cid in equipped:
            o = '{"active":true,' + o[1:]
        out.append(o)

    return '{"cosmetics":[' + ','.join(out) + ']}'


def _demo():
    catalog = open(r'C:\badlion-probe\catalog.json', encoding='utf-8').read()
    real = open(r'C:\badlion-dump\avail_ret_1.json', encoding='utf-8').read()
    equipped = {101, 1438, 169, 11}

    result = build(catalog, real, equipped)
    d = json.loads(result)                       # must parse
    ids = [c['cosmeticId'] for c in d['cosmetics']]
    active = sorted(c['cosmeticId'] for c in d['cosmetics'] if c.get('active') is True)
    dups = {k: v for k, v in Counter(ids).items() if v > 1}

    print("parses OK, total items:", len(ids))
    print("has 1438 (real-owned unique):", 1438 in ids)
    print("has 169 (real-owned unique):", 169 in ids)
    print("active:", active, " expected:", sorted(equipped))
    print("duplicate ids:", dups if dups else "none")


if __name__ == "__main__":
    _demo()
