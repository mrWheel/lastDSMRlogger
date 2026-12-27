#!/usr/bin/env python3
#
#-- Version Date: 03-09-2026 -- (dd-mm-eeyy)
#
#— Keep PROG_VERSION ("vX.Y.Z") and tools/PROG_VERSION.json in sync.

from __future__ import annotations

import json
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

from file_transaction import atomic_write, restore_file, snapshot_file


#— Matches e.g.:
#—   const char* PROG_VERSION = "v1.2.3";
#—   const char* PROG_VERSION = "v1.2.3 <extra text>";
#— We only extract/replace the first semantic version token vX.Y.Z.
PROG_VERSION_LINE_REGEX = re.compile(
  r"""
  ^(?![^;\n]*\bextern\b[^;\n]*\bPROG_VERSION\b)
  (?P<prefix>.*?\bPROG_VERSION\b.*?=\s*"?[^;\n]*?)
  v(?P<major>\d+)\.(?P<minor>\d+)\.(?P<patch>\d+)
  (?P<suffix>[^;\n]*"?\s*;.*)
  """,
  re.MULTILINE | re.VERBOSE,
)

#— Fallback: allow formats where '=' and quotes differ, but still contain "vX.Y.Z"
PROG_VERSION_ANYWHERE_REGEX = re.compile(
  r'^(?![^;\n]*\bextern\b[^;\n]*\bPROG_VERSION\b)[^\n;]*?\bPROG_VERSION\b[^\n;]*?v(\d+)\.(\d+)\.(\d+)',
  re.MULTILINE,
)

#— Fallback replacement: replace the first semantic version token after PROG_VERSION.
PROG_VERSION_ANYWHERE_REPLACE_REGEX = re.compile(
  r'^(?![^;\n]*\bextern\b[^;\n]*\bPROG_VERSION\b)(?P<prefix>[^\n;]*?\bPROG_VERSION\b[^\n;]*?)v(?P<major>\d+)\.(?P<minor>\d+)\.(?P<patch>\d+)',
  re.MULTILINE,
)


@dataclass
class SemVer:
  major: int
  minor: int
  patch: int

  def __str__(self) -> str:
    return f"v{self.major}.{self.minor}.{self.patch}"


def run_raw(cmd: list[str], cwd: Path | None = None) -> tuple[int, str, str]:
  proc = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
  return proc.returncode, proc.stdout or "", proc.stderr or ""


def run(cmd: list[str], cwd: Path | None = None) -> tuple[int, str]:
  rc, out, err = run_raw(cmd, cwd)
  return rc, (out + err).strip()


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


def staged_source_files(repo: Path) -> list[Path]:
  #— Only staged (added/copied/modified) C/C++ header/source files.
  rc, out, err = run_raw(
    ["git", "diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z"],
    cwd=repo,
  )
  if rc != 0:
    raise RuntimeError(f"Could not inspect staged files: {(out + err).strip()}")

  paths: list[Path] = []
  for rel in out.split("\0"):
    if not rel:
      continue
    p = repo / rel
    if p.suffix.lower() in [".c", ".cpp", ".h"] and p.exists():
      paths.append(p)
  return paths


def tracked_source_files(repo: Path) -> list[Path]:
  #— Tracked C/C++ header/source files (repo-wide), not just staged.
  rc, out, err = run_raw(["git", "ls-files", "-z"], cwd=repo)
  if rc != 0:
    raise RuntimeError(f"Could not inspect tracked files: {(out + err).strip()}")

  paths: list[Path] = []
  for rel in out.split("\0"):
    if not rel:
      continue
    p = repo / rel
    if p.suffix.lower() in [".c", ".cpp", ".h"] and p.exists():
      paths.append(p)
  return paths


def working_tree_source_files(repo: Path) -> list[Path]:
  #— Fallback scan for source files in working tree (also finds untracked files).
  paths: list[Path] = []
  for p in repo.rglob("*"):
    if not p.is_file():
      continue
    if ".git" in p.parts:
      continue
    if p.suffix.lower() in [".c", ".cpp", ".h"]:
      paths.append(p)
  return paths


def is_match_in_comment(text: str, match_start: int) -> bool:
  #— Ignore matches that appear inside C/C++ comments.
  before = text[:match_start]
  if before.rfind("/*") > before.rfind("*/"):
    return True

  line_start = text.rfind("\n", 0, match_start) + 1
  line_prefix = text[line_start:match_start]
  if line_prefix.lstrip().startswith("//"):
    return True

  return False


def find_first_uncommented_match(pattern: re.Pattern, text: str) -> Optional[re.Match]:
  pos = 0
  while True:
    m = pattern.search(text, pos)
    if not m:
      return None
    if not is_match_in_comment(text, m.start()):
      return m
    pos = m.end()


