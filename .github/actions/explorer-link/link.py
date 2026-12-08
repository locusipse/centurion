"""Emit a token-free evidence link for the GitHub Actions job and PR integration."""
import os
from pathlib import Path
import re
from urllib.parse import urlsplit
from uuid import UUID


def destination(origin, run_id, sequence):
    if not re.fullmatch(r"https://[A-Za-z0-9.-]+(?::[0-9]{1,5})?/?", origin):
        raise ValueError("expected a public HTTPS origin without a path or credentials")
    address = urlsplit(origin)
    if not address.hostname or address.port == 0:
        raise ValueError("invalid Explorer hostname or port")
    if str(UUID(run_id)) != run_id:
        raise ValueError("expected a canonical workflow run ID")
    url = origin.rstrip("/") + "/runs/" + run_id
    if sequence:
        if not re.fullmatch(r"[1-9][0-9]{0,15}", sequence) or int(sequence) > 2**53-1:
            raise ValueError("expected a positive event sequence")
        url += "#event-" + sequence
    return url


def main():
    sequence = os.environ.get("CENTURION_EVENT_SEQUENCE", "")
    url = destination(os.environ["EXPLORER_ORIGIN"], os.environ["CENTURION_RUN_ID"], sequence)
    label = "Open event " + sequence + " in Centurion Explorer" if sequence else "Open run in Centurion Explorer"
    markdown = f"[{label}]({url})"
    with Path(os.environ["GITHUB_OUTPUT"]).open("a") as output:
        output.write(f"url={url}\nmarkdown={markdown}\n")
    with Path(os.environ["GITHUB_STEP_SUMMARY"]).open("a") as summary:
        summary.write(f"\n{markdown}\n")


if __name__ == "__main__":
    main()
