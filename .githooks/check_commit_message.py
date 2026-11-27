"""Check locally authored Git messages, preserving Git-generated operation messages."""

import os
from pathlib import Path
import re
import subprocess
import sys


SUBJECT = re.compile(r"([a-z][a-z0-9-]*)\(([^()\s]+)\): (.+)")


def git(*args):
    return subprocess.check_output(["git", *args]).decode("utf-8").rstrip("\n")


def message_lines(message):
    # Git marks no-editor commits with GIT_EDITOR=:, including literal -m/-F input.
    settings = subprocess.run(
        ["git", "config", "--get-regexp", r"^(core\.comment(char|string)|commit\.cleanup)$"],
        stdout=subprocess.PIPE, check=False,
    )
    if settings.returncode not in (0, 1):  # 1 means no matching settings.
        raise ValueError("cannot read Git message cleanup settings")
    config = dict(line.split(" ", 1) for line in settings.stdout.decode("utf-8").splitlines())
    comment = config.get("core.commentstring", config.get("core.commentchar", "#"))
    editing = os.environ.get("GIT_EDITOR") != ":"
    if comment == "auto":
        # Git names the chosen marker in its editor hint. Without a hint, keep literal lines.
        markers = re.findall(r"""^([#;@!$%^&|:]) [^\n]*'\1'[^\n]*$""", message, re.MULTILINE)
        comment = markers[-1] if editing and markers else None
    cleanup = config.get("commit.cleanup", "default")
    strip = cleanup == "strip" or (cleanup == "default" and editing)
    for line in message.split("\n"):
        if comment and editing and line == comment + " ------------------------ >8 ------------------------":
            break
        if not (strip and comment and line.startswith(comment)):
            yield line


def check(message):
    subject = next((line for line in message_lines(message) if line.strip()), "")
    if subject.startswith("Merge ") and Path(git("rev-parse", "--git-path", "MERGE_HEAD")).is_file():
        return
    if subject.startswith('Revert "') and Path(git("rev-parse", "--git-path", "REVERT_HEAD")).is_file():
        return
    wrapped = re.fullmatch(r"(fixup|squash|amend)! (.+)", subject)
    if wrapped:
        target = wrapped.group(2)
        titles = git("log", "-z", "--all", "HEAD", "--fixed-strings", "--grep=" + target, "--format=%s", "--")
        if target not in titles.split("\0"):
            raise ValueError("autosquash target must match an existing commit subject")
        return

    match = SUBJECT.fullmatch(subject)
    if not match:
        raise ValueError("use type(scope): imperative summary")
    prose = re.sub(r"`[^`]+`", "", match.group(3))
    if not any(c.isalpha() for c in prose):
        raise ValueError("describe the change in the summary")


if __name__ == "__main__":
    try:
        check(Path(sys.argv[1]).read_text(encoding="utf-8"))
    except (ValueError, OSError, subprocess.CalledProcessError) as exc:
        sys.exit(f"Invalid commit message: {exc}")
