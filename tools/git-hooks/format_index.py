#!/usr/bin/env python3
"""Format staged C/C++ blobs without staging unstaged working-tree changes."""

from __future__ import annotations

import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

from file_transaction import atomic_write
from hook_guard import SOURCE_SUFFIXES, repo_root, staged_files, unstaged_files


@dataclass
class FormatUpdate:
  relativePath: str
  indexData: bytes
  formattedData: bytes
  mode: str
  blob: str
  originalBlob: str
  fileMode: int


def run_bytes(
  args: list[str],
  repo: Path,
  input_data: bytes | None = None,
) -> subprocess.CompletedProcess:
  return subprocess.run(
    args,
    cwd=repo,
    input=input_data,
    capture_output=True,
    check=False,
  )


def read_index_entry(repo: Path, relative_path: str) -> tuple[str, str] | None:
  result = run_bytes(["git", "ls-files", "--stage", "--", relative_path], repo)
  lines = result.stdout.splitlines()
  if result.returncode != 0 or len(lines) != 1:
    return None
  fields = lines[0].split(None, 3)
  if len(fields) < 3:
    return None
  return fields[0].decode(), fields[1].decode()


def index_matches(repo: Path, update: FormatUpdate, formatted: bool) -> bool:
  expected_entry = (update.mode, update.blob if formatted else update.originalBlob)
  if read_index_entry(repo, update.relativePath) != expected_entry:
    return False
  result = run_bytes(["git", "show", f":{update.relativePath}"], repo)
  expected_data = update.formattedData if formatted else update.indexData
  return result.returncode == 0 and result.stdout == expected_data


def index_info(updates: list[FormatUpdate], formatted: bool) -> bytes:
  entries = []
  for update in updates:
    blob = update.blob if formatted else update.originalBlob
    entry = f"{update.mode} {blob}\t{update.relativePath}".encode()
    entries.append(entry + b"\0")
  return b"".join(entries)


def update_index(repo: Path, updates: list[FormatUpdate], formatted: bool) -> bool:
  result = run_bytes(
    ["git", "update-index", "-z", "--index-info"],
    repo,
    index_info(updates, formatted),
  )
  if result.returncode != 0:
    print(
      "error: could not update formatted index entries: "
      f"{result.stderr.decode(errors='replace').strip()}",
      file=sys.stderr,
    )
    return False
  return True


def rollback_worktree(
  repo: Path,
  updates: list[FormatUpdate],
  written: set[str],
) -> bool:
  succeeded = True
  for update in updates:
    if update.relativePath not in written:
      continue
    path = repo / update.relativePath
    try:
      current = path.read_bytes()
    except OSError as error:
      print(f"error: could not rollback {update.relativePath}: {error}", file=sys.stderr)
      succeeded = False
      continue
    if current == update.indexData:
      continue
    if current != update.formattedData:
      print(
        f"error: concurrent change in {update.relativePath} was preserved",
        file=sys.stderr,
      )
      succeeded = False
      continue
    try:
      atomic_write(path, update.indexData, update.fileMode)
    except OSError as error:
      print(f"error: could not rollback {update.relativePath}: {error}", file=sys.stderr)
      succeeded = False
  return succeeded


def rollback_index(repo: Path, updates: list[FormatUpdate]) -> bool:
  to_restore = [
    update
    for update in updates
    if read_index_entry(repo, update.relativePath) == (update.mode, update.blob)
  ]
  if not to_restore:
    return True
  return update_index(repo, to_restore, formatted=False)


