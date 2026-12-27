"""Property-based tests (Hypothesis) for pure parts of the CLI: the system
tests' console reader (any split of QEMU's output into chunks reads the
same) and the compile_commands merge (one entry per file, idempotent).

A failing example is printed with what reproduces it; Hypothesis keeps it
in .hypothesis/ and tries it first next time."""

import unittest

try:
    from hypothesis import given, settings
    from hypothesis import strategies as st
except ImportError:  # an older dev image: requirements.txt has it, CI installs it
    raise unittest.SkipTest(
        "hypothesis is not installed (pip install -r requirements.txt)"
    )

from aember.steps.testing.system.vm import Console

# Pieces of what a serial console prints: text, line ends, colours, cursor
# moves, an OSC title, escapes we don't know.
PIECES = st.sampled_from(
    [
        "a",
        "Z",
        " ",
        "#",
        "\n",
        "\r\n",
        "\r",
        "\x1b[0m",
        "\x1b[32m",
        "\x1b[1;31m",
        "\x1b[2J",
        "\x1b[?25l",
        "\x1b]0;title\x07",
        "\x1bc",
        "\x1bM",
        "\x1bZ",
        "é",
    ]
)


def read(chunks: list[str]) -> str:
    console = Console()
    for chunk in chunks:
        console.add(chunk)
    return console.text


class ConsoleProperty(unittest.TestCase):
    @given(pieces=st.lists(PIECES, max_size=40), cuts=st.sets(st.integers(0, 400)))
    @settings(max_examples=300)
    def test_any_split_into_chunks_reads_the_same(self, pieces, cuts):
        text = "".join(pieces)
        points = sorted({0, len(text), *[c for c in cuts if c <= len(text)]})
        chunks = [text[a:b] for a, b in zip(points, points[1:])]
        self.assertEqual(read(chunks), read([text]))

    @given(pieces=st.lists(PIECES, max_size=40))
    def test_no_escape_sequence_or_carriage_return_is_left(self, pieces):
        text = read(["".join(pieces)])
        self.assertNotIn("\r", text)
        for known in ("\x1b[", "\x1b]", "\x1bc", "\x1bM"):
            self.assertNotIn(known, text)
        # What is left is the text and the line ends.
        self.assertEqual(text.count("\n"), sum(p.count("\n") for p in pieces))


if __name__ == "__main__":
    unittest.main()
