"""Small file-transaction helpers shared by repository hooks."""

from __future__ import annotations

import os
import tempfile
from dataclasses import dataclass
from pathlib import Path


@dataclass
class FileSnapshot:
  path: Path
  data: bytes | None
  mode: int


def snapshot_file(path: Path) -> FileSnapshot:
  try:
    data = path.read_bytes()
    mode = path.stat().st_mode & 0o777
    return FileSnapshot(path=path, data=data, mode=mode)
  except FileNotFoundError:
    return FileSnapshot(path=path, data=None, mode=0o644)


def atomic_write(path: Path, data: bytes, file_mode: int) -> None:
  descriptor, temporary_name = tempfile.mkstemp(
    prefix=f".{path.name}.",
    dir=path.parent,
  )
  try:
    with os.fdopen(descriptor, "wb") as temporary_file:
      temporary_file.write(data)
      temporary_file.flush()
      os.fsync(temporary_file.fileno())
    os.chmod(temporary_name, file_mode)
    os.replace(temporary_name, path)
  except Exception:
    try:
      os.close(descriptor)
    except OSError:
      pass
    try:
      os.unlink(temporary_name)
    except OSError:
      pass
    raise


def restore_file(snapshot: FileSnapshot, expected_data: bytes | None) -> bool:
  try:
    current = snapshot.path.read_bytes()
  except FileNotFoundError:
    current = None
  except OSError:
    return False

  if current == snapshot.data:
    return True
  if expected_data is not None and current != expected_data:
    return False

  try:
    if snapshot.data is None:
      if current is not None:
        snapshot.path.unlink()
    else:
      atomic_write(snapshot.path, snapshot.data, snapshot.mode)
  except OSError:
    return False
  return True