def main() -> int:
  try:
    repo = repo_root()
    staged = [
      path
      for path in staged_files(repo)
      if Path(path).suffix.lower() in SOURCE_SUFFIXES
    ]
    unstaged = unstaged_files(repo)
  except RuntimeError as error:
    print(f"error: {error}", file=sys.stderr)
    return 1

  partial = [path for path in staged if path in unstaged]
  if partial:
    for path in partial:
      print(f"error: partially staged file: {path}", file=sys.stderr)
    return 1

  # Prepare every result before changing the index or working tree.
  updates: list[FormatUpdate] = []
  for relative_path in staged:
    index_result = run_bytes(["git", "show", f":{relative_path}"], repo)
    if index_result.returncode != 0:
      print(
        f"error: could not read index blob for {relative_path}: "
        f"{index_result.stderr.decode(errors='replace').strip()}",
        file=sys.stderr,
      )
      return 1

    path = repo / relative_path
    try:
      worktree_data = path.read_bytes()
      file_mode = path.stat().st_mode & 0o777
    except OSError as error:
      print(f"error: could not read worktree file {relative_path}: {error}", file=sys.stderr)
      return 1
    if worktree_data != index_result.stdout:
      print(
        f"error: {relative_path} changed while formatting was being prepared",
        file=sys.stderr,
      )
      return 1

    formatted = run_bytes(
      [
        "clang-format",
        "--style=file",
        f"--assume-filename={relative_path}",
      ],
      repo,
      index_result.stdout,
    )
    if formatted.returncode != 0:
      print(
        f"error: clang-format failed for {relative_path}: "
        f"{formatted.stderr.decode(errors='replace').strip()}",
        file=sys.stderr,
      )
      return 1

    if formatted.stdout == index_result.stdout:
      continue

    blob_result = run_bytes(
      ["git", "hash-object", "-w", "--stdin"],
      repo,
      formatted.stdout,
    )
    if blob_result.returncode != 0:
      print(
        f"error: could not write formatted blob for {relative_path}: "
        f"{blob_result.stderr.decode(errors='replace').strip()}",
        file=sys.stderr,
      )
      return 1
    blob = blob_result.stdout.decode().strip()

    entry = read_index_entry(repo, relative_path)
    if entry is None:
      print(f"error: could not determine index mode for {relative_path}", file=sys.stderr)
      return 1
    mode, original_blob = entry
    updates.append(
      FormatUpdate(
        relativePath=relative_path,
        indexData=index_result.stdout,
        formattedData=formatted.stdout,
        mode=mode,
        blob=blob,
        originalBlob=original_blob,
        fileMode=file_mode,
      )
    )

  # Revalidate both sides immediately before applying any prepared update.
  for update in updates:
    try:
      current_worktree = (repo / update.relativePath).read_bytes()
    except OSError as error:
      print(f"error: could not revalidate {update.relativePath}: {error}", file=sys.stderr)
      return 1
    if current_worktree != update.indexData or not index_matches(repo, update, False):
      print(
        f"error: {update.relativePath} changed concurrently; refusing to overwrite it",
        file=sys.stderr,
      )
      return 1

  written: set[str] = set()
  try:
    for update in updates:
      if not index_matches(repo, update, False):
        raise RuntimeError(f"{update.relativePath} changed in the index")
      if (repo / update.relativePath).read_bytes() != update.indexData:
        raise RuntimeError(f"{update.relativePath} changed in the worktree")
      written.add(update.relativePath)
      atomic_write(repo / update.relativePath, update.formattedData, update.fileMode)
  except (OSError, RuntimeError) as error:
    print(f"error: could not write formatted files: {error}", file=sys.stderr)
    rollback_worktree(repo, updates, written)
    return 1

  for update in updates:
    try:
      current_worktree = (repo / update.relativePath).read_bytes()
    except OSError as error:
      print(f"error: could not revalidate {update.relativePath}: {error}", file=sys.stderr)
      rollback_worktree(repo, updates, written)
      return 1
    if current_worktree != update.formattedData or not index_matches(repo, update, False):
      print(f"error: {update.relativePath} changed concurrently", file=sys.stderr)
      rollback_worktree(repo, updates, written)
      return 1

  if updates and not update_index(repo, updates, formatted=True):
    rollback_index(repo, updates)
    rollback_worktree(repo, updates, written)
    return 1

  for update in updates:
    try:
      current_worktree = (repo / update.relativePath).read_bytes()
    except OSError:
      current_worktree = None
    if not index_matches(repo, update, True) or current_worktree != update.formattedData:
      print(f"error: concurrent change detected in {update.relativePath}", file=sys.stderr)
      rollback_index(repo, updates)
      rollback_worktree(repo, updates, written)
      return 1

  return 0


if __name__ == "__main__":
  raise SystemExit(main())
