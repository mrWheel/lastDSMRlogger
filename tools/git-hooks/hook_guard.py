#!/usr/bin/env python3
"""Refuse unsafe partial staging before repository hooks modify files."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

from bumpProgVersion import find_version_file, load_json, resolve_version_file


SOURCE_SUFFIXES = {".c", ".cpp", ".h"}


def repo_root() -> Path:
  proc = subprocess.run(
    ["git", "rev-parse", "--show-toplevel"],
    text=True,
    capture_output=True,
    check=False,
  )
  if proc.returncode != 0 or not proc.stdout.strip():
    raise RuntimeError(proc.stderr.strip() or "Not a git repository.")
  return Path(proc.stdout.strip()).resolve()


def git_text(repo: Path, args: list[str]) -> str:
  proc = subprocess.run(
    ["git", *args],
    cwd=repo,
    text=True,
    capture_output=True,
    check=False,
  )
  if proc.returncode != 0:
    raise RuntimeError(proc.stderr.strip() or f"git {' '.join(args)} failed")
  return proc.stdout


def split_null_paths(output: str) -> list[str]:
  return [path for path in output.split("\0") if path]


def staged_files(repo: Path) -> list[str]:
  output = git_text(
    repo,
    ["diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z"],
  )
  return split_null_paths(output)


def unstaged_files(repo: Path) -> set[str]:
  tracked_output = git_text(repo, ["diff", "--name-only", "-z"])
  untracked_output = git_text(
    repo,
    ["ls-files", "--others", "--exclude-standard", "-z"],
  )
  return set(split_null_paths(tracked_output + untracked_output))


def deleted_files(repo: Path) -> set[str]:
  output = git_text(
    repo,
    ["diff", "--cached", "--name-only", "--diff-filter=D", "-z"],
  )
  return set(split_null_paths(output))


def main() -> int:
  try:
    repo = repo_root()
    staged = staged_files(repo)
    unstaged = unstaged_files(repo)
    deleted = deleted_files(repo)
  except RuntimeError as error:
    print(f"error: {error}", file=sys.stderr)
    return 1

  partial = [path for path in staged if path in unstaged]
  if partial:
    for path in partial:
      print(f"error: partially staged file: {path}", file=sys.stderr)
    print(
      "error: commit refused; stage or unstage the remaining changes first.",
      file=sys.stderr,
    )
    return 1

  source_staged = [
    path for path in staged if Path(path).suffix.lower() in SOURCE_SUFFIXES
  ]
  if not source_staged:
    return 0

  json_relative = "tools/PROG_VERSION.json"
  json_path = repo / json_relative
  if json_relative in unstaged or json_relative in deleted:
    print(
      f"error: changes in {json_relative}; "
      "refusing to let hooks stage or overwrite them.",
      file=sys.stderr,
    )
    return 1

  try:
    pinned_version_file = None
    if json_path.exists():
      _, pinned_version_file = load_json(json_path)
    if pinned_version_file:
      version_file = resolve_version_file(repo, pinned_version_file)
    else:
      version_file, _ = find_version_file(repo)
    version_relative = str(version_file.relative_to(repo))
  except (OSError, RuntimeError, ValueError) as error:
    print(f"error: could not determine the version file: {error}", file=sys.stderr)
    return 1

  protected = [version_relative, json_relative]
  dirty = [
    path for path in protected if path in unstaged or path in deleted
  ]
  if dirty:
    for path in dirty:
      print(
        f"error: unstaged changes in {path}; "
        "refusing to let hooks stage or overwrite them.",
        file=sys.stderr,
      )
    return 1

  return 0


if __name__ == "__main__":
  raise SystemExit(main())