def read_prog_version(path: Path) -> Optional[SemVer]:
  text = path.read_text(encoding="utf-8", errors="replace")

  #— Fast fail if token not present.
  if "PROG_VERSION" not in text:
    return None

  m = find_first_uncommented_match(PROG_VERSION_LINE_REGEX, text)
  if m:
    return SemVer(int(m.group("major")), int(m.group("minor")), int(m.group("patch")))

  m2 = find_first_uncommented_match(PROG_VERSION_ANYWHERE_REGEX, text)
  if m2:
    return SemVer(int(m2.group(1)), int(m2.group(2)), int(m2.group(3)))

  return None


def updated_prog_version_text(path: Path, new_ver: SemVer) -> Optional[str]:
  text = path.read_text(encoding="utf-8", errors="replace")

  def repl(match: re.Match) -> str:
    return f'{match.group("prefix")}{new_ver}{match.group("suffix")}'

  m = find_first_uncommented_match(PROG_VERSION_LINE_REGEX, text)
  if m:
    return text[:m.start()] + repl(m) + text[m.end():]

  #— Try weaker replacement (first "vX.Y.Z" near PROG_VERSION).
  def repl_anywhere(match: re.Match) -> str:
    return f'{match.group("prefix")}{new_ver}'

  m2 = find_first_uncommented_match(PROG_VERSION_ANYWHERE_REPLACE_REGEX, text)
  if not m2:
    return None
  return text[:m2.start()] + repl_anywhere(m2) + text[m2.end():]


def write_prog_version(path: Path, new_ver: SemVer) -> bool:
  new_text = updated_prog_version_text(path, new_ver)
  if new_text is None:
    return False
  original = path.read_text(encoding="utf-8", errors="replace")
  if new_text != original:
    snapshot = snapshot_file(path)
    atomic_write(path, new_text.encode("utf-8"), snapshot.mode)
  return True


def load_json(path: Path) -> tuple[SemVer, Optional[str]]:
  data = json.loads(path.read_text(encoding="utf-8"))
  ver = SemVer(int(data["major"]), int(data["minor"]), int(data["patch"]))
  version_file = data.get("versionFile")
  if version_file is not None:
    version_file = str(version_file)
  return ver, version_file


def resolve_version_file(repo: Path, version_file: str) -> Path:
  relative_path = Path(version_file)
  if relative_path.is_absolute():
    raise ValueError("versionFile must be a repository-relative path")

  candidate = repo / relative_path
  try:
    candidate.resolve().relative_to(repo.resolve())
  except ValueError as error:
    raise ValueError("versionFile must stay inside the repository") from error
  return candidate.resolve()


def json_bytes(ver: SemVer, version_file: Optional[str]) -> bytes:
  data: dict[str, object] = {
    "major": ver.major,
    "minor": ver.minor,
    "patch": ver.patch,
  }
  if version_file:
    data["versionFile"] = version_file
  return (json.dumps(data, indent=2) + "\n").encode("utf-8")


def save_json(path: Path, ver: SemVer, version_file: Optional[str]) -> None:
  path.parent.mkdir(parents=True, exist_ok=True)
  snapshot = snapshot_file(path)
  atomic_write(path, json_bytes(ver, version_file), snapshot.mode)


def compute_updated(new_in_code: SemVer, old_in_json: SemVer) -> SemVer:
  if new_in_code.major > old_in_json.major:
    return SemVer(new_in_code.major, 0, 0)

  if new_in_code.minor > old_in_json.minor:
    return SemVer(new_in_code.major, new_in_code.minor, 0)

  return SemVer(new_in_code.major, new_in_code.minor, old_in_json.patch + 1)


def git_add(repo: Path, paths: list[Path]) -> bool:
  rels = [str(p.relative_to(repo)) for p in paths]
  rc, out = run(["git", "add", "--"] + rels, cwd=repo)
  if rc != 0:
    print(f"[bumpProgVersion] ERROR: git add failed: {out}", file=sys.stderr)
    return False
  return True


def read_index_entry(repo: Path, relative_path: str) -> tuple[str, str] | None:
  proc = subprocess.run(
    ["git", "ls-files", "--stage", "--", relative_path],
    cwd=repo,
    capture_output=True,
    check=False,
  )
  lines = proc.stdout.splitlines()
  if proc.returncode != 0 or len(lines) != 1:
    return None
  fields = lines[0].split(None, 3)
  if len(fields) < 3:
    return None
  return fields[0].decode(), fields[1].decode()


def index_data(repo: Path, relative_path: str) -> bytes | None:
  proc = subprocess.run(
    ["git", "show", f":{relative_path}"],
    cwd=repo,
    capture_output=True,
    check=False,
  )
  return proc.stdout if proc.returncode == 0 else None


