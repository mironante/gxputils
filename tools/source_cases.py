"""Whole shaders on one line, for features that the fixed interface of expression_cases.py does not have:
halves, colors in the form of their target, buffers, attributes as they lie in memory and shadow maps.

Each line of tests/sources.sha256 holds a digest and a source.
"""
from pathlib import Path
import zlib

RECORD = Path(__file__).resolve().parents[1] / "tests/sources.sha256"


def case(text):
    """The name, stage and source of one line. The name stays the same when others are added,
    because the file stores a hash of it."""
    return f"source{zlib.crc32(text.encode()):08x}", "vertex" if "POSITION" in text else "fragment", text + "\n"


def recorded():
    """Maps each source to its digest."""
    lines = RECORD.read_text().splitlines() if RECORD.exists() else []
    return {text: digest for digest, text in (line.split(" ", 1) for line in lines)}
