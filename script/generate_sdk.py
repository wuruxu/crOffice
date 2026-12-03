"""Generate editor declarations and the API reference from the packaged SDK catalog."""

import argparse
import json
import subprocess
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="check existing outputs")
    parser.add_argument("--stamp", type=Path, help="write a stamp after a successful check")
    args = parser.parse_args()
    root = Path(__file__).resolve().parent
    catalog = json.loads((root / "sdk.json").read_text(encoding="utf-8"))
    title = f"crOffice JavaScript SDK {catalog['version']}"
    types = [f"// {title}. Generated from sdk.json.", ""]
    reference = [f"# {title}", ""]
    for name, group in catalog["groups"].items():
        lines = group["declarations"]
        types.extend([f"/** {group['notes']} */", *lines, ""])
        reference.extend([f"## {name} ({group['format']})", "", group["notes"], "",
                          "```typescript", *lines, "```", "", "```js", group["example"], "```", ""])
    for filename, lines in [("office.d.ts", types), ("API.md", reference)]:
        path = root / filename
        content = "\n".join(lines)
        if args.check:
            if not path.exists() or path.read_text(encoding="utf-8") != content:
                parser.exit(1, f"Regenerate {filename} with generate_sdk.py\n")
        else:
            path.write_text(content, encoding="utf-8")
    if args.check:
        node = root.parents[1] / "third_party/node"
        subprocess.run([sys.executable, str(node / "node.py"), str(node / "node_modules/typescript/bin/tsc"),
                        "--noEmit", "--strict", "--noImplicitAny", "false", "--useUnknownInCatchVariables", "false",
                        "--allowJs", "--checkJs", "--lib", "es2022",
                        str(root / "office.d.ts"), str(root / "word_api.js")], check=True)
    if args.stamp:
        args.stamp.parent.mkdir(parents=True, exist_ok=True)
        args.stamp.write_text(catalog["version"] + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
