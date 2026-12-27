#!/usr/bin/env python3
"""Regression tests for the repository Git hooks."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[2]
HOOKS_SOURCE = REPO_ROOT / "tools" / "git-hooks"


class GitHooksTest(unittest.TestCase):
  def setUp(self) -> None:
    if shutil.which("clang-format") is None:
      self.skipTest("clang-format is required for the hook integration tests")

    self.temp_dir = tempfile.TemporaryDirectory()
    self.repo = Path(self.temp_dir.name)
    self.run_cmd("git", "init", "-b", "main")
    self.run_cmd("git", "config", "user.name", "Hook Test")
    self.run_cmd("git", "config", "user.email", "hook-test@example.com")

    shutil.copytree(
      HOOKS_SOURCE,
      self.repo / "tools" / "git-hooks",
      ignore=shutil.ignore_patterns("__pycache__"),
    )
    shutil.copy(REPO_ROOT / ".clang-format", self.repo / ".clang-format")

    self.write(
      "main/app_main.c",
      'const char* PROG_VERSION = "v1.4.6";\n',
    )
    self.write("main/example.c", "int main() { return 0; }\n")
    self.write("other.c", "int other = 1;\n")
    self.write(
      "tools/PROG_VERSION.json",
      json.dumps(
        {
          "major": 1,
          "minor": 4,
          "patch": 6,
          "versionFile": "main/app_main.c",
        },
        indent=2,
      )
      + "\n",
    )

    self.run_cmd("git", "-c", "core.hooksPath=/dev/null", "add", ".")
    self.run_cmd(
      "git",
      "-c",
      "core.hooksPath=/dev/null",
      "commit",
      "-m",
      "initial",
    )
    real_clang_format = shutil.which("clang-format")
    bin_dir = self.repo / ".hook-test-bin"
    bin_dir.mkdir()
    wrapper = bin_dir / "clang-format"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if '-i' in sys.argv[1:]:\n"
      "  print('working-tree formatting is forbidden', file=sys.stderr)\n"
      "  raise SystemExit(97)\n"
      f"os.execv({real_clang_format!r}, [{real_clang_format!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    self.env = os.environ.copy()
    self.env["PATH"] = str(bin_dir) + os.pathsep + self.env["PATH"]

    self.run_cmd("git", "config", "core.hooksPath", "tools/git-hooks")

  def tearDown(self) -> None:
    self.temp_dir.cleanup()

  def run_cmd(
    self,
    *args: str,
    check: bool = True,
    cwd: Path | None = None,
  ) -> subprocess.CompletedProcess:
    result = subprocess.run(
      args,
      cwd=cwd or self.repo,
      env=getattr(self, "env", None),
      text=True,
      capture_output=True,
      check=False,
    )
    if check and result.returncode != 0:
      self.fail(
        f"Command failed: {' '.join(args)}\n"
        f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
      )
    return result

  def write(self, relative_path: str, content: str) -> None:
    path = self.repo / relative_path
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")

  def read(self, relative_path: str) -> str:
    return (self.repo / relative_path).read_text(encoding="utf-8")

  def commit(self) -> subprocess.CompletedProcess:
    return self.run_cmd("git", "commit", "-m", "test change", check=False)

  def cached_files(self) -> list[str]:
    result = self.run_cmd("git", "diff", "--cached", "--name-only")
    return result.stdout.splitlines()

  def unstaged_files(self) -> list[str]:
    result = self.run_cmd("git", "diff", "--name-only")
    return result.stdout.splitlines()

  def index_content(self, relative_path: str) -> str:
    return self.run_cmd("git", "show", f":{relative_path}").stdout

  def head_content(self, relative_path: str) -> str:
    return self.run_cmd("git", "show", f"HEAD:{relative_path}").stdout

  def test_partially_staged_file_is_refused_without_losing_staging(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.write("main/example.c", "int staged = 1;\nint unstaged = 2;\n")

    result = self.commit()

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("partially staged", (result.stdout + result.stderr).lower())
    self.assertIn("main/example.c", self.unstaged_files())
    self.assertNotIn("int unstaged", self.index_content("main/example.c"))
    self.assertNotIn("main/app_main.c", self.cached_files())
    self.assertNotIn("tools/PROG_VERSION.json", self.cached_files())

  def test_unstaged_version_file_is_refused_before_version_bump(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.write(
      "main/app_main.c",
      'const char* PROG_VERSION = "v1.4.6";\n// unstaged developer change\n',
    )

    result = self.commit()

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("main/app_main.c", self.unstaged_files())
    self.assertNotIn("main/app_main.c", self.cached_files())
    self.assertIn("// unstaged developer change", self.read("main/app_main.c"))

  def test_untracked_version_file_is_refused(self) -> None:
    self.write(
      "main/untracked.c",
      'const char* PROG_VERSION = "v1.4.6";\n',
    )
    version_data = json.loads(self.read("tools/PROG_VERSION.json"))
    version_data["versionFile"] = "main/untracked.c"
    self.write("tools/PROG_VERSION.json", json.dumps(version_data, indent=2) + "\n")
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "tools/PROG_VERSION.json", "main/example.c")

    result = self.commit()

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    untracked = self.run_cmd("git", "ls-files", "--others", "--exclude-standard")
    self.assertIn("main/untracked.c", untracked.stdout.splitlines())
    self.assertNotIn("main/untracked.c", self.cached_files())

  def test_bump_script_runs_git_from_repository_root(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")

    result = self.run_cmd(
      "python3",
      "../tools/git-hooks/bumpProgVersion.py",
      cwd=self.repo / "main",
      check=False,
    )

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn('"patch": 7', self.index_content("tools/PROG_VERSION.json"))
    self.assertIn('v1.4.7', self.index_content("main/app_main.c"))
    self.assertIn('v1.4.7', self.read("main/app_main.c"))

  def test_last_changed_script_runs_git_from_repository_root(self) -> None:
    self.write("src/example.cpp", "int value() { return 1; }\n")
    self.run_cmd("git", "add", "src/example.cpp")

    result = self.run_cmd(
      "python3",
      "../tools/git-hooks/lastChanged.py",
      cwd=self.repo / "src",
      check=False,
    )

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("Last Changed:", self.index_content("src/example.cpp"))
    self.assertIn("Last Changed:", self.read("src/example.cpp"))

  def test_pre_commit_runs_from_subdirectory(self) -> None:
    self.write("main/example.c", "int main(){return 0;}\n")
    self.run_cmd("git", "add", "main/example.c")

    result = self.run_cmd(
      "sh",
      "../tools/git-hooks/pre-commit",
      cwd=self.repo / "main",
      check=False,
    )

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("v1.4.7", self.index_content("main/app_main.c"))
    self.assertNotIn("main/example.c", self.unstaged_files())

  def test_last_changed_concurrent_modification_is_not_staged(self) -> None:
    self.write("src/a.cpp", "int a() { return 1; }\n")
    self.write("src/b.cpp", "int b() { return 2; }\n")
    self.run_cmd("git", "add", "src/a.cpp", "src/b.cpp")
    real_git = shutil.which("git")
    wrapper = self.repo / ".hook-test-bin" / "git"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, subprocess, sys\n"
      "if 'ls-files' in sys.argv[1:] and 'src/a.cpp' in sys.argv[1:]:\n"
      f"  open({str(self.repo / 'src' / 'b.cpp')!r}, 'w', encoding='utf-8').write('// concurrent header edit\\n')\n"
      f"  subprocess.run([{real_git!r}, 'add', '--', 'src/b.cpp'], cwd={str(self.repo)!r}, check=True)\n"
      f"os.execv({real_git!r}, [{real_git!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)

    result = self.run_cmd("python3", "tools/git-hooks/lastChanged.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("concurrent", result.stderr)
    self.assertEqual(self.read("src/b.cpp"), "// concurrent header edit\n")
    self.assertIn("concurrent header edit", self.index_content("src/b.cpp"))

  def test_last_changed_staging_failure_rolls_back_files(self) -> None:
    self.write("src/a.cpp", "int a() { return 1; }\n")
    self.write("src/b.cpp", "int b() { return 2; }\n")
    self.run_cmd("git", "add", "src/a.cpp", "src/b.cpp")
    original_a = self.read("src/a.cpp")
    original_b = self.read("src/b.cpp")
    (self.repo / ".git" / "index.lock").write_text("locked", encoding="utf-8")

    result = self.run_cmd("python3", "tools/git-hooks/lastChanged.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("src/a.cpp"), original_a)
    self.assertEqual(self.read("src/b.cpp"), original_b)
    self.assertEqual(self.index_content("src/a.cpp"), original_a)
    self.assertEqual(self.index_content("src/b.cpp"), original_b)

  def test_untracked_propagated_header_is_refused(self) -> None:
    self.write("src/example.cpp", "int value() { return 1; }\n")
    self.write("include/example.h", "int value();\n")
    self.run_cmd("git", "add", "src/example.cpp")

    result = self.run_cmd("python3", "tools/git-hooks/lastChanged.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("include/example.h"), "int value();\n")
    untracked = self.run_cmd("git", "ls-files", "--others", "--exclude-standard")
    self.assertIn("include/example.h", untracked.stdout.splitlines())

  def test_bump_ignores_warnings_from_successful_git_commands(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    real_git = shutil.which("git")
    wrapper = self.repo / ".hook-test-bin" / "git"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if len(sys.argv) > 1 and sys.argv[1] == 'diff':\n"
      "  print('harmless git warning', file=sys.stderr)\n"
      f"os.execv({real_git!r}, [{real_git!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn('"patch": 7', self.index_content("tools/PROG_VERSION.json"))

  def test_bump_git_inspection_failure_fails(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    real_git = shutil.which("git")
    wrapper = self.repo / ".hook-test-bin" / "git"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if len(sys.argv) > 1 and sys.argv[1] == 'diff' and '--cached' in sys.argv[1:]:\n"
      "  print('injected diff failure', file=sys.stderr)\n"
      "  raise SystemExit(1)\n"
      f"os.execv({real_git!r}, [{real_git!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("injected diff failure", result.stdout + result.stderr)

  def test_git_add_failure_fails_bump_script(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    original_json = self.read("tools/PROG_VERSION.json")
    original_version = self.read("main/app_main.c")
    (self.repo / ".git" / "index.lock").write_text("locked", encoding="utf-8")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("git add failed", result.stdout + result.stderr)
    self.assertEqual(self.read("tools/PROG_VERSION.json"), original_json)
    self.assertEqual(self.read("main/app_main.c"), original_version)
    self.assertEqual(self.index_content("tools/PROG_VERSION.json"), original_json)
    self.assertEqual(self.index_content("main/app_main.c"), original_version)

  def test_version_write_failure_rolls_back_json(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    target = self.repo / "main" / "app_main.c"
    original_mode = target.stat().st_mode & 0o777
    original_parent_mode = target.parent.stat().st_mode & 0o777
    original_json = self.read("tools/PROG_VERSION.json")
    original_version = self.read("main/app_main.c")
    target.chmod(0o444)
    target.parent.chmod(0o555)

    try:
      result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

      self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
      self.assertNotIn("Traceback", result.stderr)
      self.assertEqual(self.read("tools/PROG_VERSION.json"), original_json)
      self.assertEqual(self.read("main/app_main.c"), original_version)
      self.assertEqual(self.index_content("tools/PROG_VERSION.json"), original_json)
    finally:
      target.parent.chmod(original_parent_mode)
      target.chmod(original_mode)

  def test_version_file_internal_parent_path_is_normalized(self) -> None:
    version_data = json.loads(self.read("tools/PROG_VERSION.json"))
    version_data["versionFile"] = "main/../main/app_main.c"
    self.write("tools/PROG_VERSION.json", json.dumps(version_data, indent=2) + "\n")
    self.write(
      "main/app_main.c",
      'const char* PROG_VERSION = "v1.4.6";\n// unstaged developer change\n',
    )
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "tools/PROG_VERSION.json", "main/example.c")

    result = self.run_cmd("python3", "tools/git-hooks/hook_guard.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("main/app_main.c", self.unstaged_files())

  def test_version_file_parent_escape_is_rejected(self) -> None:
    outside = self.repo.parent / f"{self.repo.name}-outside.c"
    self.addCleanup(lambda: outside.unlink(missing_ok=True))
    original = 'const char* PROG_VERSION = "v1.4.6";\n'
    outside.write_text(original, encoding="utf-8")
    version_data = json.loads(self.read("tools/PROG_VERSION.json"))
    version_data["versionFile"] = f"../{outside.name}"
    self.write("tools/PROG_VERSION.json", json.dumps(version_data, indent=2) + "\n")
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "tools/PROG_VERSION.json", "main/example.c")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("versionFile", result.stderr)
    self.assertNotIn("Traceback", result.stderr)
    self.assertEqual(outside.read_text(encoding="utf-8"), original)

  def test_version_file_absolute_path_is_rejected(self) -> None:
    outside = self.repo.parent / f"{self.repo.name}-absolute.c"
    self.addCleanup(lambda: outside.unlink(missing_ok=True))
    original = 'const char* PROG_VERSION = "v1.4.6";\n'
    outside.write_text(original, encoding="utf-8")
    version_data = json.loads(self.read("tools/PROG_VERSION.json"))
    version_data["versionFile"] = str(outside)
    self.write("tools/PROG_VERSION.json", json.dumps(version_data, indent=2) + "\n")
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "tools/PROG_VERSION.json", "main/example.c")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("versionFile", result.stderr)
    self.assertNotIn("Traceback", result.stderr)
    self.assertEqual(outside.read_text(encoding="utf-8"), original)

  def test_deleted_version_json_is_not_recreated_by_bump_script(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    (self.repo / "tools" / "PROG_VERSION.json").unlink()

    result = self.run_cmd(
      "python3",
      "tools/git-hooks/bumpProgVersion.py",
      check=False,
    )

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertFalse((self.repo / "tools" / "PROG_VERSION.json").exists())
    self.assertNotIn("tools/PROG_VERSION.json", self.cached_files())

  def test_renamed_version_json_is_refused(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.run_cmd("git", "mv", "tools/PROG_VERSION.json", "tools/RENAMED_VERSION.json")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertFalse((self.repo / "tools" / "PROG_VERSION.json").exists())
    self.assertTrue((self.repo / "tools" / "RENAMED_VERSION.json").exists())

  def test_guard_rejects_staged_protected_deletion(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.run_cmd("git", "rm", "tools/PROG_VERSION.json")

    result = self.run_cmd("python3", "tools/git-hooks/hook_guard.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)

  def test_staged_version_json_deletion_is_not_recreated(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.run_cmd("git", "rm", "tools/PROG_VERSION.json")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertFalse((self.repo / "tools" / "PROG_VERSION.json").exists())
    self.assertIn("tools/PROG_VERSION.json", self.cached_files())

  def test_clean_rename_can_be_committed(self) -> None:
    self.run_cmd("git", "mv", "main/example.c", "main/renamed.c")

    result = self.commit()

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("int main()", self.head_content("main/renamed.c"))
    self.assertNotIn("main/renamed.c", self.unstaged_files())

  def test_partially_staged_rename_is_refused(self) -> None:
    self.run_cmd("git", "mv", "main/example.c", "main/renamed.c")
    self.write("main/renamed.c", "int renamed = 1;\nint unstaged = 2;\n")

    result = self.commit()

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("partially staged", (result.stdout + result.stderr).lower())
    self.assertIn("main/renamed.c", self.unstaged_files())
    self.assertNotIn("int unstaged", self.index_content("main/renamed.c"))

  def test_bump_concurrent_modification_is_not_overwritten(self) -> None:
    real_git = shutil.which("git")
    target = self.repo / "main" / "app_main.c"
    wrapper = self.repo / ".hook-test-bin" / "git"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if len(sys.argv) > 1 and sys.argv[1] == 'hash-object':\n"
      f"  open({str(target)!r}, 'w', encoding='utf-8').write('// concurrent version edit\\n')\n"
      f"os.execv({real_git!r}, [{real_git!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    original_json = self.read("tools/PROG_VERSION.json")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("main/app_main.c"), "// concurrent version edit\n")
    self.assertEqual(self.read("tools/PROG_VERSION.json"), original_json)
    self.assertEqual(self.index_content("main/app_main.c"), self.head_content("main/app_main.c"))

  def test_bump_concurrent_index_change_is_preserved(self) -> None:
    real_git = shutil.which("git")
    target = self.repo / "main" / "app_main.c"
    wrapper = self.repo / ".hook-test-bin" / "git"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, subprocess, sys\n"
      "if len(sys.argv) > 1 and sys.argv[1] == 'hash-object':\n"
      f"  open({str(target)!r}, 'w', encoding='utf-8').write('// concurrent staged edit\\n')\n"
      f"  subprocess.run([{real_git!r}, 'add', '--', 'main/app_main.c'], cwd={str(self.repo)!r}, check=True)\n"
      f"os.execv({real_git!r}, [{real_git!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    original_json = self.read("tools/PROG_VERSION.json")

    result = self.run_cmd("python3", "tools/git-hooks/bumpProgVersion.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("main/app_main.c"), "// concurrent staged edit\n")
    self.assertIn("concurrent staged edit", self.index_content("main/app_main.c"))
    self.assertEqual(self.read("tools/PROG_VERSION.json"), original_json)

  def test_formatting_no_changes_does_not_require_index_write(self) -> None:
    original = "int main() {\n  return 0;\n}\n"
    formatted = subprocess.run(
      [
        "clang-format",
        "--style=file",
        "--assume-filename=main/example.c",
      ],
      cwd=self.repo,
      env=self.env,
      input=original,
      text=True,
      capture_output=True,
      check=True,
    ).stdout
    self.write("main/example.c", formatted)
    self.run_cmd("git", "add", "main/example.c")
    (self.repo / ".git" / "index.lock").write_text("locked", encoding="utf-8")

    result = self.run_cmd("python3", "tools/git-hooks/format_index.py", check=False)

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("main/example.c"), formatted)

  def test_formatting_index_failure_rolls_back_worktree(self) -> None:
    original = "int main(){return 0;}\n"
    self.write("main/example.c", original)
    self.run_cmd("git", "add", "main/example.c")
    (self.repo / ".git" / "index.lock").write_text("locked", encoding="utf-8")

    result = self.run_cmd("python3", "tools/git-hooks/format_index.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("main/example.c"), original)
    self.assertEqual(self.index_content("main/example.c"), original)

  def test_formatting_write_failure_rolls_back_index(self) -> None:
    real_clang_format = shutil.which("clang-format")
    target = self.repo / "main" / "example.c"
    parent = target.parent
    original_dir_mode = parent.stat().st_mode & 0o777
    original_file_mode = target.stat().st_mode & 0o777 if target.exists() else 0o644
    wrapper = self.repo / ".hook-test-bin" / "clang-format"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if '--assume-filename=main/example.c' in sys.argv[1:]:\n"
      f"  os.chmod({str(target)!r}, 0o444)\n"
      f"  os.chmod({str(parent)!r}, 0o555)\n"
      f"os.execv({real_clang_format!r}, [{real_clang_format!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    original = "int main(){return 0;}\n"
    self.write("main/example.c", original)
    self.run_cmd("git", "add", "main/example.c")

    try:
      result = self.run_cmd("python3", "tools/git-hooks/format_index.py", check=False)

      self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
      self.assertEqual(self.index_content("main/example.c"), original)
      self.assertEqual(self.read("main/example.c"), original)
    finally:
      parent.chmod(original_dir_mode)
      target.chmod(original_file_mode)

  def test_concurrent_worktree_modification_is_not_overwritten(self) -> None:
    real_clang_format = shutil.which("clang-format")
    target = self.repo / "main" / "example.c"
    wrapper = self.repo / ".hook-test-bin" / "clang-format"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if '--assume-filename=main/example.c' in sys.argv[1:]:\n"
      f"  open({str(target)!r}, 'w', encoding='utf-8').write('// concurrent modification\\n')\n"
      f"os.execv({real_clang_format!r}, [{real_clang_format!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    original = "int main(){return 0;}\n"
    self.write("main/example.c", original)
    self.run_cmd("git", "add", "main/example.c")

    result = self.run_cmd("python3", "tools/git-hooks/format_index.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("main/example.c"), "// concurrent modification\n")
    self.assertEqual(self.index_content("main/example.c"), original)

  def test_formatting_failure_does_not_partially_update_files(self) -> None:
    real_clang_format = shutil.which("clang-format")
    wrapper = self.repo / ".hook-test-bin" / "clang-format"
    wrapper.write_text(
      "#!/usr/bin/env python3\n"
      "import os, sys\n"
      "if '--assume-filename=main/b.c' in sys.argv[1:]:\n"
      "  raise SystemExit(97)\n"
      f"os.execv({real_clang_format!r}, [{real_clang_format!r}, *sys.argv[1:]])\n",
      encoding="utf-8",
    )
    wrapper.chmod(0o755)
    original_a = "int a(){return 1;}\n"
    original_b = "int b(){return 2;}\n"
    self.write("main/a.c", original_a)
    self.write("main/b.c", original_b)
    self.run_cmd("git", "add", "main/a.c", "main/b.c")

    result = self.run_cmd("python3", "tools/git-hooks/format_index.py", check=False)

    self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.index_content("main/a.c"), original_a)
    self.assertEqual(self.index_content("main/b.c"), original_b)
    self.assertEqual(self.read("main/a.c"), original_a)
    self.assertEqual(self.read("main/b.c"), original_b)

  def test_formatting_uses_index_content_and_keeps_worktree_clean(self) -> None:
    original = "int main(){return 0;}\n"
    self.write("main/example.c", original)
    self.run_cmd("git", "add", "main/example.c")

    result = self.commit()

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    committed = self.head_content("main/example.c")
    self.assertNotEqual(committed, original)
    self.assertEqual(self.read("main/example.c"), committed)
    self.assertNotIn("main/example.c", self.unstaged_files())

  def test_unrelated_commit_ignores_dirty_version_json(self) -> None:
    self.write("notes.txt", "unrelated staged change\n")
    self.run_cmd("git", "add", "notes.txt")
    dirty_json = self.read("tools/PROG_VERSION.json").replace('"patch": 6', '"patch": 99')
    self.write("tools/PROG_VERSION.json", dirty_json)

    result = self.commit()

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertEqual(self.read("tools/PROG_VERSION.json"), dirty_json)
    self.assertIn("tools/PROG_VERSION.json", self.unstaged_files())
    self.assertNotIn("tools/PROG_VERSION.json", self.cached_files())

  def test_unrelated_unstaged_file_does_not_block_commit(self) -> None:
    self.write("main/example.c", "int staged = 1;\n")
    self.run_cmd("git", "add", "main/example.c")
    self.write("other.c", "int other = 2;\n")

    result = self.commit()

    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
    self.assertIn("other.c", self.unstaged_files())
    self.assertNotIn("other.c", self.cached_files())

  def test_post_commit_hook_is_removed(self) -> None:
    self.assertFalse((HOOKS_SOURCE / "post-commit").exists())


if __name__ == "__main__":
  unittest.main()
