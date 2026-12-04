"""Extract compact radical/stroke ranks from Chromium's ICU collation source."""

from pathlib import Path
import sys


def main(source, output):
    ranges = []
    rank = 0
    for line in source.read_text(encoding="utf-8").splitlines():
        if not line.startswith("[radical ") or ":" not in line:
            continue
        characters = line.split(":", 1)[1].split("]", 1)[0]
        i = 0
        while i < len(characters):
            first = last = ord(characters[i])
            i += 1
            if characters[i:i + 1] == "-":
                last = ord(characters[i + 1])
                i += 2
            ranges.append((first, last, rank))
            rank += last - first + 1
    ranges.sort()
    if not ranges or any(a[1] >= b[0] for a, b in zip(ranges, ranges[1:])):
        raise ValueError("Invalid ICU Han radical ranges")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text("".join(f"  {{{a}, {b}, {r}}},\n" for a, b, r in ranges),
                      encoding="ascii")


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
