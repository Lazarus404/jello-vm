"""Readers for the pinned Unicode 16.0.0 UCD files that the std table generators share."""
import os
import re

UCD = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "third_party", "ucd-16.0.0")
VERSION = "16.0.0"


def check(*names):
    """Fails unless each file names itself as version 16.0.0. UnicodeData.txt names no version."""
    for name in names:
        with open(os.path.join(UCD, name), encoding="utf-8") as source:
            found = next((match.group(1) for match in map(re.compile(r"-(\d+\.\d+\.\d+)\.txt").search, source) if match), None)
        assert found == VERSION, name + " is not Unicode " + VERSION


def lines(name):
    """The semicolon-separated fields of each data line in NAME, comments removed."""
    with open(os.path.join(UCD, name), encoding="utf-8") as source:
        for line in source:
            line = line.split("#", 1)[0].strip()
            if line:
                yield [field.strip() for field in line.split(";")]


def ranges(name, keep):
    """Yields (code point, value) for every code point a property file gives a value KEEP accepts."""
    for fields in lines(name):
        if keep(fields[1]):
            first, _, last = fields[0].partition("..")
            for cp in range(int(first, 16), int(last or first, 16) + 1):
                yield cp, fields[1]


def unicode_data():
    """General categories (ranges expanded), non-zero combining classes, and decomposition
    mappings as (compatibility, code points) from UnicodeData.txt."""
    category, ccc, decomp = {}, {}, {}
    first = None
    for fields in lines("UnicodeData.txt"):
        cp = int(fields[0], 16)
        if fields[1].endswith(", First>"):
            first = cp
            continue
        for each in range(first if fields[1].endswith(", Last>") else cp, cp + 1):
            category[each] = fields[2]
        if fields[3] != "0":
            ccc[cp] = int(fields[3])
        if fields[5]:
            bits = fields[5].split()
            compat = bits[0].startswith("<")
            decomp[cp] = (compat, tuple(int(x, 16) for x in bits[1 if compat else 0:]))
    return category, ccc, decomp


def compositions(ccc, decomp):
    """The primary composites: {(first, second): composed} for canonical pairs that are neither
    excluded nor start with a non-starter."""
    exclusions = {int(fields[0], 16) for fields in lines("CompositionExclusions.txt")}
    return {values: cp for cp, (compat, values) in decomp.items()
            if not compat and len(values) == 2 and cp not in exclusions and not ccc.get(values[0], 0)}