def hash_object(repo: Path, data: bytes) -> str | None:
  proc = subprocess.run(
    ["git", "hash-object", "--stdin"],
    cwd=repo,
    input=data,
    capture_output=True,
    check=False,
  )
  return proc.stdout.decode().strip() if proc.returncode == 0 else None


def restore_index(
  repo: Path,
  original_entries: dict[str, tuple[str, str] | None],
  expected_blobs: dict[str, str],
) -> bool:
  succeeded = True
  for relative_path, original in original_entries.items():
    current = read_index_entry(repo, relative_path)
    if current == original:
      continue
    if current is None or current[1] != expected_blobs.get(relative_path):
      print(
        f"[bumpProgVersion] ERROR: concurrent index change in {relative_path} was preserved",
        file=sys.stderr,
      )
      succeeded = False
      continue
    if original is None:
      rc, out = run(["git", "rm", "--cached", "--", relative_path], cwd=repo)
    else:
      rc, out = run(
        ["git", "update-index", "--cacheinfo", original[0], original[1], relative_path],
        cwd=repo,
      )
    if rc != 0:
      print(f"[bumpProgVersion] ERROR: could not restore index: {out}", file=sys.stderr)
      succeeded = False
  return succeeded


def refuse_unstaged_changes(repo: Path, paths: list[Path]) -> bool:
  rels = [str(p.relative_to(repo)) for p in paths]
  if not rels:
    return True
  rc, out, err = run_raw(["git", "diff", "--name-only", "-z", "--"] + rels, cwd=repo)
  if rc != 0:
    print(f"[bumpProgVersion] ERROR: Could not inspect working tree: {(out + err).strip()}", file=sys.stderr)
    return False
  untracked_rc, untracked_out, untracked_err = run_raw(
    ["git", "ls-files", "--others", "--exclude-standard", "-z", "--"] + rels,
    cwd=repo,
  )
  if untracked_rc != 0:
    print(f"[bumpProgVersion] ERROR: Could not inspect untracked files: {(untracked_out + untracked_err).strip()}", file=sys.stderr)
    return False
  deleted_rc, deleted_out, deleted_err = run_raw(
    [
      "git",
      "diff",
      "--cached",
      "--name-only",
      "--diff-filter=D",
      "-z",
      "--",
    ]
    + rels,
    cwd=repo,
  )
  if deleted_rc != 0:
    print(f"[bumpProgVersion] ERROR: Could not inspect deleted files: {(deleted_out + deleted_err).strip()}", file=sys.stderr)
    return False
  dirty = [
    path for path in (out + untracked_out + deleted_out).split("\0") if path
  ]
  if dirty:
    for rel in dirty:
      print(
        f"[bumpProgVersion] ERROR: Unstaged changes in {rel}; "
        "refusing to stage or overwrite them.",
        file=sys.stderr,
      )
    return False
  return True


def find_version_file(repo: Path) -> tuple[Path, SemVer]:
  #— Scan the repo for the file containing PROG_VERSION.
  candidates: list[tuple[Path, SemVer]] = []

  files_to_scan: list[Path] = []
  seen: set[Path] = set()

  for f in tracked_source_files(repo):
    if f not in seen:
      files_to_scan.append(f)
      seen.add(f)

  for f in working_tree_source_files(repo):
    if f not in seen:
      files_to_scan.append(f)
      seen.add(f)

  for f in sorted(files_to_scan):
    ver = read_prog_version(f)
    if ver is not None:
      candidates.append((f, ver))

  if not candidates:
    raise RuntimeError("Could not find PROG_VERSION in any tracked .c/.cpp/.h file.")

  if len(candidates) > 1:
    files = "\n".join([str(p.relative_to(repo)) for (p, _) in candidates])
    raise RuntimeError(
      "Found PROG_VERSION in multiple files. Make it unique or pin it via tools/PROG_VERSION.json versionFile.\n"
      + files
    )

  return candidates[0]


