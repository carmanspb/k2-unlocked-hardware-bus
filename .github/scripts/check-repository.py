"""Check repository documentation, rulesets and native source entry points."""
from pathlib import Path
import json
import re

root = Path(__file__).resolve().parents[2]
assert (root / "src/main.c").is_file() and (root / "Makefile").is_file()
for source in root.rglob("*.md"):
    text = source.read_text()
    for target in re.findall(r"\]\(([^)]+)\)", text):
        if target.startswith(("https://", "http://", "#")):
            continue
        destination = source.parent / target.split("#", 1)[0]
        assert destination.exists(), f"{source.relative_to(root)}: missing {target}"

for path in (root / ".github/rulesets").glob("*.json"):
    rules = json.loads(path.read_text())
    assert rules["target"] == "branch" and rules["enforcement"] == "active"
    assert rules["conditions"]["ref_name"]["include"]

print("Repository documentation and ruleset checks passed.")
