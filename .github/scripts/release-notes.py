"""Print the tagged changelog summary and deployment coordinates."""

import os
from pathlib import Path
import re


tag = os.environ["GITHUB_REF_NAME"]
repository = os.environ["GITHUB_REPOSITORY"]
changelog = Path("CHANGELOG.md").read_text(encoding="utf-8")
summary = re.search(
    rf"^## {re.escape(tag.removeprefix('v'))} - \d{{4}}-\d{{2}}-\d{{2}}\n"
    r"\n([^#\s].*(?:\n[^#\s].*)*)",
    changelog,
    re.MULTILINE,
)
if not summary:
    raise SystemExit(f"Add a dated {tag} section and a short summary to CHANGELOG.md.")

print(summary.group(1))
print(f"\n`ghcr.io/{repository.lower()}:{tag}`")
print(f"\n[Deployment guide]({os.environ['GITHUB_SERVER_URL']}/{repository}/blob/{tag}/docs/cloud-deployment.md)")