def main() -> int:
  try:
    repo = repo_root()
  except RuntimeError as error:
    print(f"[bumpProgVersion] ERROR: {error}", file=sys.stderr)
    return 1
  json_path = repo / "tools" / "PROG_VERSION.json"
  #— Only bump when a relevant C/C++ file is staged.
  try:
    staged = staged_source_files(repo)
  except RuntimeError as error:
    print(f"[bumpProgVersion] ERROR: {error}", file=sys.stderr)
    return 1
  if not staged:
    return 0

  #— Guard the JSON only when a version update would actually occur.
  if not refuse_unstaged_changes(repo, [json_path]):
    return 1

  version_file: Optional[Path] = None
  new_in_code: Optional[SemVer] = None
  pinned_version_file: Optional[str] = None

  if json_path.exists():
    old_json, pinned_version_file = load_json(json_path)
    if pinned_version_file:
      try:
        pinned_path = resolve_version_file(repo, pinned_version_file)
      except ValueError as error:
        print(f"[bumpProgVersion] ERROR: {error}: {pinned_version_file}", file=sys.stderr)
        return 1
      if not pinned_path.exists():
        print(
          f"[bumpProgVersion] ERROR: versionFile in tools/PROG_VERSION.json does not exist: {pinned_version_file}",
          file=sys.stderr,
        )
        return 1

      ver = read_prog_version(pinned_path)
      if ver is None:
        print(
          f"[bumpProgVersion] ERROR: versionFile does not contain a readable PROG_VERSION: {pinned_version_file}",
          file=sys.stderr,
        )
        return 1

      version_file = pinned_path
      new_in_code = ver

  if version_file is None or new_in_code is None:
    try:
      version_file, new_in_code = find_version_file(repo)
      pinned_version_file = str(version_file.relative_to(repo))
    except Exception as e:
      print(f"[bumpProgVersion] ERROR: {e}", file=sys.stderr)
      return 1

  if not refuse_unstaged_changes(repo, [version_file]):
    return 1

  created_json = not json_path.exists()
  changed_data: dict[Path, bytes] = {}
  if created_json:
    changed_data[json_path] = json_bytes(new_in_code, pinned_version_file)
  else:
    old_json, _ = load_json(json_path)
    updated = compute_updated(new_in_code, old_json)
    changed_data[json_path] = json_bytes(updated, pinned_version_file)

    #— Update code if needed, but prepare the bytes before writing anything.
    if str(updated) != str(new_in_code):
      new_version_text = updated_prog_version_text(version_file, updated)
      if new_version_text is None:
        print(
          f"[bumpProgVersion] ERROR: Could not update PROG_VERSION in {version_file.relative_to(repo)}",
          file=sys.stderr,
        )
        return 1
      changed_data[version_file] = new_version_text.encode("utf-8")

  snapshots = {}
  original_entries: dict[str, tuple[str, str] | None] = {}
  expected_blobs: dict[str, str] = {}
  try:
    #— Revalidate immediately before the transaction starts.
    if not refuse_unstaged_changes(repo, list(changed_data)):
      return 1
    for path in changed_data:
      snapshots[path] = snapshot_file(path)
      relative_path = str(path.relative_to(repo))
      original_entries[relative_path] = read_index_entry(repo, relative_path)

    for path in changed_data:
      relative_path = str(path.relative_to(repo))
      expected_blob = hash_object(repo, changed_data[path])
      if expected_blob is None:
        raise RuntimeError(f"could not hash updated content for {relative_path}")
      expected_blobs[relative_path] = expected_blob

    #— Git inspection can take time; revalidate before the first write.
    if not refuse_unstaged_changes(repo, list(changed_data)):
      return 1

    for path, data in changed_data.items():
      snapshot = snapshots[path]
      try:
        current = path.read_bytes()
      except FileNotFoundError:
        current = None
      if current != snapshot.data:
        raise RuntimeError(f"{path.relative_to(repo)} changed concurrently")
      atomic_write(path, data, snapshot.mode)

    for path, data in changed_data.items():
      relative_path = str(path.relative_to(repo))
      if path.read_bytes() != data:
        raise RuntimeError(f"{relative_path} changed concurrently")
      if read_index_entry(repo, relative_path) != original_entries[relative_path]:
        raise RuntimeError(f"{relative_path} changed in the index concurrently")

    if not git_add(repo, list(changed_data)):
      raise RuntimeError("git add failed")

    for path, data in changed_data.items():
      relative_path = str(path.relative_to(repo))
      if index_data(repo, relative_path) != data or path.read_bytes() != data:
        raise RuntimeError(f"could not verify staged update for {relative_path}")
  except (OSError, RuntimeError, ValueError) as error:
    print(f"[bumpProgVersion] ERROR: {error}", file=sys.stderr)
    restore_index(repo, original_entries, expected_blobs)
    for path, snapshot in snapshots.items():
      if not restore_file(snapshot, changed_data.get(path)):
        print(
          f"[bumpProgVersion] ERROR: concurrent change in {path.relative_to(repo)} was preserved",
          file=sys.stderr,
        )
    return 1

  if created_json:
    print(
      f"[bumpProgVersion] Created tools/PROG_VERSION.json from PROG_VERSION={new_in_code} "
      f"(versionFile={pinned_version_file})."
    )
  else:
    print(
      f"[bumpProgVersion] PROG_VERSION -> {updated} "
      f"(file={version_file.relative_to(repo)}, synced with tools/PROG_VERSION.json)."
    )

  return 0


if __name__ == "__main__":
  raise SystemExit(main())
