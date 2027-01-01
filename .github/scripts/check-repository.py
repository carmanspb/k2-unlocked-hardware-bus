"""Check the documentation-only repository bootstrap without claiming native CI."""
from pathlib import Path
import json
import re

root = Path(__file__).resolve().parents[2]
assert not (root / "src").exists(), "Activate native CI with the reviewed implementation"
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

print("Repository documentation and ruleset checks passed; native source not present.")
